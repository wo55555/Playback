#include "playback/platform/windows/visuals/ReplayEntityInterpolator.h"

#include "playback/core/replay/ActorPoseWritePlan.h"
#include "playback/core/replay/EntityRenderPoseStore.h"
#include "playback/core/replay/ReplayCameraController.h"
#include "playback/core/replay/ReplaySampleTime.h"
#include "playback/core/replay/ReplayScreenEffectPolicy.h"
#include "playback/core/replay/SwingPinCache.h"
#include "playback/platform/windows/game/compat/EntityCompat.h"
#include "playback/platform/windows/mc/Context.h"
#include "playback/platform/windows/visuals/ReplaySubjectHideHooks.h"
#include "playback/state/EditorContext.h"

#include "mc/deps/core/math/Vec3.h"
#include "mc/deps/ecs/gamerefs_entity/EntityContext.h"
#include "mc/deps/ecs/gamerefs_entity/EntityRegistry.h"
#include "mc/deps/vanilla_components/AABBShapeComponent.h"
#include "mc/deps/vanilla_components/ActorDataSeatOffsetComponent.h"
#include "mc/deps/vanilla_components/OffsetsComponent.h"
#include "mc/deps/vanilla_components/StateVectorComponent.h"
#include "mc/entity/components/ActorHeadRotationComponent.h"
#include "mc/entity/components/ActorRotationComponent.h"
#include "mc/entity/components/MobBodyRotationComponent.h"
#include "mc/entity/components/MovementInterpolatorComponent.h"
#include "mc/entity/components/RenderPositionComponent.h"
#include "mc/entity/components/RenderRotationComponent.h"
#include "mc/world/actor/Actor.h"
#include "mc/world/actor/ActorCategory.h"
#include "mc/world/actor/ActorFlags.h"
#include "mc/world/actor/BuiltInActorComponents.h"
#include "mc/world/actor/Mob.h"
#include "mc/world/actor/provider/SynchedActorDataAccess.h"
#include "mc/world/effect/EffectDuration.h"
#include "mc/world/effect/MobEffect.h"
#include "mc/world/effect/MobEffectInstance.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <limits>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace playback::visuals {

namespace {

struct EntityRenderKeyHash {
    size_t operator()(EntityRenderKey const& key) const noexcept {
        auto const combined = (static_cast<uint64_t>(key.registryId) << 32U) | key.entityId;
        return std::hash<uint64_t>{}(combined);
    }
};

template <class MobT>
auto readMobSwinging(MobT const& mob) {
    if constexpr (requires { mob.mSwingingHand.get(); }) {
        return mob.mSwingingHand.get();
    } else if constexpr (requires { mob.mSwingingHand; }) {
        return mob.mSwingingHand;
    } else {
        return static_cast<bool>(mob.mSwinging);
    }
}

template <class MobT, class SwingT>
void writeMobSwinging(MobT& mob, SwingT const& value) {
    if constexpr (requires { mob.mSwingingHand.get(); }) {
        mob.mSwingingHand = value;
    } else if constexpr (requires { mob.mSwingingHand; }) {
        mob.mSwingingHand = value;
    } else {
        mob.mSwinging = value;
    }
}

using MobSwingingValue = decltype(readMobSwinging(std::declval<Mob const&>()));

struct PinnedSwingValues {
    MobSwingingValue swinging{};
    int              swingTime{};
    float            attackAnim{};
    float            oAttackAnim{};
};

thread_local core::replay::PinnedSwingCache<PinnedSwingValues> gPinnedSwingCache{};

core::replay::EntityPoseHistory& history() {
    static auto* const instance = new core::replay::EntityPoseHistory();
    return *instance;
}

std::optional<core::replay::CameraOffsetSample> sampleRecorderCamera(core::replay::ReplaySampleTime const& sample) {
    // Preview and export sample the sleep fade before creating the entity render scope.
    auto& context = game::activeContext();
    core::replay::EntityPoseSampler sampler;
    {
        std::lock_guard lock(context.mutex);
        sampler = context.entityPoseSampler;
    }
    if (sampler) return sampler.store->sampleCameraOffset(sample);
    return history().sampleCameraOffset(sample);
}

constexpr uint64_t   kNoSubject = std::numeric_limits<uint64_t>::max();
std::atomic_uint64_t gSubject{kNoSubject};
std::atomic_bool     gSubjectIsRecorder{true};
std::atomic_bool     gSubjectIsPlayer{true};
std::atomic<float>   gSubjectEyeHeight{0.0f}; // feet to eyes of a non-player subject
std::atomic_uint8_t  gSubjectHidden{0};
// A third-person follow view sits behind the subject, so the follow reason no longer hides its model.
std::atomic_bool   gSubjectThirdPerson{false};
std::atomic<float> gSubjectViewWeight{0.0f}; // blend of the recorded sleeping view at the last followed sample
std::atomic<float> gSubjectSleepTicks{0.0f}; // consecutive sleeping ticks at the last followed sample

uint8_t activeSubjectHiddenMask() noexcept {
    return isSubjectHideHooksInstalled() ? gSubjectHidden.load(std::memory_order_acquire) : 0;
}

std::optional<EntityRenderKey> subjectKey() noexcept {
    auto const packed = gSubject.load(std::memory_order_acquire);
    if (packed == kNoSubject) return std::nullopt;
    return EntityRenderKey{static_cast<uint32_t>(packed >> 32U), static_cast<uint32_t>(packed & 0xFFFFFFFFU)};
}

std::atomic_int64_t gNauseaStamp{0};
std::atomic_bool    gNauseaPresent{false};
std::atomic_bool    gNauseaActive{false};
std::atomic_int     gNauseaDuration{0};
std::atomic<double> gNauseaTick{0.0};
std::atomic_bool    gNauseaInsidePortal{false};

int64_t steadyNs() noexcept {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void publishSubjectNausea(Actor const& subject, long double tick) {
    auto*       confusion = game::compat::confusionMobEffect();
    auto const* effect    = confusion ? subject.getEffect(*confusion) : nullptr;
    int const   duration  = effect ? game::compat::mobEffectDuration(*effect) : 0;
    gNauseaPresent.store(effect != nullptr, std::memory_order_relaxed);
    gNauseaDuration.store(duration, std::memory_order_relaxed);
    gNauseaActive.store(core::replay::isNauseaEffectActive(effect != nullptr, duration), std::memory_order_relaxed);
    gNauseaTick.store(static_cast<double>(tick), std::memory_order_relaxed);
    gNauseaInsidePortal.store(game::compat::isActorInsidePortal(subject), std::memory_order_relaxed);
    gNauseaStamp.store(steadyNs(), std::memory_order_release);
}

bool finite(EntityRenderPosition const& value) noexcept {
    return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
}

bool finite(Vec3 const& value) noexcept {
    return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
}

bool finite(ReplayRidingAttachment const& value) noexcept {
    return finite(value.seatOffset) && std::isfinite(value.vehicleTickYaw);
}

std::optional<ReplayRidingAttachment>
resolveActorRidingAttachment(Actor const& actor, std::unordered_map<Actor const*, EntityRenderKey> const& actorKeys) {
    if (!game::compat::isActorRiding(actor)) return std::nullopt;
    Actor const* vehicle = actor.getVehicle();
    if (!vehicle) return std::nullopt;
    auto const keyIt = actorKeys.find(vehicle);
    if (keyIt == actorKeys.end()) return std::nullopt;

    Vec3 seatOffset{};
    if (auto const* seat = actor.getEntityContext().tryGetComponent<ActorDataSeatOffsetComponent>().as_ptr()) {
        seatOffset = seat->mValue;
    }
    if (finite(seatOffset) && (seatOffset.x != 0.0f || seatOffset.y != 0.0f || seatOffset.z != 0.0f)) {
        return ReplayRidingAttachment{
            keyIt->second,
            EntityRenderPosition{seatOffset.x, seatOffset.y, seatOffset.z},
            0.0f
        };
    }

    auto const* stateVector        = actor.mBuiltInComponents->mStateVectorComponent.get();
    auto const* vehicleStateVector = vehicle->mBuiltInComponents->mStateVectorComponent.get();
    auto const* vehicleRotation    = vehicle->mBuiltInComponents->mActorRotationComponent.get();
    if (!stateVector || !vehicleStateVector || !vehicleRotation) return std::nullopt;

    Vec3 const                 origPos        = stateVector->mPos.get();
    Vec3 const                 vehicleOrigPos = vehicleStateVector->mPos.get();
    EntityRenderPosition const rel{
        origPos.x - vehicleOrigPos.x,
        origPos.y - vehicleOrigPos.y,
        origPos.z - vehicleOrigPos.z,
    };
    ReplayRidingAttachment const attachment{
        keyIt->second,
        rel,
        static_cast<float>(vehicleRotation->mRot.get().y),
    };
    if (!finite(attachment)) return std::nullopt;
    return attachment;
}

// Local-player camera offset measured 2026-10-25: standing 0, sneak 0.35 below, swim 1.22 below, ~8 ticks.
constexpr float kSneakCameraOffsetY = -0.35f;
constexpr float kSwimCameraOffsetY  = -1.22f;
constexpr float kPostureBlend       = 0.3f;

std::atomic<float> gPostureOffsetY{0.0f};
std::atomic<float> gPostureViewWeight{0.0f};
std::atomic<float> gPostureSleepTicks{0.0f};
int64_t            gPostureTick{-1};

void resetPosture() noexcept {
    gPostureOffsetY.store(0.0f, std::memory_order_relaxed);
    gPostureViewWeight.store(0.0f, std::memory_order_relaxed);
    gPostureSleepTicks.store(0.0f, std::memory_order_relaxed);
    gPostureTick = -1;
}

Vec3 computeSampledDelta(
    core::replay::EntityPoseHistory const& poseHistory,
    EntityRenderKey                        key,
    Vec3 const&                            fallbackDelta
) {
    auto const previous = poseHistory.sampleCommittedPose(key, core::replay::ReplaySampleTime{0, 1});
    auto const current =
        poseHistory.sampleCommittedPose(key, core::replay::ReplaySampleTime{std::numeric_limits<int64_t>::max(), 1});
    if (previous && current) {
        Vec3 const sampledDelta{
            current->position.x - previous->position.x,
            current->position.y - previous->position.y,
            current->position.z - previous->position.z,
        };
        if (std::isfinite(sampledDelta.x) && std::isfinite(sampledDelta.y) && std::isfinite(sampledDelta.z)) {
            return sampledDelta;
        }
    }
    return fallbackDelta;
}

} // namespace

struct ScopedReplayEntityPose::State {
    struct ActorState {
        StateVectorComponent*          stateVector{};
        Vec3                           statePosition{};
        Vec3                           statePositionPrevious{};
        Vec3                           statePositionDelta{};
        AABBShapeComponent*            aabbShape{};
        AABB                           aabbValue{};
        RenderPositionComponent*       renderPosition{};
        Vec3                           renderPositionValue{};
        Vec3                           exportPosition{};
        MovementInterpolatorComponent* movementInterpolator{};
        Vec3                           movementPosition{};
        Vec2                           movementRotation{};
        float                          movementHeadYaw{};
        int                            movementPositionSteps{};
        int                            movementRotationSteps{};
        int                            movementHeadYawSteps{};
        RenderRotationComponent*       renderRotation{};
        Vec2                           renderRotationValue{};
        ActorRotationComponent*        actorRotation{};
        Vec2                           actorRotationValue{};
        Vec2                           actorRotationPreviousValue{};
        ActorHeadRotationComponent*    headRotation{};
        float                          headYaw{};
        float                          previousHeadYaw{};
        MobBodyRotationComponent*      bodyRotation{};
        float                          bodyYaw{};
        float                          previousBodyYaw{};
    };

    struct WalkAnimationState {
        game::compat::WalkAnimationComponent* component{};
        float                                 speedOld{};
        float                                 speed{};
        float                                 pos{};
    };

    struct MobSwingState {
        Mob*             mob{};
        MobSwingingValue swinging{};
        int              swingTime{};
        float            attackAnim{};
        float            oAttackAnim{};
    };

    struct HiddenActor {
        Actor* actor{};
        bool   invisible{};
        bool   hiddenWhenInvisible{};
    };

    std::vector<ActorState>         actors;
    std::vector<WalkAnimationState> walkAnimations;
    std::vector<MobSwingState>      mobSwings;
    std::optional<HiddenActor>      hidden;
    State*                          previous{};

    ~State() {
        if (gActiveState == this) gActiveState = previous;
        if (hidden) {
            game::compat::setActorStatusFlag(
                *hidden->actor,
                ActorFlags::HiddenWhenInvisible,
                hidden->hiddenWhenInvisible
            );
            game::compat::setActorStatusFlag(*hidden->actor, ActorFlags::Invisible, hidden->invisible);
        }
        for (auto swing = mobSwings.rbegin(); swing != mobSwings.rend(); ++swing) {
            writeMobSwinging(*swing->mob, swing->swinging);
            swing->mob->mSwingTime   = swing->swingTime;
            swing->mob->mAttackAnim  = swing->attackAnim;
            swing->mob->mOAttackAnim = swing->oAttackAnim;
        }
        for (auto walk = walkAnimations.rbegin(); walk != walkAnimations.rend(); ++walk) {
            walk->component->mWalkAnimSpeedO = walk->speedOld;
            walk->component->mWalkAnimSpeed  = walk->speed;
            walk->component->mWalkAnimPos    = walk->pos;
        }
        for (auto state = actors.rbegin(); state != actors.rend(); ++state) {
            state->stateVector->mPos      = state->statePosition;
            state->stateVector->mPosPrev  = state->statePositionPrevious;
            state->stateVector->mPosDelta = state->statePositionDelta;
            if (state->aabbShape) state->aabbShape->mAABB = state->aabbValue;
            state->renderPosition->mValue = state->renderPositionValue;
            if (state->movementInterpolator) {
                *state->movementInterpolator->mPos          = state->movementPosition;
                *state->movementInterpolator->mRot          = state->movementRotation;
                state->movementInterpolator->mHeadYaw       = state->movementHeadYaw;
                state->movementInterpolator->mPositionSteps = state->movementPositionSteps;
                state->movementInterpolator->mRotationSteps = state->movementRotationSteps;
                state->movementInterpolator->mHeadYawSteps  = state->movementHeadYawSteps;
            }
            if (state->renderRotation) state->renderRotation->mRot = state->renderRotationValue;
            state->actorRotation->mRot     = state->actorRotationValue;
            state->actorRotation->mRotPrev = state->actorRotationPreviousValue;
            if (state->headRotation) {
                state->headRotation->mYHeadRot  = state->headYaw;
                state->headRotation->mYHeadRotO = state->previousHeadYaw;
            }
            if (state->bodyRotation) {
                state->bodyRotation->mYBodyRot  = state->bodyYaw;
                state->bodyRotation->mYBodyRotO = state->previousBodyYaw;
            }
        }
    }

    static thread_local State* gActiveState;
};

thread_local ScopedReplayEntityPose::State* ScopedReplayEntityPose::State::gActiveState = nullptr;

ScopedReplayEntityPose::ScopedReplayEntityPose(std::unique_ptr<State> state) noexcept : mState(std::move(state)) {}

ScopedReplayEntityPose::~ScopedReplayEntityPose() = default;

bool isReplayEntityHiddenInScope(Actor const& actor) noexcept try {
    auto const* state = ScopedReplayEntityPose::State::gActiveState;
    std::optional<EntityRenderKey> subject;
    if (state) {
        if (!state->hidden || !state->hidden->actor) return false;
    } else {
        if (!activeSubjectHiddenMask() || isReplaySubjectThirdPerson()) return false;
        subject = subjectKey();
        if (!subject) return false;
    }

    auto matches = [&](Actor const* current) {
        if (state) return current == state->hidden->actor;
        auto const& context = current->getEntityContext();
        return !context.mEntity.isNull()
            && EntityRenderKey{context.mRegistry.mId, context.mEntity.mRawId} == *subject;
    };
    auto const* slow = &actor;
    auto const* fast = slow->getVehicle();
    while (slow) {
        if (matches(slow)) return true;
        if (slow == fast) {
            for (auto const* cursor = slow->getVehicle(); cursor && cursor != slow; cursor = cursor->getVehicle()) {
                if (matches(cursor)) return true;
            }
            break;
        }
        slow = slow->getVehicle();
        if (!fast) continue;
        fast = fast->getVehicle();
        if (fast) fast = fast->getVehicle();
    }
    return false;
} catch (...) {
    return false;
}

Actor* replayHiddenActorInScope() {
    auto const* state = ScopedReplayEntityPose::State::gActiveState;
    return state && state->hidden ? state->hidden->actor : nullptr;
}

std::optional<SubjectSleepSignals> replaySubjectSleepInScope() {
    auto* actor = replayHiddenActorInScope();
    if (!actor) return std::nullopt;
    return SubjectSleepSignals{
        actor->isSleeping(),
        actor->getStatusFlag(ActorFlags::Sleeping),
        gSubjectViewWeight.load(std::memory_order_relaxed),
    };
}

float replaySubjectViewWeight() { return gSubjectViewWeight.load(std::memory_order_relaxed); }

float replaySubjectSleepTicks() { return gSubjectSleepTicks.load(std::memory_order_relaxed); }

std::optional<SubjectNauseaSample> sampleReplaySubjectNausea() {
    auto const stamp = gNauseaStamp.load(std::memory_order_acquire);
    // An export pass can take longer than the freshness window, and it only ends by clearing the hide reason.
    bool const exporting = isReplaySubjectHiddenFor(SubjectHideReason::Export);
    if (stamp == 0) return std::nullopt;
    // Round elapsed time up so even one nanosecond past the inclusive millisecond limit expires.
    auto const age   = std::chrono::nanoseconds{exporting ? 0 : steadyNs() - stamp};
    auto const ageMs = std::chrono::ceil<std::chrono::milliseconds>(age).count();
    if (!core::replay::isScreenEffectSampleFresh(0, ageMs, exporting)) return std::nullopt;
    return SubjectNauseaSample{
        gNauseaPresent.load(std::memory_order_relaxed),
        gNauseaDuration.load(std::memory_order_relaxed),
        gNauseaActive.load(std::memory_order_relaxed),
        static_cast<long double>(gNauseaTick.load(std::memory_order_relaxed)),
        gNauseaInsidePortal.load(std::memory_order_relaxed),
    };
}

std::unique_ptr<ScopedReplayEntityPose> createReplayEntityRenderScope(
    std::vector<EntityRenderTarget> const& targets,
    core::replay::ReplaySampleTime const&  sample,
    core::replay::EntityPoseSampler        sampler
) {
    if (!sample.isValid() || ScopedReplayEntityPose::State::gActiveState) return {};

    try {
        auto&      poseHistory = history();
        bool const hasPoses    = poseHistory.hasCommittedPoses() || sampler.hasCommittedPoses();
        auto       state       = std::make_unique<ScopedReplayEntityPose::State>();
        state->actors.reserve(targets.size());
        state->walkAnimations.reserve(targets.size());

        auto&                 ctx = game::activeContext();
        uint64_t              sessionId{};
        bool                  simPaused{};
        bool                  levelPaused{};
        bool                  previewPaused{};
        bool                  seekPending{};
        state::EditorContext* editor = nullptr;
        {
            std::lock_guard lock(ctx.mutex);
            sessionId   = ctx.session.guard.sessionId;
            simPaused   = ctx.simulation.paused;
            levelPaused = ctx.simulation.levelPaused;
            editor      = ctx.editorContext;
        }
        if (editor) {
            auto const flags = editor->previewFlags();
            previewPaused    = flags.paused;
            seekPending      = flags.seekPending;
        }
        bool const paused = (simPaused || levelPaused || previewPaused) && !seekPending;
        if (paused) state->mobSwings.reserve(targets.size());
        core::replay::SwingPinKeySet visitedSwingKeys;
        if (!paused) {
            gPinnedSwingCache.clear();
        } else {
            core::replay::SwingPinEpoch const epoch{
                .sessionId       = sessionId,
                .seekGeneration  = core::replay::ReplayCameraController::previewSeekFinishCount(),
                .hasEntityTime   = true,
                .timeNumerator   = sample.numerator,
                .timeDenominator = sample.denominator,
            };
            gPinnedSwingCache.syncEpoch(epoch);
        }

        // Frames right after a dimension switch have no committed poses yet; the hidden subject must still be hidden.
        uint8_t hiddenMask = activeSubjectHiddenMask();
        if (isReplaySubjectThirdPerson()) {
            hiddenMask &= static_cast<uint8_t>(
                ~(static_cast<uint8_t>(SubjectHideReason::Follow) | static_cast<uint8_t>(SubjectHideReason::Session))
            );
        }
        auto const                                        subject = hiddenMask != 0 ? subjectKey() : std::nullopt;
        std::unordered_map<Actor const*, EntityRenderKey> actorKeys;
        actorKeys.reserve(targets.size());
        std::vector<EntityRenderTarget const*> nonRidingTargets;
        std::vector<EntityRenderTarget const*> ridingTargets;
        nonRidingTargets.reserve(targets.size());
        ridingTargets.reserve(targets.size());

        for (auto const& target : targets) {
            // A despawned or unloaded entity must not cost the rest of the frame its interpolation.
            if (!target.actor) continue;
            actorKeys.emplace(target.actor, target.key);

            if (subject && target.key == *subject && !state->hidden) {
                state->hidden = ScopedReplayEntityPose::State::HiddenActor{
                    target.actor,
                    target.actor->getStatusFlag(ActorFlags::Invisible),
                    target.actor->getStatusFlag(ActorFlags::HiddenWhenInvisible),
                };
                game::compat::setActorStatusFlag(*target.actor, ActorFlags::Invisible, true);
                game::compat::setActorStatusFlag(*target.actor, ActorFlags::HiddenWhenInvisible, true);
                publishSubjectNausea(*target.actor, sample.value());
            }

            if (paused && (target.actor->isPlayer() || target.actor->hasCategory(ActorCategory::Mob))) {
                auto&                   mob = static_cast<Mob&>(*target.actor);
                PinnedSwingValues const live{
                    .swinging    = readMobSwinging(mob),
                    .swingTime   = static_cast<int>(mob.mSwingTime),
                    .attackAnim  = static_cast<float>(mob.mAttackAnim),
                    .oAttackAnim = static_cast<float>(mob.mOAttackAnim),
                };
                state->mobSwings.emplace_back(ScopedReplayEntityPose::State::MobSwingState{
                    &mob,
                    live.swinging,
                    live.swingTime,
                    live.attackAnim,
                    live.oAttackAnim,
                });
                auto const  uid    = target.actor->getOrCreateUniqueID().rawID;
                auto const  key    = core::replay::makeSwingPinKey(uid, reinterpret_cast<uintptr_t>(&mob));
                auto const& pinned = gPinnedSwingCache.pin(key, live, visitedSwingKeys);
                auto const  anim =
                    core::replay::makeSwingAttackAnimFreeze(true, pinned.attackAnim, true, pinned.oAttackAnim);
                if (anim.writeAttackAnim) mob.mAttackAnim = anim.attackAnim;
                if (anim.writeOAttackAnim) mob.mOAttackAnim = anim.oAttackAnim;
                writeMobSwinging(mob, pinned.swinging);
                mob.mSwingTime = pinned.swingTime;
            }

            bool const isHiddenSubject = state->hidden && state->hidden->actor == target.actor;
            if (!isHiddenSubject) {
                target.actor->mIsOnScreen            = true;
                target.actor->mUpdateBonesAndEffects = true;
                target.actor->mUpdateEffects         = true;
            }

            if (game::compat::isActorRiding(*target.actor)) ridingTargets.push_back(&target);
            else nonRidingTargets.push_back(&target);
        }

        if (paused) gPinnedSwingCache.pruneUnvisited(visitedSwingKeys);

        if (hasPoses || paused) {
            struct VehicleDelta {
                Vec3  origStatePos{};
                Vec3  newExportPos{};
                float origYaw{0.0f};
                float newYaw{0.0f};
            };

            std::unordered_map<Actor const*, VehicleDelta> vehicleDeltas;
            std::vector<std::pair<EntityRenderKey, std::optional<ReplayRidingAttachment>>> attachmentUpdates;
            if (hasPoses) {
                vehicleDeltas.reserve(targets.size());
                attachmentUpdates.reserve(targets.size());
            }

            auto const applyRotations = [](ScopedReplayEntityPose::State::ActorState const& applied,
                                           core::replay::ActorPoseWrite const&               poseWrite) {
                if (applied.renderRotation) {
                    applied.renderRotation->mRot = Vec2{poseWrite.rot.pitch, poseWrite.rot.yaw};
                }
                applied.actorRotation->mRot     = Vec2{poseWrite.rot.pitch, poseWrite.rot.yaw};
                applied.actorRotation->mRotPrev = Vec2{poseWrite.rotPrev.pitch, poseWrite.rotPrev.yaw};
                if (applied.headRotation) {
                    applied.headRotation->mYHeadRot  = poseWrite.head;
                    applied.headRotation->mYHeadRotO = poseWrite.headO;
                }
                if (applied.bodyRotation) {
                    applied.bodyRotation->mYBodyRot  = poseWrite.body;
                    applied.bodyRotation->mYBodyRotO = poseWrite.bodyO;
                }
            };

            auto const applyTarget = [&](EntityRenderTarget const& target, std::optional<Vec3> const& lockedPos) {
                auto sampledOpt = hasPoses ? poseHistory.sampleCommittedPose(target.key, sample) : std::nullopt;
                if (!sampledOpt && hasPoses && sampler) {
                    sampledOpt = sampler.sample(target.actor->getOrCreateUniqueID().rawID, sample);
                }
                if (sampledOpt && !core::replay::EntityRenderPoseStore::isFinitePose(*sampledOpt)) {
                    sampledOpt.reset();
                }
                bool const hasValidPose = sampledOpt.has_value();
                if (!hasValidPose && !paused) return false;

                auto& context              = target.actor->getEntityContext();
                auto* renderPosition       = context.tryGetComponent<RenderPositionComponent>().as_ptr();
                auto* renderRotation       = context.tryGetComponent<RenderRotationComponent>().as_ptr();
                auto* movementInterpolator = context.tryGetComponent<MovementInterpolatorComponent>().as_ptr();
                auto* stateVector          = target.actor->mBuiltInComponents->mStateVectorComponent.get();
                auto* aabbShape            = target.actor->mBuiltInComponents->mAABBShapeComponent.get();
                auto* actorRotation        = target.actor->mBuiltInComponents->mActorRotationComponent.get();
                auto* headRotation         = context.tryGetComponent<ActorHeadRotationComponent>().as_ptr();
                auto* bodyRotation         = context.tryGetComponent<MobBodyRotationComponent>().as_ptr();
                if (!stateVector || !renderPosition || !actorRotation) return false;

                auto const  walk          = hasValidPose ? poseHistory.sampleWalkAnimation(target.key, sample)
                                                         : std::nullopt;
                auto* const walkComponent = game::compat::walkAnimationComponent(*target.actor);
                float const savedWalkSpeed =
                    walkComponent ? static_cast<float>(walkComponent->mWalkAnimSpeed) : 0.0f;
                if (walkComponent) {
                    if (auto const anim = core::replay::makeWalkAnimPlan(hasValidPose, walk, savedWalkSpeed, paused)) {
                        state->walkAnimations.emplace_back(ScopedReplayEntityPose::State::WalkAnimationState{
                            walkComponent,
                            static_cast<float>(walkComponent->mWalkAnimSpeedO),
                            static_cast<float>(walkComponent->mWalkAnimSpeed),
                            static_cast<float>(walkComponent->mWalkAnimPos),
                        });
                        core::replay::applyWalkAnimPlan(
                            walkComponent->mWalkAnimSpeedO,
                            walkComponent->mWalkAnimSpeed,
                            walkComponent->mWalkAnimPos,
                            *anim
                        );
                    }
                }

                Vec3 const  origStatePos    = stateVector->mPos.get();
                Vec3 const  origPosDelta    = stateVector->mPosDelta.get();
                Vec2 const  origRot         = actorRotation->mRot.get();
                float const origYaw         = static_cast<float>(origRot.y);
                float const origHeadYaw     = headRotation ? static_cast<float>(headRotation->mYHeadRot) : 0.0f;
                float const origBodyYaw     = bodyRotation ? static_cast<float>(bodyRotation->mYBodyRot) : 0.0f;
                bool const  positioned      = !game::compat::isActorRiding(*target.actor) || lockedPos.has_value();
                bool const  isHiddenSubject = state->hidden && state->hidden->actor == target.actor;
                Vec3 const  exportPos       = hasValidPose
                    ? (lockedPos ? *lockedPos
                                 : Vec3{sampledOpt->position.x, sampledOpt->position.y, sampledOpt->position.z})
                    : origStatePos;

                auto saveActorState = [&]() -> ScopedReplayEntityPose::State::ActorState& {
                    state->actors.emplace_back(
                        ScopedReplayEntityPose::State::ActorState{
                            stateVector,
                            origStatePos,
                            stateVector->mPosPrev.get(),
                            origPosDelta,
                            aabbShape,
                            aabbShape ? aabbShape->mAABB.get() : AABB{},
                            renderPosition,
                            renderPosition->mValue.get(),
                            exportPos,
                            movementInterpolator,
                            movementInterpolator ? movementInterpolator->mPos.get() : Vec3{},
                            movementInterpolator ? movementInterpolator->mRot.get() : Vec2{},
                            movementInterpolator ? movementInterpolator->mHeadYaw : 0.0f,
                            movementInterpolator ? movementInterpolator->mPositionSteps : 0,
                            movementInterpolator ? movementInterpolator->mRotationSteps : 0,
                            movementInterpolator ? movementInterpolator->mHeadYawSteps : 0,
                            renderRotation,
                            renderRotation ? renderRotation->mRot.get() : Vec2{},
                            actorRotation,
                            origRot,
                            actorRotation->mRotPrev.get(),
                            headRotation,
                            origHeadYaw,
                            headRotation ? static_cast<float>(headRotation->mYHeadRotO) : 0.0f,
                            bodyRotation,
                            origBodyYaw,
                            bodyRotation ? static_cast<float>(bodyRotation->mYBodyRotO) : 0.0f,
                        }
                    );
                    return state->actors.back();
                };

                if (!hasValidPose) {
                    core::replay::ActorPoseSnapshot const snap{
                        {origStatePos.x, origStatePos.y, origStatePos.z},
                        {origPosDelta.x, origPosDelta.y, origPosDelta.z},
                        {static_cast<float>(origRot.x), origYaw},
                        origHeadYaw,
                        origBodyYaw,
                    };
                    auto const freeze = core::replay::makeRenderFreezePlan(snap);
                    if (!core::replay::isFiniteActorPoseWrite(freeze)) return false;
                    auto& applied = saveActorState();
                    if (freeze.writePos) {
                        applied.stateVector->mPos      = Vec3{freeze.pos.x, freeze.pos.y, freeze.pos.z};
                        applied.stateVector->mPosPrev  = Vec3{freeze.posPrev.x, freeze.posPrev.y, freeze.posPrev.z};
                        applied.stateVector->mPosDelta = Vec3{freeze.posDelta.x, freeze.posDelta.y, freeze.posDelta.z};
                        applied.renderPosition->mValue = Vec3{freeze.pos.x, freeze.pos.y, freeze.pos.z};
                    }
                    if (applied.movementInterpolator && freeze.clearInterpStepsOnly) {
                        applied.movementInterpolator->mPositionSteps = 0;
                        applied.movementInterpolator->mRotationSteps = 0;
                        applied.movementInterpolator->mHeadYawSteps  = 0;
                    }
                    applyRotations(applied, freeze);
                    return false;
                }

                auto sampled = *sampledOpt;
                // Preserve first-person hand bob; visible actors need sampled velocity for gliding and locomotion.
                auto const delta = positioned && !isHiddenSubject
                    ? computeSampledDelta(poseHistory, target.key, origPosDelta)
                    : origPosDelta;
                sampled.position = {exportPos.x, exportPos.y, exportPos.z};
                auto const plan = core::replay::makeRenderPosePlan(positioned, sampled, {delta.x, delta.y, delta.z});
                if (!core::replay::isFiniteActorPoseWrite(plan)) return false;
                auto& applied = saveActorState();
                if (plan.writePos) {
                    applied.stateVector->mPos      = Vec3{plan.pos.x, plan.pos.y, plan.pos.z};
                    applied.stateVector->mPosPrev  = Vec3{plan.posPrev.x, plan.posPrev.y, plan.posPrev.z};
                    applied.stateVector->mPosDelta = Vec3{plan.posDelta.x, plan.posDelta.y, plan.posDelta.z};
                    applied.renderPosition->mValue = applied.exportPosition;
                    vehicleDeltas.emplace(
                        target.actor,
                        VehicleDelta{origStatePos, applied.exportPosition, origYaw, sampled.yaw}
                    );
                }
                if (applied.movementInterpolator) {
                    auto const& write = plan.interp;
                    if (write.writePos) *applied.movementInterpolator->mPos = applied.exportPosition;
                    if (write.clearPosSteps) applied.movementInterpolator->mPositionSteps = 0;
                    *applied.movementInterpolator->mRot    = Vec2{write.rot.pitch, write.rot.yaw};
                    applied.movementInterpolator->mHeadYaw = write.headYaw;
                    if (write.clearRotAndHeadSteps) {
                        applied.movementInterpolator->mRotationSteps = 0;
                        applied.movementInterpolator->mHeadYawSteps  = 0;
                    }
                }
                // Replay positions are written straight into the state, so the bounding box the game moves along with
                // them stays wherever the entity was spawned or last teleported. The fire overlay, culling and the
                // viewport's entity picking read it, so it follows the drawn pose and restores when the scope ends.
                if (applied.aabbShape) {
                    Vec3 const position = plan.syncAabb ? applied.exportPosition : Vec3{stateVector->mPos};
                    syncReplayEntityBoundingBox(*target.actor, {position.x, position.y, position.z});
                }
                applyRotations(applied, plan);
                return true;
            };

            if (!hasPoses) {
                for (auto const* target : nonRidingTargets) {
                    (void)applyTarget(*target, std::nullopt);
                }
            } else {
                std::unordered_map<EntityRenderKey, std::optional<ReplayRidingAttachment>, EntityRenderKeyHash>
                    resolvedAttachments;
                resolvedAttachments.reserve(ridingTargets.size());
                for (auto const* target : ridingTargets) {
                    resolvedAttachments.emplace(target->key, resolveActorRidingAttachment(*target->actor, actorKeys));
                }

                // Pass 1: position all non-riding actors (including vehicles) and record their tick->frame deltas.
                for (auto const* target : nonRidingTargets) {
                    attachmentUpdates.emplace_back(target->key, std::nullopt);
                    (void)applyTarget(*target, std::nullopt);
                }

                // Pass 2: lock riding passengers to their vehicle's interpolated position and yaw delta.
                std::vector<EntityRenderTarget const*> pendingRiding = std::move(ridingTargets);
                while (!pendingRiding.empty()) {
                    std::vector<EntityRenderTarget const*> remaining;
                    bool                                   progressed = false;
                    for (auto const* target : pendingRiding) {
                        Actor const* vehicle = target->actor->getVehicle();
                        auto const   it      = vehicle ? vehicleDeltas.find(vehicle) : vehicleDeltas.end();
                        if (it == vehicleDeltas.end()) {
                            remaining.push_back(target);
                            continue;
                        }
                        progressed              = true;
                        auto const attachmentIt = resolvedAttachments.find(target->key);
                        auto const attachment =
                            attachmentIt != resolvedAttachments.end() ? attachmentIt->second : std::nullopt;
                        if (!attachment) {
                            attachmentUpdates.emplace_back(target->key, std::nullopt);
                            (void)applyTarget(*target, std::nullopt);
                            continue;
                        }
                        float const deltaYaw = std::remainder(it->second.newYaw - attachment->vehicleTickYaw, 360.0f);
                        EntityRenderPosition const rotated =
                            core::replay::rotateHorizontalOffset(attachment->seatOffset, deltaYaw);
                        Vec3 const lockedPos{
                            it->second.newExportPos.x + rotated.x,
                            it->second.newExportPos.y + rotated.y,
                            it->second.newExportPos.z + rotated.z,
                        };
                        if (applyTarget(*target, lockedPos)) {
                            attachmentUpdates.emplace_back(target->key, attachment);
                        } else {
                            attachmentUpdates.emplace_back(target->key, std::nullopt);
                        }
                    }
                    if (!progressed) {
                        for (auto const* target : remaining) {
                            attachmentUpdates.emplace_back(target->key, std::nullopt);
                            (void)applyTarget(*target, std::nullopt);
                        }
                        break;
                    }
                    pendingRiding = std::move(remaining);
                }
                poseHistory.publishRidingAttachments(attachmentUpdates);
            }
        }

        if (!state->hidden) gNauseaStamp.store(0, std::memory_order_release);
        if (!hasPoses && state->actors.empty() && !state->hidden && state->walkAnimations.empty()
            && state->mobSwings.empty()) {
            return {};
        }

        state->previous                             = ScopedReplayEntityPose::State::gActiveState;
        ScopedReplayEntityPose::State::gActiveState = state.get();
        return std::unique_ptr<ScopedReplayEntityPose>(new ScopedReplayEntityPose(std::move(state)));
    } catch (...) {
        return {};
    }
}

void syncReplayEntityBoundingBox(Actor& actor, EntityRenderPosition const& position) {
    if (!std::isfinite(position.x) || !std::isfinite(position.y) || !std::isfinite(position.z)) {
        return;
    }
    auto* shape = actor.mBuiltInComponents->mAABBShapeComponent.get();
    if (!shape) return;
    auto const* offsets = actor.getEntityContext().tryGetComponent<OffsetsComponent>().as_ptr();
    Vec2 const  size    = shape->mBBDim;
    if (!std::isfinite(size.x) || !std::isfinite(size.y)) return;
    float const width  = std::max(0.0f, static_cast<float>(size.x));
    float const height = std::max(0.0f, static_cast<float>(size.y));
    // Players stand eye height above their box; most entities stand on it.
    float const rawLift = offsets ? static_cast<float>(offsets->mHeightOffset) : 0.0f;
    float const lift    = std::isfinite(rawLift) ? rawLift : 0.0f;
    float const half    = width * 0.5f;
    shape->mAABB        = AABB{
        Vec3{position.x - half, position.y - lift,          position.z - half},
        Vec3{position.x + half, position.y - lift + height, position.z + half}
    };
}

void queueReplayEntityPose(EntityRenderKey key, EntityRenderPose previous, EntityRenderPose current) {
    history().queuePose(key, previous, current);
}

void queueReplayEntityWalkAnimation(
    EntityRenderKey key,
    float           previousSpeed,
    float           currentSpeed,
    float           previousPos,
    float           currentPos
) {
    history().queueWalkAnimation(key, previousSpeed, currentSpeed, previousPos, currentPos);
}

void removeReplayEntityWalkAnimation(EntityRenderKey key) { history().removeWalkAnimation(key); }

void noteReplayEntityRidingAttachment(EntityRenderKey passengerKey, std::optional<ReplayRidingAttachment> attachment) {
    history().noteRidingAttachment(passengerKey, std::move(attachment));
}

void refreshReplayRidingAttachments(std::vector<EntityRenderTarget> const& targets) {
    if (targets.empty()) return;

    std::unordered_map<Actor const*, EntityRenderKey> actorKeys;
    actorKeys.reserve(targets.size());
    for (auto const& target : targets) {
        if (target.actor) actorKeys.emplace(target.actor, target.key);
    }
    if (actorKeys.empty()) return;

    std::vector<std::pair<EntityRenderKey, std::optional<ReplayRidingAttachment>>> updates;
    updates.reserve(actorKeys.size());
    for (auto const& target : targets) {
        if (!target.actor) continue;
        updates.emplace_back(target.key, resolveActorRidingAttachment(*target.actor, actorKeys));
    }
    history().publishRidingAttachments(updates);
}

void queueReplaySubjectCameraOffset(EntityRenderPosition offset, float fov, std::optional<EntityRenderPose> view) {
    history().queueCameraOffset(offset, fov, std::move(view));
}

void queueReplayLocalViewSamples(EntityRenderKey key, std::vector<LocalViewSample> samples) {
    history().queueLocalViewSamples(key, std::move(samples));
}

void commitReplayEntityPoses(int64_t tick) { history().commit(tick); }

void removeReplayEntityPose(EntityRenderKey key) { history().remove(key); }

void clearReplayEntityPoses() {
    history().clear();
    gPinnedSwingCache.clear();
}

void setReplaySubject(std::optional<EntityRenderKey> key) {
    if (!key || !isReplaySubject(*key)) {
        resetPosture();
        gSubjectViewWeight.store(0.0f, std::memory_order_relaxed);
        gSubjectSleepTicks.store(0.0f, std::memory_order_relaxed);
    }
    if (!key) {
        gSubjectIsRecorder.store(true, std::memory_order_release);
        gSubjectIsPlayer.store(true, std::memory_order_release);
        gSubjectEyeHeight.store(0.0f, std::memory_order_relaxed);
    }
    gSubject.store(
        key ? (static_cast<uint64_t>(key->registryId) << 32U) | key->entityId : kNoSubject,
        std::memory_order_release
    );
}

void noteReplaySubjectPosture(int64_t tick, bool snap, ReplaySubjectPosture const& posture) {
    bool const recorder = isReplaySubjectRecorder();
    // The measured offsets are a player's; another entity keeps its own eye height.
    bool const  player   = isReplaySubjectPlayer();
    float const target   = !recorder && player && (posture.swimming || posture.crawling || posture.gliding)
                             ? kSwimCameraOffsetY
                         : !recorder && player && posture.sneaking ? kSneakCameraOffsetY
                                                                   : 0.0f;
    bool const  sleeping = player && (posture.sleeping || posture.actorSleeping);
    float       offset   = gPostureOffsetY.load(std::memory_order_relaxed);
    float       slept    = gPostureSleepTicks.load(std::memory_order_relaxed);
    if (snap || gPostureTick < 0) {
        offset = target;
        slept  = sleeping && !recorder ? 1.0f : 0.0f;
    } else if (tick == gPostureTick) {
        return;
    } else {
        offset += (target - offset) * kPostureBlend;
        if (std::abs(target - offset) < 0.001f) offset = target;
        slept = sleeping && !recorder ? slept + 1.0f : 0.0f;
    }
    gPostureTick       = tick;
    float const weight = sleeping && !recorder ? 1.0f : 0.0f;
    gPostureOffsetY.store(offset, std::memory_order_relaxed);
    gPostureViewWeight.store(weight, std::memory_order_relaxed);
    gPostureSleepTicks.store(slept, std::memory_order_relaxed);
    if (!recorder) {
        gSubjectViewWeight.store(weight, std::memory_order_relaxed);
        gSubjectSleepTicks.store(slept, std::memory_order_relaxed);
    }
}

float replaySubjectPostureOffsetY() noexcept { return gPostureOffsetY.load(std::memory_order_relaxed); }

float replaySubjectPostureViewWeight() noexcept { return gPostureViewWeight.load(std::memory_order_relaxed); }

float replaySubjectPostureSleepTicks() noexcept { return gPostureSleepTicks.load(std::memory_order_relaxed); }

void setReplaySubjectRecorder(bool recorder) noexcept { gSubjectIsRecorder.store(recorder, std::memory_order_release); }

bool isReplaySubjectRecorder() noexcept { return gSubjectIsRecorder.load(std::memory_order_acquire); }

void setReplaySubjectEntity(bool player, float eyeHeight) noexcept {
    gSubjectEyeHeight.store(std::isfinite(eyeHeight) ? std::max(0.0f, eyeHeight) : 0.0f, std::memory_order_relaxed);
    gSubjectIsPlayer.store(player, std::memory_order_release);
}

bool isReplaySubjectPlayer() noexcept { return gSubjectIsPlayer.load(std::memory_order_acquire); }

bool hasReplaySubject() noexcept { return gSubject.load(std::memory_order_acquire) != kNoSubject; }

bool isReplaySubject(EntityRenderKey const& key) noexcept {
    uint64_t const packed = (static_cast<uint64_t>(key.registryId) << 32U) | key.entityId;
    return gSubject.load(std::memory_order_acquire) == packed;
}

void setReplaySubjectHidden(SubjectHideReason reason, bool hidden) {
    if (hidden) {
        // Follow and preview share the replay session's hook lifetime; only the visibility bits are per view.
        auto const owner = reason == SubjectHideReason::Export ? SubjectHideReason::Export : SubjectHideReason::Session;
        hidden =
            reason != SubjectHideReason::Session && hookReplaySubjectHide(true, owner) && isSubjectHideHooksInstalled();
    }
    auto const     bit      = static_cast<uint8_t>(reason);
    constexpr auto viewMask = static_cast<uint8_t>(SubjectHideReason::Follow)
                            | static_cast<uint8_t>(SubjectHideReason::Export)
                            | static_cast<uint8_t>(SubjectHideReason::Preview);
    uint8_t const previous = hidden ? gSubjectHidden.fetch_or(bit, std::memory_order_acq_rel)
                                    : gSubjectHidden.fetch_and(static_cast<uint8_t>(~bit), std::memory_order_acq_rel);
    uint8_t const current  = hidden ? static_cast<uint8_t>(previous | bit) : static_cast<uint8_t>(previous & ~bit);
    // The sleep fade belongs to the recorded view; it restarts once nothing drives the camera from the subject.
    if (reason != SubjectHideReason::Session && !hidden && (current & viewMask) == 0) {
        gSubjectViewWeight.store(0.0f, std::memory_order_relaxed);
        gSubjectSleepTicks.store(0.0f, std::memory_order_relaxed);
    }
}

bool isReplaySubjectHiddenFor(SubjectHideReason reason) {
    return (activeSubjectHiddenMask() & static_cast<uint8_t>(reason)) != 0;
}

bool isReplaySubjectFollowed() { return isReplaySubjectHiddenFor(SubjectHideReason::Follow); }

void setReplaySubjectThirdPerson(bool thirdPerson) {
    gSubjectThirdPerson.store(thirdPerson, std::memory_order_release);
}

// Vanilla drops to first person in bed, so the recorded sleeping view overrides the third-person choice.
bool isReplaySubjectThirdPerson() {
    return gSubjectThirdPerson.load(std::memory_order_acquire)
        && gSubjectViewWeight.load(std::memory_order_relaxed) <= 0.0f;
}

bool isReplaySubjectViewDriven() {
    constexpr auto mask = static_cast<uint8_t>(SubjectHideReason::Follow)
                        | static_cast<uint8_t>(SubjectHideReason::Export)
                        | static_cast<uint8_t>(SubjectHideReason::Preview);
    return (activeSubjectHiddenMask() & mask) != 0;
}

std::optional<EntityRenderPose> sampleReplayEntityPose(
    EntityRenderKey                       key,
    core::replay::ReplaySampleTime const& sample,
    bool                                  isRecorder,
    bool                                  isPlayer,
    float                                 eyeHeight,
    float                                 postureOffsetY
) {
    return history().sample(key, sample, isRecorder, isPlayer, eyeHeight, postureOffsetY);
}

std::optional<EntityRenderPose> sampleReplaySubjectPose(core::replay::ReplaySampleTime const& sample) {
    auto const subject = subjectKey();
    if (!subject) return std::nullopt;
    return sampleReplayEntityPose(
        *subject,
        sample,
        isReplaySubjectRecorder(),
        isReplaySubjectPlayer(),
        gSubjectEyeHeight.load(std::memory_order_relaxed),
        replaySubjectPostureOffsetY()
    );
}

float sampleReplaySubjectViewWeight(core::replay::ReplaySampleTime const& sample) {
    if (!isReplaySubjectRecorder()) {
        // No recorded bed camera. Sleeping only publishes the fade the vignette and the hand already read.
        float const weight = replaySubjectPostureViewWeight();
        gSubjectViewWeight.store(weight, std::memory_order_relaxed);
        gSubjectSleepTicks.store(replaySubjectPostureSleepTicks(), std::memory_order_relaxed);
        return weight;
    }
    auto const  camera = sampleRecorderCamera(sample);
    float const weight = camera && camera->view ? camera->viewWeight : 0.0f;
    gSubjectViewWeight.store(weight, std::memory_order_relaxed);
    gSubjectSleepTicks.store(camera && camera->view ? camera->sleepTicks : 0.0f, std::memory_order_relaxed);
    return weight;
}

std::optional<float> sampleReplaySubjectFov(core::replay::ReplaySampleTime const& sample) {
    if (!isReplaySubjectRecorder()) return 70.0f;
    auto const camera = sampleRecorderCamera(sample);
    if (camera && camera->fov > 0.0f) return camera->fov;
    return std::nullopt;
}

} // namespace playback::visuals
