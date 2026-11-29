#include "ReplayAttachableHooks.h"

#include "playback/Playback.h"
#include "playback/game/sym/GameSymbols.h"
#include "playback/generated/SdkExports.h"
#include "playback/ports/PlatformHost.h"

#include "ll/api/memory/Hook.h"
#include "mc/client/model/models/DataDrivenModel.h"
#include "mc/deps/core/string/HashedString.h"
#include "mc/world/actor/Actor.h"
#include "mc/world/actor/RenderParams.h"
#include "mc/world/actor/SkeletalHierarchyIndex.h"
#if __has_include("mc/world/actor/animation/ActorAnimationPlayer.h")
#define PLAYBACK_HAS_ACTOR_ANIMATION_PLAYER_HEADER 1
#include "mc/world/actor/animation/ActorAnimationPlayer.h"
#else
#define PLAYBACK_HAS_ACTOR_ANIMATION_PLAYER_HEADER 0
#endif
#if PLAYBACK_HAS_ACTOR_ANIMATION_PLAYER_HEADER \
    && __has_include("mc/world/actor/animation/ActorAnimationControllerStatePlayer.h") \
    && __has_include("mc/world/actor/animation/ApplyAnimationContext.h") \
    && __has_include("mc/world/actor/animation/BoneOrientationTransform.h")
#define PLAYBACK_HAS_ANIMATION_APPLY_CONTEXT_HEADERS 1
#include "mc/world/actor/animation/ActorAnimationControllerStatePlayer.h"
#include "mc/world/actor/animation/ApplyAnimationContext.h"
#include "mc/world/actor/animation/BoneOrientationTransform.h"
#else
#define PLAYBACK_HAS_ANIMATION_APPLY_CONTEXT_HEADERS 0
#endif
#include "mc/world/actor/animation/AnimationComponent.h"
#include "mc/world/actor/animation/AttachableSlotIndex.h"
#include "mc/world/actor/animation/BoneBindingMethod.h"
#include "mc/world/actor/animation/BoneOrientation.h"
#include "mc/world/item/ItemStack.h"

#include <algorithm>
#include <chrono>
#include <compare>
#include <cstdint>
#include <mutex>
#include <set>
#include <utility>
#include <vector>

namespace playback::visuals {

namespace {

bool isActiveHierarchy(gsl::span<SkeletalHierarchyIndex const> activeHierarchies, SkeletalHierarchyIndex hierarchy) {
    return std::ranges::find(activeHierarchies, hierarchy) != activeHierarchies.end();
}

std::vector<BoneOrientation>* findBoneOrientations(AnimationComponent& ac, SkeletalHierarchyIndex hierarchy) {
    auto& orientations = *ac.mBoneOrientations;
    auto  it           = orientations.find(hierarchy);
    return it == orientations.end() ? nullptr : &it->second;
}

bool hasMatchingParentBone(
    AnimationComponent&                     parentAc,
    gsl::span<SkeletalHierarchyIndex const> activeHierarchies,
    HashedString const&                     boneName
) {
    for (auto const hierarchy : activeHierarchies) {
        auto* const parentBones = findBoneOrientations(parentAc, hierarchy);
        if (!parentBones) continue;
        for (auto const& parentBone : *parentBones) {
            if (*parentBone.mName == boneName) return true;
        }
    }
    return false;
}

#if PLAYBACK_HAS_ANIMATION_APPLY_CONTEXT_HEADERS
template <class Ac>
void applyParentAnimations(Ac& parentAc) {
    // 26.40+ does not export forceNextUpdateToApplyAnimations/applyAnimations; mirror them via AnimationComponent
    // fields and visitApplyContext + applyToPose.
    parentAc.mLastUpdateFrame = -1;
    parentAc.mApplyAnimations = true;
    auto& boneMap             = parentAc.mBoneOrientations.get();
    for (auto& [hierarchy, bones] : boneMap) {
        (void)hierarchy;
        for (auto& bone : bones) bone.mTransform = bone.mDefaultTransform;
    }
    auto& renderParams = parentAc.mRenderParams.get();
    parentAc.visitApplyContext([&](ApplyAnimationContext const& applyContext) {
        if (auto const& single = parentAc.mPlaySingleAnimation.get()) {
            single->applyToPose(applyContext, renderParams, boneMap, 1.0f);
            return;
        }
        if (auto const& statePlayer = parentAc.mCurrentAnimationControllerStatePlayer.get()) {
            statePlayer->applyToPose(applyContext, renderParams, boneMap, 1.0f);
        }
        for (auto const& player : parentAc.mComponentAnimationPlayers.get()) {
            if (player) player->applyToPose(applyContext, renderParams, boneMap, 1.0f);
        }
    });
}
#endif

struct UnresolvedParentHierarchyKey {
    void const*            parentAc{};
    SkeletalHierarchyIndex hierarchy{};
    size_t                 boneMapSize{};

    auto operator<=>(UnresolvedParentHierarchyKey const&) const = default;
};

constexpr size_t kMaxUnresolvedParentHierarchies = 256;

std::mutex                             gUnresolvedParentHierarchiesMutex;
std::set<UnresolvedParentHierarchyKey> gUnresolvedParentHierarchies;

void clearUnresolvedParentHierarchies() {
    std::scoped_lock lock(gUnresolvedParentHierarchiesMutex);
    gUnresolvedParentHierarchies.clear();
}

void repairMissingParentHierarchies(
    AnimationComponent&                     parentAc,
    gsl::span<SkeletalHierarchyIndex const> activeHierarchies
) {
    std::vector<SkeletalHierarchyIndex> missingHierarchies;
    missingHierarchies.reserve(activeHierarchies.size());
    for (auto const hierarchy : activeHierarchies) {
        if (findBoneOrientations(parentAc, hierarchy) == nullptr) {
            missingHierarchies.push_back(hierarchy);
        }
    }
    if (missingHierarchies.empty()) return;

    auto const&  boneMap           = parentAc.mBoneOrientations.get();
    size_t const boneMapSizeBefore = boneMap.size();
    {
        std::scoped_lock lock(gUnresolvedParentHierarchiesMutex);
        bool const allAlreadyUnresolved =
            std::ranges::all_of(missingHierarchies, [&](SkeletalHierarchyIndex hierarchy) {
                return gUnresolvedParentHierarchies.contains(
                    UnresolvedParentHierarchyKey{&parentAc, hierarchy, boneMapSizeBefore}
                );
            });
        if (allAlreadyUnresolved) return;
    }

    auto initFn = parentAc.mAnimationComponentInitFunction.get();
    if (!initFn) return;

    std::vector<std::pair<SkeletalHierarchyIndex, size_t>> boneCountsBefore;
    boneCountsBefore.reserve(boneMapSizeBefore);
    for (auto const& [hierarchy, bones] : boneMap) {
        boneCountsBefore.emplace_back(hierarchy, bones.size());
    }

#if PLAYBACK_HAS_ACTOR_ANIMATION_PLAYER_HEADER
    auto savedPlayers = parentAc.mComponentAnimationPlayers.get();
#endif
    parentAc.initializeClientAnimationComponent(std::move(initFn));

#if PLAYBACK_HAS_ACTOR_ANIMATION_PLAYER_HEADER
    auto& currentPlayers = parentAc.mComponentAnimationPlayers.get();
    for (auto& savedPlayer : savedPlayers) {
        if (!savedPlayer) continue;
        auto const& rawName = savedPlayer->getRawName();
        bool const  exists  = std::ranges::any_of(currentPlayers, [&](auto const& existing) {
            return existing && existing->getRawName() == rawName;
        });
        if (!exists) currentPlayers.push_back(std::move(savedPlayer));
    }
#endif

    auto const&                         boneMapAfter      = parentAc.mBoneOrientations.get();
    size_t const                        boneMapSizeAfter  = boneMapAfter.size();
    bool                                anyNewlyPopulated = false;
    std::vector<SkeletalHierarchyIndex> stillMissing;
    for (auto const hierarchy : activeHierarchies) {
        if (findBoneOrientations(parentAc, hierarchy) == nullptr) {
            stillMissing.push_back(hierarchy);
        } else if (std::ranges::find(missingHierarchies, hierarchy) != missingHierarchies.end()) {
            anyNewlyPopulated = true;
        }
    }

    if (!stillMissing.empty()) {
        std::scoped_lock lock(gUnresolvedParentHierarchiesMutex);
        if (gUnresolvedParentHierarchies.size() + stillMissing.size() > kMaxUnresolvedParentHierarchies) {
            gUnresolvedParentHierarchies.clear();
        }
        for (auto const hierarchy : stillMissing) {
            gUnresolvedParentHierarchies.insert(
                UnresolvedParentHierarchyKey{&parentAc, hierarchy, boneMapSizeAfter}
            );
        }
    }

    bool boneMapChanged = boneMapSizeAfter != boneMapSizeBefore;
    if (!boneMapChanged) {
        for (auto const& [hierarchy, countBefore] : boneCountsBefore) {
            auto const* const bonesAfter = findBoneOrientations(parentAc, hierarchy);
            if (!bonesAfter || bonesAfter->size() != countBefore) {
                boneMapChanged = true;
                break;
            }
        }
    }

    if (anyNewlyPopulated || boneMapChanged) {
        [](auto& ac) {
            if constexpr (requires {
                              ac.forceNextUpdateToApplyAnimations();
                              ac.applyAnimations(true);
                          }) {
                ac.forceNextUpdateToApplyAnimations();
                ac.applyAnimations(true);
            }
#if PLAYBACK_HAS_ANIMATION_APPLY_CONTEXT_HEADERS
            else if constexpr (requires {
                                   ac.visitApplyContext([](ApplyAnimationContext const&) {});
                                   ac.mRenderParams;
                                   ac.mPlaySingleAnimation;
                                   ac.mCurrentAnimationControllerStatePlayer;
                                   ac.mComponentAnimationPlayers;
                               }) {
                applyParentAnimations(ac);
            }
#endif
            else {
                ac.mApplyAnimations = true;
                ac.mLastUpdateFrame = -1;
                if constexpr (requires { ac.setDirty(); }) {
                    ac.setDirty();
                }
            }
        }(parentAc);
    }
}

void repairAttachableBoneBindings(AnimationComponent& parentAc, AttachableSlotIndex attachableSlotIndex) {
    auto const activeHierarchies = parentAc.getSkeletalHierarchiesToProcess();
    if (activeHierarchies.empty()) return;

    repairMissingParentHierarchies(parentAc, activeHierarchies);

    auto const slotIndex = static_cast<size_t>(attachableSlotIndex);
    auto&      children  = *parentAc.mChildAnimationComponents;
    if (slotIndex >= children.size()) return;
    auto* const childAc = children[slotIndex].mChildAnimationComponent.get();
    if (!childAc) return;

    for (auto& [childHierarchy, childBones] : *childAc->mBoneOrientations) {
        (void)childHierarchy;
        for (auto& bone : childBones) {
            auto const method = static_cast<BoneBindingMethod>(bone.mBoneBindingMethod);
            if (method == BoneBindingMethod::LocalHierarchy) {
                if (bone.mParentBoneIndex >= 0) continue;
                if (!hasMatchingParentBone(parentAc, activeHierarchies, *bone.mName)) continue;
                bone.mParentBoneIndex              = -1;
                bone.mParentSkeletalHierarchyIndex = SkeletalHierarchyIndex::Unknown;
                bone.mBoneBindingMethod            = BoneBindingMethod::Unset;
            } else if (method == BoneBindingMethod::MatchingParentBoneName) {
                auto const        cachedHierarchy = static_cast<SkeletalHierarchyIndex>(bone.mParentSkeletalHierarchyIndex);
                auto const        cachedBoneIndex = static_cast<int>(bone.mParentBoneIndex);
                auto const* const parentBones     = isActiveHierarchy(activeHierarchies, cachedHierarchy)
                                                      ? findBoneOrientations(parentAc, cachedHierarchy)
                                                      : nullptr;
                bool const        valid           = parentBones != nullptr && cachedBoneIndex >= 0
                                && static_cast<size_t>(cachedBoneIndex) < parentBones->size()
                                && *(*parentBones)[static_cast<size_t>(cachedBoneIndex)].mName == *bone.mName;
                if (valid) continue;
                if (!hasMatchingParentBone(parentAc, activeHierarchies, *bone.mName)) continue;
                bone.mParentBoneIndex              = -1;
                bone.mParentSkeletalHierarchyIndex = SkeletalHierarchyIndex::Unknown;
                bone.mOverrideStackMatrix          = false;
                bone.mBoneBindingMethod            = BoneBindingMethod::Unset;
            }
        }
    }
}

void maybeRepairAttachables(
    RenderParams&              renderParams,
    Actor&                     actor,
    AttachableSlotIndex const& attachableSlotIndex
) {
    AnimationComponent* parentAc = renderParams.mAnimationComponent;
    if (!parentAc) parentAc = renderParams.mRootAnimationComponent;
    if (!parentAc) parentAc = &actor.getAnimationComponent();
    if (parentAc) repairAttachableBoneBindings(*parentAc, attachableSlotIndex);
}

#if PLAYBACK_STRATEGY_ATTACHABLE_ABI == PLAYBACK_ATTACHABLE_ABI_SEVEN_ARG
#if PLAYBACK_SDK_HAS_MC_DATA_DRIVEN_SETUP_ATTACHABLE
#define PLAYBACK_SETUP_ATTACHABLE_TARGET &DataDrivenModel::setupAttachableNoChecks
#else
#define PLAYBACK_SETUP_ATTACHABLE_TARGET game::sym::resolveAddress(game::sym::keys::DataDrivenModelSetupAttachableNoChecks)
#endif
LL_TYPE_INSTANCE_HOOK(
    AttachableBoneBindingHook,
    ll::memory::HookPriority::Normal,
    DataDrivenModel,
    PLAYBACK_SETUP_ATTACHABLE_TARGET,
    void,
    ItemStack const&           itemInstance,
    AttachableSlotIndex const& attachableSlotIndex,
    RenderParams&              renderParams,
    Actor&                     actor,
    bool                       isFirstPerson,
    bool                       runParentSetup
) {
    if (Playback::getInstance().getMode() == PlaybackMode::Replay && runParentSetup) {
        maybeRepairAttachables(renderParams, actor, attachableSlotIndex);
    }
    origin(itemInstance, attachableSlotIndex, renderParams, actor, isFirstPerson, runParentSetup);
}
#undef PLAYBACK_SETUP_ATTACHABLE_TARGET
#elif PLAYBACK_STRATEGY_ATTACHABLE_ABI == PLAYBACK_ATTACHABLE_ABI_SIX_ARG
LL_TYPE_INSTANCE_HOOK(
    AttachableBoneBindingHook,
    ll::memory::HookPriority::Normal,
    DataDrivenModel,
    game::sym::resolveAddress(game::sym::keys::DataDrivenModelSetupAttachableNoChecks),
    void,
    ItemStack const&           itemInstance,
    AttachableSlotIndex const& attachableSlotIndex,
    RenderParams&              renderParams,
    Actor&                     actor,
    bool                       isFirstPerson
) {
    if (Playback::getInstance().getMode() == PlaybackMode::Replay) {
        maybeRepairAttachables(renderParams, actor, attachableSlotIndex);
    }
    origin(itemInstance, attachableSlotIndex, renderParams, actor, isFirstPerson);
}
#else
#error "Unsupported PLAYBACK_STRATEGY_ATTACHABLE_ABI"
#endif

} // namespace

void hookReplayAttachables(bool enable, SubjectHideReason owner) {
    static bool    installed = false;
    static bool    hooked{};
    static uint8_t owners = 0;

    auto const bit = static_cast<uint8_t>(owner);
    if (enable) owners |= bit;
    else owners &= static_cast<uint8_t>(~bit);

    if (enable) {
        if (installed) return;
        auto const begin = std::chrono::steady_clock::now();
        hooked           = AttachableBoneBindingHook::hook() == 0;
        installed        = true;
        ports::logDebug(
            "Replay attachable hooks installed in {} ms",
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin).count()
        );
        if (!hooked) {
            ports::logWarn("Replay attachable hook failed to install");
        }
        return;
    }

    if (!installed || owners != 0) return;
    if (hooked) AttachableBoneBindingHook::unhook();
    clearUnresolvedParentHierarchies();
    hooked    = false;
    installed = false;
}

} // namespace playback::visuals
