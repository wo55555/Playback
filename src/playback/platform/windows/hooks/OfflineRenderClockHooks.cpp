#include "playback/exporting/OfflineRenderClockHooks.h"

#include "playback/core/replay/CameraSubjectPolicy.h"
#include "playback/editor/graphics/CameraRenderHooks.h"
#include "playback/exporting/ExportActivity.h"
#include "playback/exporting/OfflineRenderClockState.h"
#include "playback/exporting/OfflineRenderTimeHooks.h"
#include "playback/platform/windows/game/HookGroup.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/platform/windows/game/AdaptiveHook.h"
#include "playback/platform/windows/mc/Context.h"
#include "playback/platform/windows/runtime/ClientTickHooks.h"
#include "playback/platform/windows/visuals/ReplayAttachableHooks.h"
#include "playback/platform/windows/visuals/ReplayFirstPersonHandHooks.h"
#include "playback/platform/windows/visuals/ReplaySubjectHideHooks.h"
#include "playback/utils/Log.h"
#include "playback/visuals/ReplayWorldEnvState.h"
#include "playback/profiles/ActiveProfile.h"
#include "playback/platform/windows/visuals/ReplayEntityInterpolator.h"

#include "ll/api/memory/Hook.h"

#include "mc/client/game/IClientInstance.h"
#include "mc/client/game/MinecraftGame.h"
#include "mc/client/renderer/game/GameRenderer.h"
#if __has_include("mc/platform/threading/Mutex.h")
#include "mc/platform/threading/Mutex.h"
#endif
#include "mc/util/Timer.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>

namespace playback::platform::windows::mc {
std::unique_ptr<visuals::ScopedReplayEntityPose> renderEntityPoses(core::replay::ReplaySampleTime const&);
}

namespace playback::exporting {

namespace {

game::HookGroup& clockHooks();

struct ActiveRenderSample {
    OfflineRenderClockToken token;
    uint64_t                renderSerial{};
    uint32_t                gameRenderCalls{};
};

enum class ClockHookStatus { Idle, Incomplete, Installed };
std::atomic<ClockHookStatus>                   gHookStatus{ClockHookStatus::Idle};
std::atomic_bool                               gOfflineFlagMismatchLogged{false};
std::atomic_bool                               gInitialCameraSampleLogged{false};
std::atomic_bool                               gMissingCameraSampleLogged{false};
OfflineRenderClockState                        gClockState;
thread_local std::optional<ActiveRenderSample> gRenderSample;

// The timer handed to updateGraphics is the one whose ticks the client loop runs on 26.10..26.50.
std::atomic<Timer const*> gSimTimer{nullptr};
// On 26.60+ the client advances its own simulation timer inside ClientInstance::$update, so the grant lands in
// Timer::advanceTime instead.
thread_local bool tTickGrantPending{false};

void reportSceneRetries() {
    auto const summary = gClockState.takeRetrySummaryAndReset();
    if (summary.framesRetried == 0) return;
    playback::log::debug(
        game::activeContext(),
        "Offline scene retries: frames={}, early={}, lost={}, worstFrame(frame={}, retries={}, ms={})",
        summary.framesRetried,
        summary.earlyRetries,
        summary.lostRetries,
        summary.maxFrameRetriesFrame,
        summary.maxFrameRetries,
        std::chrono::duration_cast<std::chrono::milliseconds>(summary.maxFrameRetrying).count()
    );
}

class ScopedRenderSample {
public:
    explicit ScopedRenderSample(OfflineRenderClockToken token = {}, uint64_t renderSerial = 0)
    : mPrevious(gRenderSample) {
        gRenderSample = ActiveRenderSample{token, renderSerial};
    }

    ~ScopedRenderSample() { gRenderSample = mPrevious; }

    ScopedRenderSample(ScopedRenderSample const&)            = delete;
    ScopedRenderSample& operator=(ScopedRenderSample const&) = delete;

private:
    std::optional<ActiveRenderSample> mPrevious;
};

class ScopedTimerOverride {
public:
    ScopedTimerOverride(Timer const& timer, OfflineRenderClockSample const& sample)
    : mTimer(const_cast<Timer&>(timer)),
      mTicksPerSecond(mTimer.mTicksPerSecond),
      mTicks(mTimer.mTicks),
      mAlpha(mTimer.mAlpha),
      mTimeScale(mTimer.mTimeScale),
      mPassedTime(mTimer.mPassedTime),
      mFrameStepAlignmentRemainder(mTimer.mFrameStepAlignmentRemainder),
      mLastTimestep(mTimer.mLastTimestep),
      mOverflowTime(mTimer.mOverflowTime),
      mLastMs(mTimer.mLastMs),
      mLastMsSysTime(mTimer.mLastMsSysTime),
      mAdjustTime(mTimer.mAdjustTime),
      mSteppingTick(mTimer.mSteppingTick) {
        constexpr float ticksPerSecond = 20.0f;
        auto const      absoluteTick   = sample.clientTime.value();
        auto const      partialTick    = sample.clientTime.partialTick();
        auto const      absoluteMilliseconds =
            static_cast<int64>(std::llround(absoluteTick * 1000.0L / static_cast<long double>(ticksPerSecond)));

        auto saveAndApplyLastTime = [&](auto& timer) {
            if constexpr (requires { timer.mLastTimeMs; }) {
                mLastTimeMs       = timer.mLastTimeMs;
                timer.mLastTimeMs = absoluteMilliseconds;
            } else {
                mLastTimeSeconds       = timer.mLastTimeSeconds;
                timer.mLastTimeSeconds = static_cast<float>(absoluteTick / ticksPerSecond);
            }
        };
        saveAndApplyLastTime(mTimer);

        mTimer.mTicksPerSecond              = ticksPerSecond;
        mTimer.mTicks                       = sample.wholeTicks;
        mTimer.mAlpha                       = partialTick;
        mTimer.mTimeScale                   = 1.0f;
        mTimer.mPassedTime                  = sample.deltaTicks;
        mTimer.mFrameStepAlignmentRemainder = 0.0f;
        mTimer.mLastTimestep                = sample.deltaTicks / ticksPerSecond;
        mTimer.mOverflowTime                = 0.0f;
        mTimer.mLastMs                      = absoluteMilliseconds;
        mTimer.mLastMsSysTime               = absoluteMilliseconds;
        mTimer.mAdjustTime                  = 0.0f;
        mTimer.mSteppingTick                = partialTick;
    }

    ~ScopedTimerOverride() {
        mTimer.mTicksPerSecond              = mTicksPerSecond;
        mTimer.mTicks                       = mTicks;
        mTimer.mAlpha                       = mAlpha;
        mTimer.mTimeScale                   = mTimeScale;
        mTimer.mPassedTime                  = mPassedTime;
        mTimer.mFrameStepAlignmentRemainder = mFrameStepAlignmentRemainder;
        auto restoreLastTime                = [&](auto& timer) {
            if constexpr (requires { timer.mLastTimeMs; }) {
                timer.mLastTimeMs = mLastTimeMs;
            } else {
                timer.mLastTimeSeconds = mLastTimeSeconds;
            }
        };
        restoreLastTime(mTimer);
        mTimer.mLastTimestep  = mLastTimestep;
        mTimer.mOverflowTime  = mOverflowTime;
        mTimer.mLastMs        = mLastMs;
        mTimer.mLastMsSysTime = mLastMsSysTime;
        mTimer.mAdjustTime    = mAdjustTime;
        mTimer.mSteppingTick  = mSteppingTick;
    }

    ScopedTimerOverride(ScopedTimerOverride const&)            = delete;
    ScopedTimerOverride& operator=(ScopedTimerOverride const&) = delete;

private:
    Timer& mTimer;
    float  mTicksPerSecond;
    int    mTicks;
    float  mAlpha;
    float  mTimeScale;
    float  mPassedTime;
    float  mFrameStepAlignmentRemainder;
    float  mLastTimeSeconds{};
    int64  mLastTimeMs{};
    float  mLastTimestep;
    float  mOverflowTime;
    int64  mLastMs;
    int64  mLastMsSysTime;
    float  mAdjustTime;
    float  mSteppingTick;
};

std::optional<AcquiredClockSample> acquireClockSampleForRender() { return gClockState.acquireForRender(); }

std::optional<AcquiredClockSample> acquireRedrawOfLastRender() { return gClockState.acquireRedrawOfLastRender(); }

void forgetLastRender() { gClockState.forgetLastRender(); }

void completeClockSample(OfflineRenderClockToken token, uint64_t renderSerial, bool entityApplied) {
    if (auto const captureGeneration =
            gClockState.completeRender(token, renderSerial, entityApplied, std::chrono::steady_clock::now())) {
        (void)permitOfflineRenderSceneSample(*captureGeneration);
    }
}

void markClockSampleRenderReady(OfflineRenderClockToken token, uint64_t renderSerial, bool ready) {
    (void)gClockState.markRenderReady(token, renderSerial, ready);
}

void recordGameRenderStart(OfflineRenderClockToken token, uint64_t renderSerial, uint32_t ordinal) {
    (void)gClockState.recordGameRenderStart(token, renderSerial, ordinal);
}

LL_TYPE_INSTANCE_HOOK(
    OfflineRenderClockUpdateGraphicsHook,
    ll::memory::HookPriority::Lowest,
    MinecraftGame,
    &MinecraftGame::updateGraphics,
    void,
    Bedrock::NotNullNonOwnerPtr<IClientInstance> const& client,
    Timer const&                                        timer
) {
    auto lease = clockHooks().tryEnter();
    if (!lease || !isOfflineRenderClockInstalled()) return origin(client, timer);
    gSimTimer.store(&timer, std::memory_order_release);

    auto sample = acquireClockSampleForRender();
    // The game sends the renderer a frame on every pass of its loop, drawn or not. Ray tracing updates on each of them
    // and finds no scene in one that was not drawn, which upsets what it accumulates across frames. So a pass with no
    // step to render draws the last one again, as the game itself draws every frame while it is played.
    if (!sample && isOfflineRenderActivityActive() && isExportActivityActive()) sample = acquireRedrawOfLastRender();
    if (sample) {
        bool poseApplied = false;
        {
            ScopedTimerOverride                         timerOverride(timer, sample->sample);
            ScopedRenderSample                          renderSample(sample->token, sample->renderSerial);
            keyframe::ScopedCameraTimelineRenderContext cameraContext(sample->cameraContext);
            // A first-person keyframe renders from inside the subject, so its model hides for exactly these frames.
            // A third-person keyframe keeps the model, like vanilla F5.
            auto const mode   = sample->cameraContext && sample->cameraContext->sample
                                  ? sample->cameraContext->sample->mode
                                  : state::editing::model::CameraKeyframeMode::Interpolated;
            auto const policy = core::replay::evaluateCameraModeSubjectPolicy(mode);
            visuals::setReplaySubjectHidden(
                visuals::SubjectHideReason::Export,
                policy.hideSubject && isOfflineRenderClockInstalled()
            );
            auto const view = game::activeContext().presentation.load();
            visuals::setReplaySubjectThirdPerson(policy.thirdPerson || (view && view->camera.thirdPerson));
            // The hand and sleep-vignette hooks read the view weight sampled for the frame being drawn.
            if (visuals::isReplaySubjectHiddenFor(visuals::SubjectHideReason::Export)) {
                (void)visuals::sampleReplaySubjectViewWeight(sample->sample.clientTime);
            }
            auto pose   = platform::windows::mc::renderEntityPoses(sample->sample.clientTime);
            poseApplied = pose != nullptr;

            // The renderers' clock moves by the same step the timer override just applied.
            advanceOfflineRenderTime(sample->sample.kind, sample->sample.deltaTicks, sample->firstRender);
            markClockSampleRenderReady(sample->token, sample->renderSerial, true);
            origin(client, timer);
            finishOfflineRenderTime();
        }
        completeClockSample(sample->token, sample->renderSerial, poseApplied);
        if (sample->renderSerial != 0 && sample->sample.kind != OfflineRenderClockKind::Capture) {
            game::native::sceneComplete(game::activeContext(), true);
        }
        return;
    }

    if (isOfflineRenderActivityActive()) {
        // Nothing has been rendered yet that could be drawn again.
        if (isExportActivityActive()) return;
        setOfflineRenderActivityActive(false);
        if (!gOfflineFlagMismatchLogged.exchange(true, std::memory_order_acq_rel)) {
            playback::log::warn(
                game::activeContext(),
                "Offline render flag was active without an export; cleared stale state and resumed native graphics"
            );
        }
    }

    // The game draws for itself here, as it does through a dimension change; the last render is no longer its scene.
    forgetLastRender();
    advanceOfflineRenderTimeForNativeFrame();
    origin(client, timer);
}

[[maybe_unused]] void onTimerAfterAdvanceTime(Timer& timer) {
    if (!std::exchange(tTickGrantPending, false) || !isOfflineRenderClockInstalled()) return;
    if (timer.mTicks < 1) timer.mTicks = 1;
}

template <typename T>
concept Has2ArgTimerAdvanceTime = requires(T& timer, float preferredFrameStep, bool forceOnlySingleTick) {
    timer.advanceTime(preferredFrameStep, forceOnlySingleTick);
};

template <typename T = ::Timer>
struct OfflineReplayTickGrantHook
: game::MemberHookBase<OfflineReplayTickGrantHook<T>, T, ll::memory::HookPriority::Normal, void(float, bool)> {
    using Base =
        game::MemberHookBase<OfflineReplayTickGrantHook<T>, T, ll::memory::HookPriority::Normal, void(float, bool)>;

    static constexpr typename Base::OriginFn identifier() noexcept { return &T::advanceTime; }

    void detour(float preferredFrameStep, bool forceOnlySingleTick) {
        auto lease = clockHooks().tryEnter();
        this->origin(preferredFrameStep, forceOnlySingleTick);
        if (lease) onTimerAfterAdvanceTime(*this);
    }
};

template <typename T>
constexpr bool kUsesTickGrantHook =
    profiles::kActiveProfile.quirks.useRenderClockAdvanceTimeHook && Has2ArgTimerAdvanceTime<T>;

template <typename T = ::Timer>
bool canResolveTimerAdvanceTime() {
    if constexpr (kUsesTickGrantHook<T>) {
        return ll::memory::resolveIdentifier(OfflineReplayTickGrantHook<T>::identifier()) != nullptr;
    }
    return !profiles::kActiveProfile.quirks.useRenderClockAdvanceTimeHook;
}

template <typename T = ::Timer>
void addTimerAdvanceTimeHook(game::HookGroup& hooks) {
    if constexpr (kUsesTickGrantHook<T>) {
        hooks.add<OfflineReplayTickGrantHook<T>>("Timer::advanceTime");
    }
}

LL_TYPE_INSTANCE_HOOK(
    OfflineRenderGameFrameHook,
    ll::memory::HookPriority::Highest,
    GameRenderer,
    &GameRenderer::renderCurrentFrame,
    void,
    float partialTick
) {
    auto lease = clockHooks().tryEnter();
    if (!lease) return origin(partialTick);
    auto* const sample = gRenderSample ? &*gRenderSample : nullptr;
    if (!sample || !sample->token || !isOfflineRenderClockInstalled()) {
        origin(partialTick);
        return;
    }
    ++sample->gameRenderCalls;
    recordGameRenderStart(sample->token, sample->renderSerial, sample->gameRenderCalls);
    if (auto view = game::activeContext().presentation.load(); view && view->environment.timeOfDay) {
        auto const& env = view->environment;
        visuals::setReplayWorldTimeState(*env.timeOfDay, !env.stopDaylightCycle, env.partialTickOverride.value_or(partialTick));
    }
    origin(partialTick);
}

game::HookGroup& clockHooks() {
    static game::HookGroup hooks = [] {
        game::HookGroup group;
        group.add<OfflineRenderClockUpdateGraphicsHook>("MinecraftGame::updateGraphics");
        group.add<OfflineRenderGameFrameHook>("GameRenderer::renderCurrentFrame");
        addTimerAdvanceTimeHook(group);
        return group;
    }();
    return hooks;
}

} // namespace

bool hookOfflineRenderClock(bool enable) {
    static std::mutex mutex;
    auto& hooks = clockHooks();
    std::lock_guard lock(mutex);

    auto removeAll = [&] {
        gHookStatus.store(ClockHookStatus::Incomplete, std::memory_order_release);
        visuals::setReplaySubjectHidden(visuals::SubjectHideReason::Export, false);
        endOfflineRenderTime();
        visuals::hookReplayAttachables(false, visuals::SubjectHideReason::Export);
        bool const handsRemoved   = visuals::hookReplayFirstPersonHands(false, visuals::SubjectHideReason::Export);
        bool const subjectRemoved = visuals::hookReplaySubjectHide(false, visuals::SubjectHideReason::Export);
        resetOfflineRenderClock();
        reportSceneRetries();
        bool const clockRemoved = hooks.uninstall();
        gSimTimer.store(nullptr, std::memory_order_release);
        if (!clockRemoved || !handsRemoved || !subjectRemoved) return false;
        gHookStatus.store(ClockHookStatus::Idle, std::memory_order_release);
        return true;
    };

    if (!enable) return removeAll();
    if (isOfflineRenderClockInstalled()) return true;
    if (gHookStatus.load(std::memory_order_acquire) != ClockHookStatus::Idle && !removeAll()) return false;
    if constexpr (profiles::kActiveProfile.quirks.useRenderClockAdvanceTimeHook && !kUsesTickGrantHook<::Timer>) {
        playback::log::error(game::activeContext(), "Offline render clock requires an unavailable Timer::advanceTime overload");
        return false;
    }

    gHookStatus.store(ClockHookStatus::Incomplete, std::memory_order_release);
    if (!hooks.install("Offline render clock")) {
        // HookGroup has already rolled back in reverse order and logged any retained slots.
        if (!hooks.anyInstalled()) gHookStatus.store(ClockHookStatus::Idle, std::memory_order_release);
        return false;
    }
    bool const clockReady   = hooks.allInstalled();
    bool const subjectReady = clockReady && visuals::hookReplaySubjectHide(true, visuals::SubjectHideReason::Export)
                           && visuals::isSubjectHideHooksInstalled();
    bool const handsReady = subjectReady
                         && visuals::hookReplayFirstPersonHands(true, visuals::SubjectHideReason::Export)
                         && visuals::isReplayFirstPersonHandsInstalled();
    if (!handsReady) {
        auto const* failed     = !clockReady ? "clock" : !subjectReady ? "subject hide" : "first-person hands";
        bool const  rolledBack = removeAll();
        playback::log::error(game::activeContext(), "Unable to install export-scoped {} hooks; rollback={}", failed, rolledBack);
        return false;
    }

    visuals::hookReplayAttachables(true, visuals::SubjectHideReason::Export);
    gInitialCameraSampleLogged.store(false, std::memory_order_release);
    gMissingCameraSampleLogged.store(false, std::memory_order_release);
    gHookStatus.store(ClockHookStatus::Installed, std::memory_order_release);
    return true;
}

bool isOfflineRenderClockInstalled() {
    return gHookStatus.load(std::memory_order_acquire) == ClockHookStatus::Installed
        && visuals::isSubjectHideHooksInstalled() && visuals::isReplayFirstPersonHandsInstalled();
}

bool isOfflineRenderClockAvailable() {
    // Export preflights before acquiring its lease. Only a fully idle clock can use symbol resolution.
    if (gHookStatus.load(std::memory_order_acquire) != ClockHookStatus::Idle) return isOfflineRenderClockInstalled();
    return ll::memory::resolveIdentifier(&MinecraftGame::updateGraphics)
        && ll::memory::resolveIdentifier(&GameRenderer::renderCurrentFrame) && canResolveTimerAdvanceTime()
        && visuals::canHookReplaySubjectHide() && visuals::canHookReplayFirstPersonHands();
}

void grantPendingOfflineReplayTick() {
    if constexpr (profiles::kActiveProfile.quirks.useRenderClockAdvanceTimeHook) {
        tTickGrantPending = isOfflineRenderClockInstalled() && runtime::hasPendingOfflineReplayTick();
        return;
    } else {
        auto* const timer = const_cast<Timer*>(gSimTimer.load(std::memory_order_acquire));
        if (!timer || !runtime::hasPendingOfflineReplayTick()) return;
        // The level tick hook swallows every tick except the requested one, so one is all the gate needs.
        if (timer->mTicks < 1) timer->mTicks = 1;
    }
}

void endOfflineReplayTickGrant() { tTickGrantPending = false; }

OfflineRenderClockPublishResult
publishOfflineRenderClockSample(OfflineRenderClockSample sample, OfflineRenderClockToken& token) {
    token                    = {};
    bool const captureSample = sample.kind == OfflineRenderClockKind::Capture;
    if (!sample.replayTime.isValid() || !sample.clientTime.isValid() || !std::isfinite(sample.deltaTicks)
        || sample.deltaTicks < 0.0f || sample.wholeTicks < 0) {
        return OfflineRenderClockPublishResult::InvalidSample;
    }
    if (!isOfflineRenderClockInstalled()) return OfflineRenderClockPublishResult::Unavailable;

    auto  cameraSample = keyframe::sampleCameraTimeline(keyframe::CameraTimelineSource::Export, sample.replayTime);
    if (!cameraSample) {
        if (auto view = game::activeContext().presentation.load(); view && view->camera.pose) {
            auto const& viewpoint = *view->camera.pose;
            cameraSample = keyframe::CameraTimelineSample{
                keyframe::CameraRenderState{
                    viewpoint.position.x, viewpoint.position.y, viewpoint.position.z,
                    viewpoint.yaw, viewpoint.pitch, viewpoint.roll, viewpoint.fov,
                },
                "__playback_export_observer__",
            };
        }
    }
    if (cameraSample && !editor::graphics::isCameraRenderInstalled())
        return OfflineRenderClockPublishResult::Unavailable;
    auto const cameraAppliedFlag =
        cameraSample ? std::make_shared<std::atomic_bool>(false) : keyframe::CameraTimelineAppliedFlag{};
    auto const publishResult = gClockState.publishWithSetup(
        sample,
        cameraSample.has_value(),
        std::chrono::steady_clock::now(),
        token,
        [] { return isOfflineRenderClockInstalled(); },
        [&](OfflineRenderClockToken allocatedToken) {
            auto const cameraContext = keyframe::publishCameraTimelineRenderContext(
                keyframe::CameraTimelineRenderContext{
                    sample.replayTime,
                    keyframe::CameraTimelineSource::Export,
                    allocatedToken.id,
                    cameraSample,
                    cameraAppliedFlag,
                    sample.frameIndex,
                }
            );
            return OfflineRenderClockPublishSetup{
                .cameraContext     = cameraContext,
                .captureGeneration = captureSample ? beginOfflineRenderSceneSample() : 0,
            };
        }
    );
    if (publishResult != OfflineRenderClockPublishResult::Published) return publishResult;
    bool const logSample  = cameraSample && !gInitialCameraSampleLogged.exchange(true, std::memory_order_acq_rel);
    bool const logMissing = !cameraSample && !gMissingCameraSampleLogged.exchange(true, std::memory_order_acq_rel);
    if (logSample || logMissing) {
        if (cameraSample) {
            auto const& state = cameraSample->state;
            playback::log::debug(
                game::activeContext(),
                "Initial export camera sample (frame={}, token={}, tick={}/{}, cameraId={}, position=({}, {}, {}), "
                "yaw={}, pitch={}, roll={}, fov={})",
                sample.frameIndex,
                token.id,
                sample.replayTime.numerator,
                sample.replayTime.denominator,
                cameraSample->cameraId,
                state.x,
                state.y,
                state.z,
                state.yaw,
                state.pitch,
                state.roll,
                state.fov
            );
        } else {
            playback::log::warn(
                game::activeContext(),
                "Export camera sample missing (frame={}, token={}, tick={}/{})",
                sample.frameIndex,
                token.id,
                sample.replayTime.numerator,
                sample.replayTime.denominator
            );
        }
    }
    return OfflineRenderClockPublishResult::Published;
}

void markOfflineRenderClockCaptureArmed(OfflineRenderClockToken token) { (void)gClockState.markCaptureArmed(token); }

bool retryMissedOfflineRenderScene(OfflineRenderClockToken token) {
    if (!token) return false;
    auto const result = gClockState.evaluateAndBeginRetryWithProbe(
        token,
        std::chrono::steady_clock::now(),
        [](uint64_t captureGeneration) {
            return OfflineRenderSceneRetryProbe{
                .pending             = isOfflineRenderScenePending(captureGeneration),
                .early               = wasOfflineRenderSceneMissed(captureGeneration),
                .overlaysAfterPermit = offlineRenderOverlaySubmitsAfterPermit(captureGeneration),
            };
        },
        [] { return beginOfflineRenderSceneSample(); }
    );
    if (!result.retry.shouldRetry) return false;
    // Fast retries can run hundreds of times during a long stall.
    if (result.retry.attempt <= 3 || result.retry.attempt % 100 == 0) {
        playback::log::debug(
            game::activeContext(),
            "Offline scene sample missed; re-rendering (frame={}, attempt={}, reason={}, waitedMs={}, overlays={}, "
            "retryingMs={})",
            result.frameIndex,
            result.retry.attempt,
            result.retry.early ? "early-submit" : "no-scene-after-render",
            result.retry.waitedMs,
            result.overlaysAfterPermit,
            result.retry.retryingMs
        );
    }
    return true;
}

bool wasOfflineRenderClockSampleApplied(OfflineRenderClockToken token) {
    bool       shouldLogCameraFailure{false};
    uint64_t   frameIndex{};
    bool const applied = gClockState.checkApplied(token, shouldLogCameraFailure, frameIndex);
    if (shouldLogCameraFailure) {
        playback::log::error(game::activeContext(), "Export camera sample missed the final ViewRenderObject boundary (frame={})", frameIndex);
    }
    return applied;
}

void clearOfflineRenderClockSample(OfflineRenderClockToken token) {
    if (!token) return;
    auto const cleared =
        gClockState.clearWithAcceptedAt(token, std::chrono::steady_clock::now(), [](uint64_t captureGeneration) {
            return offlineRenderSceneAcceptedAt(captureGeneration);
        });
    if (!cleared.existed) return;
    if (cleared.captureGeneration != 0) {
        (void)invalidateOfflineRenderSceneSampleIfCurrent(cleared.captureGeneration);
    }
    keyframe::clearCameraTimelineRenderContext(keyframe::CameraTimelineSource::Export, cleared.cameraContext);
}

void resetOfflineRenderClock() {
    visuals::setReplaySubjectHidden(visuals::SubjectHideReason::Export, false);
    auto const view = game::activeContext().presentation.load();
    visuals::setReplaySubjectThirdPerson(view && view->camera.thirdPerson);
    auto const cleared = gClockState.reset();
    if (cleared.captureGeneration != 0) {
        (void)invalidateOfflineRenderSceneSampleIfCurrent(cleared.captureGeneration);
    }
    keyframe::clearCameraTimelineRenderContext(keyframe::CameraTimelineSource::Export, cleared.cameraContext);
    gRenderSample.reset();
}

} // namespace playback::exporting
