#include "playback/platform/windows/visuals/ReplayFirstPersonHandHooks.h"

#include "playback/core/replay/ReplaySampleTime.h"
#include "playback/platform/windows/game/HookGroup.h"
#include "playback/platform/windows/game/compat/OptionsCompat.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/platform/windows/game/AdaptiveHook.h"
#include "playback/platform/windows/game/Services.h"
#include "playback/platform/windows/game/compat/EntityCompat.h"
#include "playback/platform/windows/hooks/WindowsHookTeardown.h"
#include "playback/platform/windows/visuals/ReplayHandArm.h"
#include "playback/utils/Log.h"
#include "playback/profiles/TargetProfile.h"
#include "playback/platform/windows/visuals/ReplayEntityInterpolator.h"

#include "ll/api/memory/Hook.h"
#include "mc/client/game/ClientInputCallbacks.h"
#include "mc/client/game/ClientInstance.h"
#include "mc/client/gui/controls/UIControl.h"
#include "mc/client/gui/controls/renderers/HudVignetteRenderer.h"
#include "mc/client/gui/screens/InGamePlayScreen.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/client/renderer/BaseActorRenderContext.h"
#include "mc/client/renderer/actor/ActorRenderDispatcher.h"
#include "mc/client/renderer/game/ItemInHandRenderer.h"
#include "mc/client/renderer/game/LevelRendererPlayer.h"
#include "mc/client/renderer/screen/MinecraftUIRenderContext.h"
#include "mc/deps/core/math/Color.h"
#include "mc/deps/core/math/Matrix.h"
#include "mc/deps/core/string/HashedString.h"
#include "mc/deps/input/RectangleArea.h"
#include "mc/deps/vanilla_camera/VanillaCameraAPI.h"
#include "mc/deps/vanilla_components/PlayerBobComponent.h"
#include "mc/deps/vanilla_components/StateVectorComponent.h"
#include "mc/entity/components/AbilitiesComponent.h"
#include "mc/entity/components/ActorGameTypeComponent.h"
#include "mc/entity/components/ActorRotationComponent.h"
#include "mc/entity/components/ItemInUseComponent.h"
#include "mc/entity/components/WalkDistComponent.h"
#include "mc/entity/systems/VanillaOffsetSystem.h"
#include "mc/world/actor/Actor.h"
#include "mc/world/actor/ActorFlags.h"
#include "mc/world/actor/BuiltInActorComponents.h"
#include "mc/world/actor/Mob.h"
#include "mc/world/actor/player/AbilitiesIndex.h"
#include "mc/world/actor/player/Ability.h"
#include "mc/world/actor/player/Player.h"
#include "mc/world/actor/player/SerializedSkinImpl.h"
#include "mc/world/actor/player/SerializedSkinRef.h"
#if __has_include("mc/world/item/HandSlot.h")
#include "mc/world/item/HandSlot.h"
#endif
#include "mc/world/item/ItemStack.h"


#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace playback::visuals {

namespace {

game::HookGroup& handHooks();

constexpr int64_t MaxCatchUpTicks = 8;

thread_local int gPassDepth = 0;
std::atomic_bool gHandsInstalled{false};

Player* subjectPlayer() {
    if (!isReplayFirstPersonHandsInstalled()) return nullptr;
    auto* actor = replayHiddenActorInScope();
    return actor && actor->isPlayer() ? static_cast<Player*>(actor) : nullptr;
}

// The vanilla sleeping camera draws no hand. The synthetic subject's own sleeping flags are not proven, so the
// recorded sleep view counts as well.
bool subjectSleepSuppressesHand() {
    if (!isReplayFirstPersonHandsInstalled()) return false;
    auto const signals = replaySubjectSleepInScope();
    return signals && signals->sleeping();
}

// The vanilla hand mesh only exists for the local player. The pass copies the subject's items onto the observer
// and reports the subject's game type, so a spectator observer still draws that hand and skin.
Player& handPlayer(Player& player) { return player; }

struct HeightTracker {
    Player const* subject{};
    int64_t       tick{-1};
    HandArm       main;
    HandArm       off;
};

std::unique_ptr<HeightTracker> gHeights;

// The native renderer follows the local player's items and arm height; the subject's are applied before each pass.
void syncRenderer(ItemInHandRenderer& renderer, Player& subject) {
    auto const& carried = subject.getCarriedItem();
    auto const& offhand = subject.getOffhandSlot();
    int const   slot    = subject.getSelectedItemSlot();

    if (!gHeights) gHeights = std::make_unique<HeightTracker>();
    auto&      state   = *gHeights;
    auto const context = keyframe::currentCameraTimelineRenderContext();
    auto const time    = context ? context->time : core::replay::ReplaySampleTime{-1, 1};

    float mainHeight = 1.0f;
    float offHeight  = 1.0f;
    if (!time.isValid()) {
        state.tick = -1;
        snapHandArm(state.main, carried, slot);
        snapHandArm(state.off, offhand, HandOffhandSlot);
    } else {
        // Entities render at the tick after the sample time's floor, so the arm state spans [tick - 1, tick].
        int64_t const tick = time.requiredAppliedTick();
        if (state.subject != &subject || state.tick < 0 || tick < state.tick || tick - state.tick > MaxCatchUpTicks) {
            state.subject = &subject;
            state.tick    = tick;
            snapHandArm(state.main, carried, slot);
            snapHandArm(state.off, offhand, HandOffhandSlot);
        }
        while (state.tick < tick) {
            ++state.tick;
            stepHandArm(state.main, carried, slot);
            stepHandArm(state.off, offhand, HandOffhandSlot);
        }
        float const amount =
            std::clamp(static_cast<float>(time.value() - static_cast<long double>(tick - 1)), 0.0f, 1.0f);
        mainHeight = std::lerp(state.main.oldHeight, state.main.height, amount);
        offHeight  = std::lerp(state.off.oldHeight, state.off.height, amount);
    }

    // Old and current heights match so the native alpha cannot change the interpolated value.
    auto applyToRenderer = [&](auto& r) {
        if constexpr (requires { (*r.mHandAnimationState)[HandSlot::Mainhand].mItem; }) {
            auto& main           = (*r.mHandAnimationState)[HandSlot::Mainhand];
            auto& off            = (*r.mHandAnimationState)[HandSlot::Offhand];
            main.mItem           = state.main.item;
            main.mSlot           = state.main.slot;
            main.mHeight         = mainHeight;
            main.mPreviousHeight = mainHeight;
            off.mItem            = state.off.item;
            off.mHeight          = offHeight;
            off.mPreviousHeight  = offHeight;
        } else if constexpr (requires { r.mHandAnimationState; }) {
            using RendererT = std::remove_cvref_t<decltype(r)>;
            struct HandAnimation {
                ItemStack item;
                int       slot;
                float     height;
                float     oldHeight;
            };
            static_assert(sizeof(HandAnimation) == sizeof(typename RendererT::HandAnimationState));
            auto handAnimation = [&](HandSlot hand) -> HandAnimation& {
                return reinterpret_cast<HandAnimation&>((*r.mHandAnimationState)[hand]);
            };
            auto& main     = handAnimation(HandSlot::Mainhand);
            auto& off      = handAnimation(HandSlot::Offhand);
            main.item      = state.main.item;
            main.slot      = state.main.slot;
            main.height    = mainHeight;
            main.oldHeight = mainHeight;
            off.item       = state.off.item;
            off.height     = offHeight;
            off.oldHeight  = offHeight;
        } else {
            r.mItem             = state.main.item;
            r.mOffHandItem      = state.off.item;
            r.mSlot             = state.main.slot;
            r.mHeight           = mainHeight;
            r.mOldHeight        = mainHeight;
            r.mHeightOffHand    = offHeight;
            r.mOldHeightOffHand = offHeight;
        }
    };
    applyToRenderer(renderer);
}

// The game's view-bobbing setting; the hand bob follows it like the native first-person view does.
bool viewBobbingEnabled() {
    auto client = playback::game::clientInstance();
    return client && playback::game::compat::isViewBobbingEnabled(*client);
}

float wrapDegrees(float degrees) {
    degrees = std::fmod(degrees, 360.0f);
    if (degrees >= 180.0f) degrees -= 360.0f;
    if (degrees < -180.0f) degrees += 360.0f;
    return degrees;
}

// InGamePlayScreen::_renderItemInHand sways the hand on a spring driven by the player's turn rate when view
// bobbing is on: angleVel = clamp(0.8 angleVel + 0.2 turn / dt, +-50), then substeps of at
// most 1/120 s of vel += (-900 hand - 42 vel + 90 angleVel) h, hand += h vel; a velocity of 1000 resets it. dt comes
// from a wall clock clamped to 0.2 s and the turn from the observer, which only turns with the subject in live follow
// and ignores pause, seek and the export clock. The same spring runs here on the subject in replay time instead.
struct HandSway {
    Player const* subject{};
    long double   tick{-1.0L};
    Vec2          rotation{};
    Vec2          angleVel{};
    Vec2          hand{};
    Vec2          vel{};
    // Native clock minus steady_clock, in seconds; the smallest observed value is the closest to the true offset.
    double clockOffset{std::numeric_limits<double>::infinity()};
};

HandSway gSway;

constexpr long double HandSwayResetTicks  = 20.0L;
constexpr double      HandSwayClockMargin = 0.001;

void stepHandSway(HandSway& sway, Vec2 rotation, float dt) {
    Vec2 const turn{wrapDegrees(rotation.x - sway.rotation.x), wrapDegrees(rotation.y - sway.rotation.y)};
    sway.rotation   = rotation;
    sway.angleVel.x = std::clamp(sway.angleVel.x * 0.8f + turn.x / dt * 0.2f, -50.0f, 50.0f);
    sway.angleVel.y = std::clamp(sway.angleVel.y * 0.8f + turn.y / dt * 0.2f, -50.0f, 50.0f);
    for (float left = dt; left > 0.0f;) {
        float const h  = std::min(1.0f / 120.0f, left);
        left          -= h;
        sway.vel.x    += (sway.hand.x * -900.0f + sway.vel.x * -42.0f + sway.angleVel.x * 90.0f) * h;
        sway.vel.y    += (sway.hand.y * -900.0f + sway.vel.y * -42.0f + sway.angleVel.y * 90.0f) * h;
        sway.hand.x   += h * sway.vel.x;
        sway.hand.y   += h * sway.vel.y;
    }
    if (std::abs(sway.vel.x) >= 1000.0f || std::abs(sway.vel.y) >= 1000.0f) sway.vel = Vec2{};
}

double steadySeconds() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Writes the replay spring into the native fields so the native update only adds a negligible step: the observer's
// rotation is held still for the call and the native clock is set about 1 ms back, so the turn and dt are ~0.
class ScopedHandSway {
public:
    ScopedHandSway(InGamePlayScreen& screen, Player& observer, Player& subject)
    : mScreen(screen),
      mRotation(observer.mBuiltInComponents->mActorRotationComponent.get()) {
        auto*      subjectRotation = subject.mBuiltInComponents->mActorRotationComponent.get();
        auto const sample          = sampleReplaySubjectNausea(); // stamped with the subject's sample time
        if (!mRotation || !subjectRotation || !sample || !viewBobbingEnabled()) {
            mRotation  = nullptr;
            gSway.tick = -1.0L;
            return;
        }

        auto&      sway     = gSway;
        Vec2 const rotation = subjectRotation->mRot.get();
        if (sway.subject != &subject || sway.tick < 0.0L || sample->tick < sway.tick
            || sample->tick - sway.tick > HandSwayResetTicks) {
            sway.subject  = &subject;
            sway.rotation = rotation;
            sway.angleVel = Vec2{};
            sway.hand     = Vec2{};
            sway.vel      = Vec2{};
        } else if (sample->tick > sway.tick) {
            stepHandSway(sway, rotation, std::min(static_cast<float>((sample->tick - sway.tick) / 20.0L), 0.2f));
        }
        sway.tick = sample->tick;

        mSavedPrevious      = mRotation->mRotPrev.get();
        mRotation->mRotPrev = mRotation->mRot.get();
        mStart              = steadySeconds();
        // The first pass only measures the native clock; its own sway update runs unchanged.
        if (std::isfinite(sway.clockOffset)) {
            screen.mLastHandRotation   = sway.hand;
            screen.mLastHandVel        = Vec2{};
            screen.mLastPlayerAngleVel = Vec2{};
            screen.mLastPlayerRotation = mRotation->mRot.get();
            // A negative native dt is replaced by 0.2 s, so the margin covers the offset's measurement error.
            screen.mLastTime = mStart + sway.clockOffset - HandSwayClockMargin;
        }
        mWrittenTime = screen.mLastTime;
    }

    ~ScopedHandSway() {
        if (!mRotation) return;
        mRotation->mRotPrev = mSavedPrevious;
        // Only a native update stamps the clock; a skipped one would leave the written value and skew the offset.
        double const stamped = mScreen.mLastTime;
        if (stamped == mWrittenTime) return;
        double const offset = stamped - mStart;
        if (std::isfinite(offset)) gSway.clockOffset = std::min(gSway.clockOffset, offset);
    }

    ScopedHandSway(ScopedHandSway const&)            = delete;
    ScopedHandSway& operator=(ScopedHandSway const&) = delete;

private:
    InGamePlayScreen&       mScreen;
    ActorRotationComponent* mRotation{};
    Vec2                    mSavedPrevious{};
    double                  mStart{};
    double                  mWrittenTime{};
};

// The scope hides the subject with Invisible flags; its hands must render without them.
class ScopedHandPass {
public:
    explicit ScopedHandPass(Player& subject)
    : mSubject(subject),
      mOuter(gPassDepth == 0),
      mInvisible(subject.getStatusFlag(ActorFlags::Invisible)),
      mHiddenWhenInvisible(subject.getStatusFlag(ActorFlags::HiddenWhenInvisible)) {
        if (mOuter) {
            game::compat::setActorStatusFlag(mSubject, ActorFlags::Invisible, false);
            game::compat::setActorStatusFlag(mSubject, ActorFlags::HiddenWhenInvisible, false);

            // The scope leaves the subject's movement in place; with bobbing off it must read as standing still.
            mStateVector = mSubject.mBuiltInComponents->mStateVectorComponent.get();
            if (mStateVector) {
                mPosDelta = mStateVector->mPosDelta.get();
                if (!viewBobbingEnabled()) mStateVector->mPosDelta = Vec3{};
            }
        }
        ++gPassDepth;
    }

    ~ScopedHandPass() {
        --gPassDepth;
        if (mOuter) {
            if (mStateVector) mStateVector->mPosDelta = mPosDelta;
            game::compat::setActorStatusFlag(mSubject, ActorFlags::HiddenWhenInvisible, mHiddenWhenInvisible);
            game::compat::setActorStatusFlag(mSubject, ActorFlags::Invisible, mInvisible);
        }
    }

    ScopedHandPass(ScopedHandPass const&)            = delete;
    ScopedHandPass& operator=(ScopedHandPass const&) = delete;

private:
    Player&               mSubject;
    bool                  mOuter;
    bool                  mInvisible;
    bool                  mHiddenWhenInvisible;
    StateVectorComponent* mStateVector{};
    Vec3                  mPosDelta{};
};

LL_TYPE_INSTANCE_HOOK(HandGameTypeHook, ll::memory::HookPriority::High, Player, &Player::getPlayerGameType, GameType) {
    auto lease = handHooks().tryEnter();
    if (!lease) return origin();
    if (gPassDepth > 0 && isLocalPlayer()) {
        auto* subject = subjectPlayer();
        if (subject && subject != this) {
            auto const type = subject->getPlayerGameType();
            if (type != GameType::Spectator && type != GameType::Default && type != GameType::Undefined) return type;
            return GameType::Survival;
        }
    }
    return origin();
}

// The hand gate inside _renderItemInHand reads the local player's ActorGameTypeComponent: Spectator,
// or Default under a Spectator level default, hides the hand. The component reports the subject's mode for the call.
class ScopedObserverGameType {
public:
    ScopedObserverGameType(Player& observer, Player& subject)
    : mComponent(observer.getEntityContext().tryGetComponent<ActorGameTypeComponent>().as_ptr()) {
        if (!mComponent) return;
        mSaved                = mComponent->mGameType;
        auto const type       = subject.getPlayerGameType();
        mComponent->mGameType = type != GameType::Spectator && type != GameType::Default && type != GameType::Undefined
                                  ? type
                                  : GameType::Survival;
    }

    ~ScopedObserverGameType() {
        if (mComponent) mComponent->mGameType = mSaved;
    }

    ScopedObserverGameType(ScopedObserverGameType const&)            = delete;
    ScopedObserverGameType& operator=(ScopedObserverGameType const&) = delete;

private:
    ActorGameTypeComponent* mComponent;
    GameType                mSaved{};
};

// The hand pass draws the observer, so the subject's swing and item-use state stands in for it during the pass.
class ScopedHandAction {
public:
    ScopedHandAction(Player& observer, Player& subject) : mObserver(observer) {
        mAttackAnim  = observer.mAttackAnim;
        mOAttackAnim = observer.mOAttackAnim;
        mSwingTime   = observer.mSwingTime;
        mItemInUse   = observer.mItemInUse.get();

        observer.mAttackAnim  = static_cast<float>(subject.mAttackAnim);
        observer.mOAttackAnim = static_cast<float>(subject.mOAttackAnim);
        observer.mSwingTime   = static_cast<int>(subject.mSwingTime);
        observer.mItemInUse   = subject.mItemInUse.get();

        auto swapSwinging = [&](auto& obs, auto& sub) {
            if constexpr (requires { obs.mSwingingHand; }) {
                mSwingingHand     = obs.mSwingingHand;
                obs.mSwingingHand = static_cast<decltype(mSwingingHand)>(sub.mSwingingHand);
            } else {
                mSwinging     = obs.mSwinging;
                obs.mSwinging = static_cast<bool>(sub.mSwinging);
            }
        };
        swapSwinging(observer, subject);

        auto& context = observer.getEntityContext();
        if (auto current = context.tryGetComponent<ItemInUseComponent>()) mSavedUse = *current;
        if (auto use = subject.getEntityContext().tryGetComponent<ItemInUseComponent>()) {
            context.getOrAddComponent<ItemInUseComponent>() = *use;
        } else if (mSavedUse) {
            context.removeComponent<ItemInUseComponent>();
        }
    }

    ~ScopedHandAction() {
        mObserver.mAttackAnim  = mAttackAnim;
        mObserver.mOAttackAnim = mOAttackAnim;
        mObserver.mSwingTime   = mSwingTime;
        auto restoreSwinging   = [&](auto& obs) {
            if constexpr (requires { obs.mSwingingHand; }) {
                obs.mSwingingHand = mSwingingHand;
            } else {
                obs.mSwinging = mSwinging;
            }
        };
        restoreSwinging(mObserver);
        mObserver.mItemInUse = mItemInUse;

        auto& context = mObserver.getEntityContext();
        if (mSavedUse) context.getOrAddComponent<ItemInUseComponent>() = *mSavedUse;
        else context.removeComponent<ItemInUseComponent>();
    }

    ScopedHandAction(ScopedHandAction const&)            = delete;
    ScopedHandAction& operator=(ScopedHandAction const&) = delete;

private:
    Player& mObserver;
    float   mAttackAnim{};
    float   mOAttackAnim{};
    int     mSwingTime{};
    bool    mSwinging{};
#if __has_include("mc/world/item/HandSlot.h")
    std::optional<HandSlot> mSwingingHand;
#endif
    PlayerItemInUse                   mItemInUse;
    std::optional<ItemInUseComponent> mSavedUse;
};

class ScopedObserverItems {
public:
    ScopedObserverItems(Player& observer, Player& subject)
    : mObserver(observer),
      mSavedCarried(observer.getCarriedItem()),
      mSavedOffhand(observer.getOffhandSlot()) {
        observer.setCarriedItem(subject.getCarriedItem());
        observer.setOffhandSlot(subject.getOffhandSlot());
    }

    ~ScopedObserverItems() {
        mObserver.setCarriedItem(mSavedCarried);
        mObserver.setOffhandSlot(mSavedOffhand);
    }

    ScopedObserverItems(ScopedObserverItems const&)            = delete;
    ScopedObserverItems& operator=(ScopedObserverItems const&) = delete;

private:
    Player&   mObserver;
    ItemStack mSavedCarried;
    ItemStack mSavedOffhand;
};

LL_TYPE_INSTANCE_HOOK(
    HandItemInHandHook,
    ll::memory::HookPriority::High,
    InGamePlayScreen,
    &InGamePlayScreen::$_renderItemInHand,
    void,
    ScreenContext& screenContext,
    Player&        player
) {
    auto lease = handHooks().tryEnter();
    if (!lease) return origin(screenContext, player);
    auto* subject = player.isLocalPlayer() ? subjectPlayer() : nullptr;
    if (!subject) {
        origin(screenContext, player);
        return;
    }
    if (subjectSleepSuppressesHand()) return;
    ScopedObserverItems    items(player, *subject);
    ScopedHandPass         pass(*subject);
    ScopedObserverGameType gameType(player, *subject);
    ScopedHandAction       action(player, *subject);
    ScopedHandSway         sway(*this, player, *subject);
    origin(screenContext, player);
}

// Keeps the observer's renderer id resolvable in ActorRenderDispatcher for the first-person arm/attachable pass.
// ClientSkinSystem registers persona skins under a session-local id asynchronously on the subject actor; if the
// observer still holds the recorded id (or the skin is still loading), first-person hand and attachable rendering
// bails early and hides both the arm and every attachable (bow, crossbow, trident, shield, spyglass).
class ScopedObserverHandRenderer {
public:
    ScopedObserverHandRenderer(BaseActorRenderContext& context, Player& player, Player* subject) : mPlayer(player) {
        if (!subject || !player.isLocalPlayer()) return;
        auto* const dispatcher = context.mEntityRenderDispatcher.get();
        if (!dispatcher) return;

        static HashedString const defaultPlayerRendererId{"minecraft:player"};
        bool const subjectHasRenderer = dispatcher->getRenderer(subject->getActorRendererId()) != nullptr;
        if (!subjectHasRenderer && dispatcher->getRenderer(player.getActorRendererId()) != nullptr) return;

        HashedString const targetRendererId =
            subjectHasRenderer ? subject->getActorRendererId() : defaultPlayerRendererId;
        if (player.mActorRendererId.get() != targetRendererId) {
            mSavedRendererId = player.mActorRendererId.get();
            mSwapped         = true;
            player.setActorRendererId(targetRendererId);
        }
    }

    ~ScopedObserverHandRenderer() {
        if (mSwapped) mPlayer.setActorRendererId(mSavedRendererId);
    }

    ScopedObserverHandRenderer(ScopedObserverHandRenderer const&)            = delete;
    ScopedObserverHandRenderer& operator=(ScopedObserverHandRenderer const&) = delete;

private:
    Player&      mPlayer;
    HashedString mSavedRendererId;
    bool         mSwapped{};
};

// The spectator observer is not marked on-screen by the world pass, so query.is_on_screen evaluates false
// during first-person hand and attachable rendering unless forced true for the pass.
class ScopedObserverOnScreen {
public:
    explicit ScopedObserverOnScreen(Player& observer)
    : mObserver(observer),
      mSavedIsOnScreen(observer.mIsOnScreen),
      mSavedUpdateBonesAndEffects(observer.mUpdateBonesAndEffects) {
        observer.mIsOnScreen            = true;
        observer.mUpdateBonesAndEffects = true;
    }

    ~ScopedObserverOnScreen() {
        mObserver.mIsOnScreen            = mSavedIsOnScreen;
        mObserver.mUpdateBonesAndEffects = mSavedUpdateBonesAndEffects;
    }

    ScopedObserverOnScreen(ScopedObserverOnScreen const&)            = delete;
    ScopedObserverOnScreen& operator=(ScopedObserverOnScreen const&) = delete;

private:
    Player& mObserver;
    bool    mSavedIsOnScreen{};
    bool    mSavedUpdateBonesAndEffects{};
};

bool hasSubjectPlayer() { return subjectPlayer() != nullptr; }

template <typename OriginFn>
void withRenderFirstPerson(
    ItemInHandRenderer&     renderer,
    BaseActorRenderContext& context,
    bool                    guardObserverHandRenderer,
    OriginFn&&              invokeOrigin
) {
    auto* subject = subjectPlayer();
    if (!subject) {
        invokeOrigin();
        return;
    }
    if (subjectSleepSuppressesHand()) return;
    syncRenderer(renderer, *subject);
    ScopedHandPass pass(*subject);
    if (auto* observer = context.mClientInstance.getLocalPlayer()) {
        if (guardObserverHandRenderer) {
            ScopedObserverHandRenderer rendererGuard(context, *observer, subject);
            ScopedObserverOnScreen     onScreenGuard(*observer);
            invokeOrigin();
            return;
        }
        ScopedObserverOnScreen onScreenGuard(*observer);
        invokeOrigin();
        return;
    }
    invokeOrigin();
}

template <typename OriginFn>
void withObserverHandRenderer(BaseActorRenderContext& context, Player& player, OriginFn&& invokeOrigin) {
    ScopedObserverHandRenderer rendererGuard(context, player, subjectPlayer());
    invokeOrigin();
}

template <typename T>
inline constexpr bool kHasModernRenderFirstPerson =
    requires(T& r, BaseActorRenderContext& ctx, Matrix const& m, ItemContextFlags f) {
        r.renderFirstPerson(ctx, m, f);
    };

template <typename T>
inline constexpr bool kHasRenderOffhandItem =
    requires(T& r, BaseActorRenderContext& ctx, Player& p, ItemContextFlags f) { r.renderOffhandItem(ctx, p, f); };

template <typename ScreenT = InGamePlayScreen>
struct HandShowHook
: game::MemberHookBase<HandShowHook<ScreenT>, ScreenT, ll::memory::HookPriority::High, bool() const> {
    static auto identifier() { return &ScreenT::_showHand; }

    bool detour() const {
        auto lease = handHooks().tryEnter();
        return this->origin() || (lease && hasSubjectPlayer());
    }
};

template <typename T = ItemInHandRenderer>
struct HandRenderFirstPersonLegacyHook : game::MemberHookBase<
                                             HandRenderFirstPersonLegacyHook<T>,
                                             T,
                                             ll::memory::HookPriority::High,
                                             void(BaseActorRenderContext&, ItemContextFlags)> {
    static auto identifier() { return &T::renderFirstPerson; }

    void detour(BaseActorRenderContext& context, ItemContextFlags itemFlags) {
        auto lease = handHooks().tryEnter();
        if (!lease) return this->origin(context, itemFlags);
        withRenderFirstPerson(*this, context, false, [&] { this->origin(context, itemFlags); });
    }
};

template <typename T = ItemInHandRenderer>
struct HandRenderFirstPersonModernHook : game::MemberHookBase<
                                             HandRenderFirstPersonModernHook<T>,
                                             T,
                                             ll::memory::HookPriority::High,
                                             void(BaseActorRenderContext&, Matrix const&, ItemContextFlags)> {
    static auto identifier() { return &T::renderFirstPerson; }

    void detour(BaseActorRenderContext& context, Matrix const& prevProj, ItemContextFlags itemFlags) {
        auto lease = handHooks().tryEnter();
        if (!lease) return this->origin(context, prevProj, itemFlags);
        withRenderFirstPerson(*this, context, true, [&] { this->origin(context, prevProj, itemFlags); });
    }
};

template <typename T = ItemInHandRenderer>
struct HandHandsHook
: game::MemberHookBase<HandHandsHook<T>, T, ll::memory::HookPriority::High, void(BaseActorRenderContext&, Player&)> {
    static auto identifier() { return &T::_renderFirstPersonHandsAndAttachables; }

    void detour(BaseActorRenderContext& context, Player& player) {
        auto lease = handHooks().tryEnter();
        if (!lease) return this->origin(context, player);
        auto& target = handPlayer(player);
        withObserverHandRenderer(context, target, [&] { this->origin(context, target); });
    }
};

template <typename T = ItemInHandRenderer>
struct HandMainHandHook : game::MemberHookBase<
                              HandMainHandHook<T>,
                              T,
                              ll::memory::HookPriority::High,
                              void(BaseActorRenderContext&, Player&, float, float, float)> {
    static auto identifier() { return &T::_renderItemInMainHand; }

    void
    detour(BaseActorRenderContext& context, Player& player, float inverseArmHeight, float attackValue, float unknown) {
        auto lease = handHooks().tryEnter();
        if (!lease) return this->origin(context, player, inverseArmHeight, attackValue, unknown);
        this->origin(context, handPlayer(player), inverseArmHeight, attackValue, unknown);
    }
};

template <typename T = ItemInHandRenderer>
struct HandOffhandHook : game::MemberHookBase<
                             HandOffhandHook<T>,
                             T,
                             ll::memory::HookPriority::High,
                             void(BaseActorRenderContext&, Player&, float, float, float)> {
    static auto identifier() { return &T::_renderItemInOffhand; }

    void detour(BaseActorRenderContext& context, Player& player, float a, float b, float c) {
        auto lease = handHooks().tryEnter();
        if (!lease) return this->origin(context, player, a, b, c);
        this->origin(context, handPlayer(player), a, b, c);
    }
};

template <typename T = ItemInHandRenderer>
struct HandShouldRenderOffhandHook
: game::MemberHookBase<HandShouldRenderOffhandHook<T>, T, ll::memory::HookPriority::High, bool(Player&) const> {
    static auto identifier() { return &T::_shouldRenderOffhandItem; }

    bool detour(Player& player) const {
        auto lease = handHooks().tryEnter();
        if (!lease) return this->origin(player);
        return this->origin(handPlayer(player));
    }
};

template <typename T = ItemInHandRenderer>
struct HandMainhandItemHook : game::MemberHookBase<
                                  HandMainhandItemHook<T>,
                                  T,
                                  ll::memory::HookPriority::High,
                                  void(BaseActorRenderContext&, Player&, ItemContextFlags)> {
    static auto identifier() { return &T::renderMainhandItem; }

    void detour(BaseActorRenderContext& context, Player& player, ItemContextFlags itemFlags) {
        auto lease = handHooks().tryEnter();
        if (!lease) return this->origin(context, player, itemFlags);
        this->origin(context, handPlayer(player), itemFlags);
    }
};

template <typename T = ItemInHandRenderer>
struct HandOffhandItemLegacyHook : game::MemberHookBase<
                                       HandOffhandItemLegacyHook<T>,
                                       T,
                                       ll::memory::HookPriority::High,
                                       void(BaseActorRenderContext&, Player&, ItemContextFlags)> {
    static auto identifier() { return &T::renderOffhandItem; }

    void detour(BaseActorRenderContext& context, Player& player, ItemContextFlags itemFlags) {
        auto lease = handHooks().tryEnter();
        if (!lease) return this->origin(context, player, itemFlags);
        this->origin(context, handPlayer(player), itemFlags);
    }
};

template <typename T = ItemInHandRenderer>
struct HandOffhandItemModernHook : game::MemberHookBase<
                                       HandOffhandItemModernHook<T>,
                                       T,
                                       ll::memory::HookPriority::High,
                                       void(BaseActorRenderContext&, Player&, ItemContextFlags)> {
    static auto identifier() { return &T::renderOffhandItem; }

    void detour(BaseActorRenderContext& context, Player& player, ItemContextFlags itemFlags) {
        auto lease = handHooks().tryEnter();
        if (!lease) return this->origin(context, player, itemFlags);
        auto& target = handPlayer(player);
        withObserverHandRenderer(context, target, [&] { this->origin(context, target, itemFlags); });
    }
};

LL_TYPE_INSTANCE_HOOK(
    HandMiniMapHook,
    ll::memory::HookPriority::High,
    ItemInHandRenderer,
    &ItemInHandRenderer::_renderMiniMapHand,
    void,
    BaseActorRenderContext& context,
    Player&                 player,
    bool                    inOffhand
) {
    auto lease = handHooks().tryEnter();
    if (!lease) return origin(context, player, inOffhand);
    origin(context, handPlayer(player), inOffhand);
}

// LevelRendererPlayer::bobView reads its bob from IClientInstance::getCameraEntity, the observer while following:
// WalkDistComponent, PlayerBobComponent and the interpolated Mob::mOTilt / mTilt pair.
// The subject's values stand in for one call so the first-person view and the held map sway with the recorded walk.
class ScopedObserverBob {
public:
    ScopedObserverBob(Mob& observer, Mob& subject) : mObserver(observer) {
        auto& to   = observer.getEntityContext();
        auto& from = subject.getEntityContext();
        mWalk      = to.tryGetComponent<WalkDistComponent>();
        mBob       = to.tryGetComponent<PlayerBobComponent>();
        auto walk  = from.tryGetComponent<WalkDistComponent>();
        auto bob   = from.tryGetComponent<PlayerBobComponent>();
        if (!mWalk || !mBob || !walk || !bob) {
            mWalk = nullptr;
            return;
        }
        mSavedWalk      = *mWalk;
        mSavedBob       = *mBob;
        mSavedOTilt     = observer.mOTilt;
        mSavedTilt      = observer.mTilt;
        *mWalk          = *walk;
        *mBob           = *bob;
        observer.mOTilt = subject.mOTilt;
        observer.mTilt  = subject.mTilt;
    }

    ~ScopedObserverBob() {
        if (!mWalk) return;
        *mWalk           = mSavedWalk;
        *mBob            = mSavedBob;
        mObserver.mOTilt = mSavedOTilt;
        mObserver.mTilt  = mSavedTilt;
    }

    ScopedObserverBob(ScopedObserverBob const&)            = delete;
    ScopedObserverBob& operator=(ScopedObserverBob const&) = delete;

private:
    Mob&                mObserver;
    WalkDistComponent*  mWalk{};
    PlayerBobComponent* mBob{};
    WalkDistComponent   mSavedWalk{};
    PlayerBobComponent  mSavedBob{};
    float               mSavedOTilt{};
    float               mSavedTilt{};
};

LL_TYPE_INSTANCE_HOOK(
    BobViewHook,
    ll::memory::HookPriority::High,
    LevelRendererPlayer,
    &LevelRendererPlayer::bobView,
    void,
    ::Matrix& view,
    float     alpha
) {
    auto lease = handHooks().tryEnter();
    if (!lease) return origin(view, alpha);
    auto* subject = isReplaySubjectViewDriven() ? subjectPlayer() : nullptr;
    auto  client  = subject ? playback::game::clientInstance() : nullptr;
    auto* local   = client ? client->getLocalPlayer() : nullptr;
    if (!local || static_cast<Actor*>(local) == static_cast<Actor*>(subject)) {
        origin(view, alpha);
        return;
    }
    // The subject's walk distance advances per replay tick; the native alpha only matches the replay at 1x.
    if (auto const context = keyframe::currentCameraTimelineRenderContext(); context && context->time.isValid()) {
        auto const tick = context->time.requiredAppliedTick();
        alpha = std::clamp(static_cast<float>(context->time.value() - static_cast<long double>(tick - 1)), 0.0f, 1.0f);
    }
    ScopedObserverBob swap(*local, *subject);
    origin(view, alpha);
}

thread_local int gOverlayCameraTargetDepth = 0;

// Marks overlay passes (`_renderLevelPrep`, `_shouldRenderFirstPersonObjects`) so `CameraTargetHook` only redirects
// the camera target inside overlay rendering without x64 unwind/instruction scanning.
// `_renderTransparentFirstPerson3DObjects` stays on the observer: its portal overlay reads LocalPlayer-only fields
// that a remote subject lacks, and it hands its actor to `_renderItemInHand`, which copies the subject's items onto
// the observer itself.
struct ScopedOverlayCameraTarget {
    ScopedOverlayCameraTarget() noexcept { ++gOverlayCameraTargetDepth; }
    ~ScopedOverlayCameraTarget() { --gOverlayCameraTargetDepth; }

    ScopedOverlayCameraTarget(ScopedOverlayCameraTarget const&)            = delete;
    ScopedOverlayCameraTarget& operator=(ScopedOverlayCameraTarget const&) = delete;
};

LL_TYPE_INSTANCE_HOOK(
    OverlayRenderLevelPrepHook,
    ll::memory::HookPriority::High,
    InGamePlayScreen,
    &InGamePlayScreen::$_renderLevelPrep,
    void,
    ScreenContext& screenContext,
    LevelRenderer& levelRenderer,
    Actor&         cameraEntity
) {
    auto lease = handHooks().tryEnter();
    if (!lease) return origin(screenContext, levelRenderer, cameraEntity);
    ScopedOverlayCameraTarget guard;
    origin(screenContext, levelRenderer, cameraEntity);
}

LL_TYPE_INSTANCE_HOOK(
    OverlayShouldRenderFirstPersonObjectsHook,
    ll::memory::HookPriority::High,
    InGamePlayScreen,
    &InGamePlayScreen::$_shouldRenderFirstPersonObjects,
    bool,
    LevelRenderer& levelRenderer
) {
    auto lease = handHooks().tryEnter();
    if (!lease) return origin(levelRenderer);
    ScopedOverlayCameraTarget guard;
    return origin(levelRenderer);
}

// Follow mode parks the observer on the subject, so only the overlays are redirected; the render list and name tags
// keep the observer.
LL_TYPE_INSTANCE_HOOK(
    CameraTargetHook,
    ll::memory::HookPriority::High,
    ClientInstance,
    &ClientInstance::$getCameraTargetActor,
    Actor*
) {
    auto lease = handHooks().tryEnter();
    if (!lease) return origin();
    auto* actor = origin();
    if (!actor || !actor->isPlayer() || !static_cast<Player*>(actor)->isLocalPlayer()) return actor;
    auto* subject = subjectPlayer();
    if (!subject || gOverlayCameraTargetDepth <= 0) return actor;
    // The scope overlay reads LocalPlayer-only members, which a remote subject lacks; it follows the observer via
    // isScoping.
    bool const usingItem = !subject->mItemInUse->mItem->isNull();
    return !subject->isScoping() && !usingItem ? subject : actor;
}

// Vanilla darkens a sleeping player's screen with PlayerSleepFadeEffectSystem::Fade, which runs the registry-context
// CameraFadeEffectComponent animation: a full-screen quad of colour (16, 16, 32) / 255 whose alpha rises linearly from
// 0 to 0.863 over 5 s and holds while the player sleeps; PlayerSleepFadeEffectSystem::Wakeup clears it instantly.
// The observer never sleeps, so that component stays idle during a replay. The recorded sleep ticks drive the same
// curve here, drawn as a full-screen fill from the HUD vignette pass.
constexpr float SleepFadeSeconds  = 5.0f;
constexpr float SleepFadeTargetA  = 0.863f;
constexpr float SleepFadeTickRate = 20.0f;
constexpr float SleepFadeRed      = 16.0f / 255.0f;
constexpr float SleepFadeGreen    = 16.0f / 255.0f;
constexpr float SleepFadeBlue     = 32.0f / 255.0f;

LL_TYPE_INSTANCE_HOOK(
    SleepVignetteHook,
    ll::memory::HookPriority::High,
    HudVignetteRenderer,
    &HudVignetteRenderer::$render,
    void,
    MinecraftUIRenderContext& renderContext,
    IClientInstance&          client,
    UIControl&                owner,
    int                       pass
) {
    auto lease = handHooks().tryEnter();
    if (!lease) return origin(renderContext, client, owner, pass);
    // The fill uses the vignette control size.
    auto const  size              = owner.mSize.get();
    float const w                 = size.x;
    float const h                 = size.y;
    bool const  thirdPersonFollow = isReplaySubjectThirdPerson() && isReplaySubjectFollowed();
    if (isReplayFirstPersonHandsInstalled() && isReplaySubjectViewDriven() && !thirdPersonFollow
        && replaySubjectViewWeight() > 0.0f) {
        float const progress =
            std::clamp(replaySubjectSleepTicks() / (SleepFadeSeconds * SleepFadeTickRate), 0.0f, 1.0f);
        float const alpha = SleepFadeTargetA * progress;
        if (alpha > 0.0f) {
            auto const area = [&]<typename Rect>(std::type_identity<Rect>) {
                if constexpr (requires { Rect{0.0f, 0.0f, w, h, false}; }) {
                    return Rect{0.0f, 0.0f, w, h, false};
                } else {
                    Rect r{};
                    r._x0 = 0.0f;
                    r._x1 = w;
                    r._y0 = 0.0f;
                    r._y1 = h;
                    return r;
                }
            }(std::type_identity<RectangleArea>{});
            renderContext.fillRectangle(area, mce::Color(SleepFadeRed, SleepFadeGreen, SleepFadeBlue, 1.0f), alpha);
        }
    }
    origin(renderContext, client, owner, pass);
}

// The recorded perspective is first person; a toggle while following would be undone by the follow loop anyway.
LL_TYPE_STATIC_HOOK(
    TogglePerspectiveHook,
    ll::memory::HookPriority::High,
    ClientInputCallbacks,
    &ClientInputCallbacks::handleTogglePerspectiveButtonPress,
    void,
    IClientInstance& client
) {
    auto lease = handHooks().tryEnter();
    if (!lease) return origin(client);
    if (isReplayFirstPersonHandsInstalled() && isReplaySubjectFollowed()) return;
    origin(client);
}

LL_TYPE_INSTANCE_HOOK(PlayerIsScopingHook, ll::memory::HookPriority::High, Player, &Player::isScoping, bool) {
    auto lease = handHooks().tryEnter();
    if (!lease) return origin();
    bool const scoping = origin();
    if (!isLocalPlayer()) return scoping;
    auto* subject = subjectPlayer();
    return scoping || !subject || subject == this ? scoping : subject->isScoping();
}

// Vanilla grows the distortion 0.0066667 per tick while nausea lasts over 60 ticks and fades it 0.05 per tick.
struct NauseaRamp {
    bool        valid{};
    bool        active{};
    long double tick{};
    float       level{};
};

// A nether portal adds 0.0125 per tick and fades 0.05. It is not the nausea effect.
struct PortalRamp {
    bool        valid{};
    long double tick{};
    float       level{};
};

NauseaRamp       gNausea;
PortalRamp       gPortal;
std::atomic_bool gNauseaDistorting{false};

float advanceNausea(SubjectNauseaSample const& sample) {
    auto& ramp = gNausea;
    if (ramp.valid) {
        float const ticks = static_cast<float>(std::clamp<long double>(sample.tick - ramp.tick, 0.0L, 8.0L));
        ramp.level        = std::clamp(ramp.level + (sample.active ? 0.0066667f : -0.05f) * ticks, 0.0f, 1.0f);
    }
    ramp.valid  = true;
    ramp.tick   = sample.tick;
    ramp.active = sample.active;
    return ramp.level;
}

float advancePortal(SubjectNauseaSample const& sample) {
    auto& ramp = gPortal;
    // A seek backwards must not keep a warp that belongs to a later tick.
    if (!ramp.valid || sample.tick < ramp.tick) ramp.level = 0.0f;
    else {
        float const ticks = static_cast<float>(std::clamp<long double>(sample.tick - ramp.tick, 0.0L, 8.0L));
        ramp.level        = std::clamp(ramp.level + (sample.insidePortal ? 0.0125f : -0.05f) * ticks, 0.0f, 1.0f);
    }
    ramp.valid = true;
    ramp.tick  = sample.tick;
    return ramp.level;
}

void resetWarp() {
    gNausea = NauseaRamp{};
    gPortal = PortalRamp{};
    gNauseaDistorting.store(false, std::memory_order_release);
}

// The distortion reads the observer's own effects, which have none; follow mode feeds it the subject's nausea.
// A portal uses the same data at 20 per tick; nausea, when it is warping, stays at 7 and hides the purple screen.
LL_TYPE_INSTANCE_HOOK(
    PortalDataHook,
    ll::memory::HookPriority::High,
    VanillaCameraAPI,
    &VanillaCameraAPI::$tryGetPortalData,
    std::optional<IVanillaCameraAPI::PortalData>
) {
    auto lease = handHooks().tryEnter();
    if (!lease || !isReplayFirstPersonHandsInstalled()) return origin();
    auto       data   = origin();
    auto const sample = sampleReplaySubjectNausea();
    if (!sample) {
        resetWarp();
        return data;
    }
    float const nausea = advanceNausea(*sample);
    float const portal = sample->present ? 0.0f : advancePortal(*sample);
    float const level  = std::max(nausea, portal);
    gNauseaDistorting.store(level > 0.0f && data.has_value(), std::memory_order_release);
    if (level <= 0.0f || !data) return data;
    data->mTime = std::max(data->mTime, level);
    // The game spins by speed * (frame alpha + client tick), a clock that keeps running while the replay is paused.
    // Confusion keeps the slow wobble for the whole effect, including its fade. A portal alone spins faster.
    float const speed = sample->present ? 7.0f : 20.0f;
    data->mRotation   = static_cast<float>(static_cast<long double>(speed) * sample->tick);
    return data;
}

// Writes the subject's portal time onto the observer and clears NoClip for one vanilla overlay call, then restores
// both.
struct ScopedObserverOverlay {
    LocalPlayer*         player{};
    float                portal{};
    float                oldPortal{};
    bool                 abilities{};
    std::vector<uint8_t> noclip;

    ScopedObserverOverlay(LocalPlayer& local, float level) : player(&local) {
        portal                   = local.mPortalEffectTime;
        oldPortal                = local.mOPortalEffectTime;
        local.mPortalEffectTime  = level;
        local.mOPortalEffectTime = level;
        if (auto* component = local.getEntityContext().tryGetComponent<AbilitiesComponent>().as_ptr()) {
            abilities    = true;
            auto& layers = component->mAbilities->mLayers.get();
            noclip.resize(layers.size());
            for (size_t i = 0; i < layers.size() && i < noclip.size(); ++i) {
                auto& ability            = layers[i].mAbilities.get()[static_cast<size_t>(AbilitiesIndex::NoClip)];
                noclip[i]                = static_cast<uint8_t>(ability.mValue->mBoolVal);
                ability.mValue->mBoolVal = false;
            }
        }
    }

    ~ScopedObserverOverlay() {
        if (!player) return;
        player->mPortalEffectTime  = portal;
        player->mOPortalEffectTime = oldPortal;
        if (!abilities) return;
        if (auto* component = player->getEntityContext().tryGetComponent<AbilitiesComponent>().as_ptr()) {
            auto& layers = component->mAbilities->mLayers.get();
            for (size_t i = 0; i < layers.size() && i < noclip.size(); ++i) {
                layers[i].mAbilities.get()[static_cast<size_t>(AbilitiesIndex::NoClip)].mValue->mBoolVal =
                    noclip[i] != 0;
            }
        }
    }
};

thread_local bool   gOverlaySample = false;
thread_local Actor* gOverlayLocal  = nullptr;

// On 26.50+, the observer's own render offset sits on a block face and the overlay strobes, so the pass samples the
// subject.
LL_TYPE_STATIC_HOOK(
    OverlayEyeSampleHook,
    ll::memory::HookPriority::High,
    VanillaOffsetSystem,
    &VanillaOffsetSystem::getCameraPosition,
    Vec3,
    Actor const& actor,
    float        alpha
) {
    auto lease = handHooks().tryEnter();
    if (!lease) return origin(actor, alpha);
    if (gOverlaySample && &actor == gOverlayLocal) {
        if (auto* subject = subjectPlayer()) return origin(*subject, alpha);
    }
    return origin(actor, alpha);
}

struct ScopedOverlaySample {
    explicit ScopedOverlaySample(Actor* local) {
        gOverlayLocal  = local;
        gOverlaySample = true;
    }

    ~ScopedOverlaySample() {
        gOverlaySample = false;
        gOverlayLocal  = nullptr;
    }
};

// The flame quads call Actor::isOnFire on the camera actor. The observer is never burning; the subject is.
LL_TYPE_INSTANCE_HOOK(OverlayOnFireHook, ll::memory::HookPriority::High, Actor, &Actor::$isOnFire, bool) {
    auto lease = handHooks().tryEnter();
    if (!lease) return origin();
    if (gOverlaySample && this == gOverlayLocal) {
        if (auto* subject = subjectPlayer(); subject && static_cast<Actor*>(subject) != this)
            return game::compat::isActorOnFire(*subject);
    }
    return origin();
}

// The purple warp and the flames draw here. Redirecting its actor would read past a remote player.
LL_TYPE_INSTANCE_HOOK(
    TransparentOverlayHook,
    ll::memory::HookPriority::High,
    InGamePlayScreen,
    &InGamePlayScreen::$_renderTransparentFirstPerson3DObjects,
    void,
    ScreenContext& screenContext,
    LevelRenderer& levelRenderer
) {
    auto lease = handHooks().tryEnter();
    if (!lease) return origin(screenContext, levelRenderer);
    bool const firstPerson = (isReplaySubjectFollowed() || isReplaySubjectHiddenFor(SubjectHideReason::Export))
                          && !isReplaySubjectThirdPerson();
    auto* subject = firstPerson && isReplayFirstPersonHandsInstalled() ? replayHiddenActorInScope() : nullptr;
    if (!subject) {
        origin(screenContext, levelRenderer);
        return;
    }
    auto const sample = sampleReplaySubjectNausea();
    if (!sample) {
        resetWarp();
        origin(screenContext, levelRenderer);
        return;
    }
    float const portal = sample->present ? 0.0f : advancePortal(*sample);
    auto        client = playback::game::clientInstance();
    auto*       local  = client ? client->getLocalPlayer() : nullptr;
    if (!local) {
        origin(screenContext, levelRenderer);
        return;
    }
    ScopedObserverOverlay overlay(*local, portal);
    ScopedOverlaySample   sampleScope(local);
    origin(screenContext, levelRenderer);
}

} // namespace

bool isReplayFirstPersonHandPass() { return gPassDepth > 0; }

bool isReplayFirstPersonHandsInstalled() noexcept { return gHandsInstalled.load(std::memory_order_acquire); }

bool isReplayNauseaDistortionActive() {
    return isReplayFirstPersonHandsInstalled() && gNauseaDistorting.load(std::memory_order_acquire);
}

namespace {

game::HookGroup& handHooks() {
    static game::HookGroup hooks = [] {
        std::vector<game::HookSlot> slots{
            game::makeHookSlot<HandGameTypeHook>("gameType"),
            game::makeHookSlot<HandItemInHandHook>("itemInHand"),
        };
        if constexpr (kHasModernRenderFirstPerson<ItemInHandRenderer>) {
            slots.push_back(game::makeHookSlot<HandRenderFirstPersonModernHook<>>("renderFirstPerson"));
            if constexpr (kHasRenderOffhandItem<ItemInHandRenderer>) {
                slots.push_back(game::makeHookSlot<HandOffhandItemModernHook<>>("offhandItem"));
            }
        } else {
            slots.push_back(game::makeHookSlot<HandShowHook<>>("showHand"));
            slots.push_back(game::makeHookSlot<HandRenderFirstPersonLegacyHook<>>("renderFirstPerson"));
            slots.push_back(game::makeHookSlot<HandHandsHook<>>("hands"));
            slots.push_back(game::makeHookSlot<HandMainHandHook<>>("mainHand"));
            slots.push_back(game::makeHookSlot<HandOffhandHook<>>("offhand"));
            slots.push_back(game::makeHookSlot<HandShouldRenderOffhandHook<>>("shouldRenderOffhand"));
            slots.push_back(game::makeHookSlot<HandMainhandItemHook<>>("mainhandItem"));
            slots.push_back(game::makeHookSlot<HandOffhandItemLegacyHook<>>("offhandItem"));
        }
        slots.push_back(game::makeHookSlot<HandMiniMapHook>("miniMap"));
        slots.push_back(game::makeHookSlot<OverlayRenderLevelPrepHook>("overlayRenderLevelPrep"));
        slots.push_back(game::makeHookSlot<OverlayShouldRenderFirstPersonObjectsHook>("overlayShouldRenderFpObjects"));
        slots.push_back(game::makeHookSlot<CameraTargetHook>("cameraTarget"));
        slots.push_back(game::makeHookSlot<BobViewHook>("bobView"));
        slots.push_back(game::makeHookSlot<PortalDataHook>("portalData"));
        slots.push_back(game::makeHookSlot<TransparentOverlayHook>("transparentOverlay"));
        slots.push_back(game::makeHookSlot<OverlayOnFireHook>("onFire"));
        slots.push_back(game::makeHookSlot<PlayerIsScopingHook>("isScoping"));
        slots.push_back(game::makeHookSlot<SleepVignetteHook>("sleepVignette"));
        slots.push_back(game::makeHookSlot<TogglePerspectiveHook>("togglePerspective"));
        if (profiles::activeTargetProfile().quirks.inBlockOverlayInlined) {
            slots.push_back(game::makeHookSlot<OverlayEyeSampleHook>("eyeSample"));
        }
        return game::HookGroup{std::move(slots)};
    }();
    return hooks;
}

bool updateReplayFirstPersonHands(bool enable, uint8_t ownerMask) {
    static std::mutex mutex;
    static uint8_t    owners = 0;
    auto&             hooks  = handHooks();

    std::lock_guard lock(mutex);
    if (!enable) {
        owners &= static_cast<uint8_t>(~ownerMask);
        if (owners != 0) return true;
        gHandsInstalled.store(false, std::memory_order_release);
        if (!hooks.uninstall()) return false;
        resetWarp();
        gHeights.reset();
        return true;
    }

    if (!isReplayFirstPersonHandsInstalled()) {
        // Finish any failed rollback before attempting a fresh installation.
        if (!hooks.uninstall()) return false;
        resetWarp();
        gHeights.reset();
        auto const begin    = std::chrono::steady_clock::now();
        bool const complete = hooks.install("Replay first-person hand hooks");
        log::debug(
            game::activeContext(),
            "Replay first-person hand hook installation took {} ms",
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin).count()
        );
        if (!complete) return false;
        if (!hooks.allInstalled()) {
            log::error(game::activeContext(), "Replay first-person hand hooks incomplete; rollback={}", hooks.uninstall());
            return false;
        }
    }
    owners |= ownerMask;
    gHandsInstalled.store(true, std::memory_order_release);
    return true;
}

} // namespace

bool hookReplayFirstPersonHands(bool enable, SubjectHideReason owner) {
    return updateReplayFirstPersonHands(enable, static_cast<uint8_t>(owner));
}

} // namespace playback::visuals

namespace playback::platform::windows {

bool tryUnhookReplayFirstPersonHands() { return playback::visuals::updateReplayFirstPersonHands(false, UINT8_MAX); }

} // namespace playback::platform::windows
