#include "OfflineRenderClockHooks.h"

#include "ExportActivity.h"
#include "OfflineRenderTimeHooks.h"
#include "playback/editor/ReplayUI.h"
#include "playback/editor/graphics/CameraRenderHooks.h"
#include "playback/game/AdaptiveHook.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/ports/PlatformHost.h"
#include "playback/profiles/ActiveProfile.h"
#include "playback/replay/ReplaySession.h"
#include "playback/runtime/ClientTickHooks.h"
#include "playback/visuals/ReplayAttachableHooks.h"
#include "playback/visuals/ReplayEntityInterpolator.h"
#include "playback/visuals/ReplayFirstPersonHandHooks.h"
#include "playback/visuals/ReplaySubjectHideHooks.h"

#include "ll/api/memory/Hook.h"

#include "mc/client/game/IClientInstance.h"
#include "mc/client/game/MinecraftGame.h"
#include "mc/client/renderer/game/GameRenderer.h"
#if __has_include("mc/platform/threading/Mutex.h")
#include "mc/platform/threading/Mutex.h"
#endif
#include "mc/util/Timer.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>

namespace playback::exporting {

namespace {

constexpr auto MissedSceneRetryDelay = std::chrono::milliseconds(250);
// A render can return without its scene ever reaching the submit hook; the wait scales with observed latency.
constexpr auto   MinLostSceneRetryDelay = std::chrono::milliseconds(250);
constexpr auto   MaxLostSceneRetryDelay = std::chrono::milliseconds(2000);
constexpr size_t SceneLatencyWindow     = 64;
constexpr size_t MinSceneLatencySamples = 8;
constexpr int    SceneLatencyMargin     = 3;
// Accepted scenes have always arrived before the first overlay submit that entered after the permit.
constexpr uint32_t LostSceneOverlaySubmits = 3;
// Overlay-driven retries are fast, so the bound is wall time rather than attempts.
constexpr auto     MaxSceneRetryDuration = std::chrono::seconds(120);
constexpr uint32_t MaxMissedSceneRetries = 100'000;

struct ActiveClockSample {
    OfflineRenderClockToken                     token;
    OfflineRenderClockSample                    sample;
    keyframe::CameraTimelineRenderContextHandle cameraContext;
    std::chrono::steady_clock::time_point       renderReturnedAt;
    std::chrono::steady_clock::time_point       sceneRetryStartedAt;
    uint64_t                                    captureGeneration{};
    uint64_t                                    renderSerial{};
    uint64_t                                    rendersStarted{};
    uint32_t                                    gameRenderOrdinal{};
    uint32_t                                    sceneRetries{};
    bool                                        captureArmed{};
    bool                                        claimed{};
    bool                                        renderReady{};
    bool                                        cameraRequired{};
    bool                                        entityApplied{};
    bool                                        renderReturned{};
    bool                                        cameraApplicationFailureLogged{};
};

struct AcquiredClockSample {
    OfflineRenderClockToken                     token;
    OfflineRenderClockSample                    sample;
    keyframe::CameraTimelineRenderContextHandle cameraContext;
    uint64_t                                    renderSerial{};
    bool                                        firstRender{};
};

struct ActiveRenderSample {
    OfflineRenderClockToken token;
    uint64_t                renderSerial{};
    uint32_t                gameRenderCalls{};
};

std::atomic_bool                               gHookInstalled{false};
std::atomic_bool                               gOfflineFlagMismatchLogged{false};
std::atomic_bool                               gInitialCameraSampleLogged{false};
std::atomic_bool                               gMissingCameraSampleLogged{false};
std::mutex                                     gClockMutex;
std::optional<ActiveClockSample>               gActiveSample;
// Guarded by gClockMutex: what the last render drew, for the frames that have no step of their own.
std::optional<AcquiredClockSample>             gLastRenderedSample;
uint64_t                                       gNextTokenId{1};
uint64_t                                       gNextRenderSerial{1};
thread_local std::optional<ActiveRenderSample> gRenderSample;

// The timer handed to updateGraphics is the one whose ticks the client loop runs on 26.10..26.50.
std::atomic<Timer const*> gSimTimer{nullptr};
// On 26.60+ the client advances its own simulation timer inside ClientInstance::$update, so the grant lands in
// Timer::advanceTime instead.
thread_local bool tTickGrantPending{false};

// Guarded by gClockMutex; reset per export.
struct SceneLatencyStats {
    std::array<std::chrono::steady_clock::duration, SceneLatencyWindow> recent{};
    size_t                                                              recentCount{};
    size_t                                                              recentNext{};
    uint32_t                                                            earlyRetries{};
    uint32_t                                                            lostRetries{};
    uint32_t                                                            framesRetried{};
    uint32_t                                                            maxFrameRetries{};
    uint64_t                                                            maxFrameRetriesFrame{};
    std::chrono::steady_clock::duration                                 maxFrameRetrying{};
};
SceneLatencyStats gSceneLatency;

std::chrono::steady_clock::duration lostSceneRetryDelay() {
    if (gSceneLatency.recentCount < MinSceneLatencySamples) return MaxLostSceneRetryDelay;
    auto const worst = *std::max_element(
        gSceneLatency.recent.begin(),
        gSceneLatency.recent.begin() + static_cast<std::ptrdiff_t>(gSceneLatency.recentCount)
    );
    return std::clamp<std::chrono::steady_clock::duration>(
        worst * SceneLatencyMargin,
        MinLostSceneRetryDelay,
        MaxLostSceneRetryDelay
    );
}

void recordSceneLatency(ActiveClockSample const& active) {
    if (active.captureGeneration == 0 || !active.renderReturned) return;
    auto const acceptedAt = offlineRenderSceneAcceptedAt(active.captureGeneration);
    if (!acceptedAt) return;
    gSceneLatency.recent[gSceneLatency.recentNext] =
        std::max(*acceptedAt - active.renderReturnedAt, std::chrono::steady_clock::duration{});
    gSceneLatency.recentNext  = (gSceneLatency.recentNext + 1) % SceneLatencyWindow;
    gSceneLatency.recentCount = std::min(gSceneLatency.recentCount + 1, SceneLatencyWindow);
}

void reportSceneRetries() {
    SceneLatencyStats stats;
    {
        std::scoped_lock lock(gClockMutex);
        stats = std::exchange(gSceneLatency, SceneLatencyStats{});
    }
    if (stats.framesRetried == 0) return;
    ports::logDebug(
        "Offline scene retries: frames={}, early={}, lost={}, worstFrame(frame={}, retries={}, ms={})",
        stats.framesRetried,
        stats.earlyRetries,
        stats.lostRetries,
        stats.maxFrameRetriesFrame,
        stats.maxFrameRetries,
        std::chrono::duration_cast<std::chrono::milliseconds>(stats.maxFrameRetrying).count()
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

std::optional<AcquiredClockSample> acquireClockSampleForRender() {
    std::scoped_lock lock(gClockMutex);
    if (!gActiveSample) return std::nullopt;
    if (gActiveSample->captureGeneration != 0 && !gActiveSample->captureArmed) return std::nullopt;
    // A capture-carrying sample renders once because that render is captured; one without a capture repeats until
    // released.
    if (gActiveSample->captureGeneration != 0 && gActiveSample->claimed && gActiveSample->renderReturned)
        return std::nullopt;

    bool const firstRender                        = gActiveSample->rendersStarted++ == 0;
    gActiveSample->claimed                        = true;
    gActiveSample->renderSerial                   = gNextRenderSerial++;
    gActiveSample->gameRenderOrdinal              = 0;
    gActiveSample->renderReady                    = false;
    gActiveSample->entityApplied                  = false;
    gActiveSample->renderReturned                 = false;
    gActiveSample->cameraApplicationFailureLogged = false;
    if (gNextRenderSerial == 0) ++gNextRenderSerial;
    AcquiredClockSample acquired{
        gActiveSample->token,
        gActiveSample->sample,
        gActiveSample->cameraContext,
        gActiveSample->renderSerial,
        firstRender,
    };
    if (!firstRender) {
        acquired.sample.deltaTicks = 0.0f;
        acquired.sample.wholeTicks = 0;
    }
    gLastRenderedSample = acquired;
    return acquired;
}

// The last render again, at the same instant. It carries no serial, so nothing takes it for a render of the step that
// is published now.
std::optional<AcquiredClockSample> acquireRedrawOfLastRender() {
    std::scoped_lock lock(gClockMutex);
    if (!gLastRenderedSample) return std::nullopt;
    auto redraw              = *gLastRenderedSample;
    redraw.sample.kind       = OfflineRenderClockKind::KeepAlive;
    redraw.sample.deltaTicks = 0.0f;
    redraw.sample.wholeTicks = 0;
    redraw.renderSerial      = 0;
    redraw.firstRender       = false;
    return redraw;
}

void forgetLastRender() {
    std::scoped_lock lock(gClockMutex);
    gLastRenderedSample.reset();
}

void completeClockSample(OfflineRenderClockToken token, uint64_t renderSerial, bool entityApplied) {
    std::scoped_lock lock(gClockMutex);
    if (!gActiveSample || gActiveSample->token.id != token.id || gActiveSample->renderSerial != renderSerial) return;
    gActiveSample->entityApplied    = entityApplied;
    gActiveSample->renderReturned   = true;
    gActiveSample->renderReturnedAt = std::chrono::steady_clock::now();
    if (gActiveSample->captureGeneration != 0) {
        (void)permitOfflineRenderSceneSample(gActiveSample->captureGeneration);
    }
}

void markClockSampleRenderReady(OfflineRenderClockToken token, uint64_t renderSerial, bool ready) {
    std::scoped_lock lock(gClockMutex);
    if (!gActiveSample || gActiveSample->token.id != token.id || gActiveSample->renderSerial != renderSerial) return;
    gActiveSample->renderReady = ready;
}

void recordGameRenderStart(OfflineRenderClockToken token, uint64_t renderSerial, uint32_t ordinal) {
    std::scoped_lock lock(gClockMutex);
    if (!gActiveSample || gActiveSample->token.id != token.id || gActiveSample->renderSerial != renderSerial) {
        return;
    }
    gActiveSample->gameRenderOrdinal = ordinal;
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
    gSimTimer.store(&timer, std::memory_order_release);
    // Export steps resolve on this path, so advance before rendering instead of waiting for the 20Hz client tick.
    if (isOfflineRenderActivityActive()) editor::tickReplayExportDuringGraphics();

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
            auto const mode = sample->cameraContext && sample->cameraContext->sample
                                ? sample->cameraContext->sample->mode
                                : state::editing::model::CameraKeyframeMode::Interpolated;
            bool const firstPerson = mode == state::editing::model::CameraKeyframeMode::FirstPerson;
            visuals::setReplaySubjectHidden(visuals::SubjectHideReason::Export, firstPerson);
            visuals::setReplaySubjectThirdPerson(mode == state::editing::model::CameraKeyframeMode::ThirdPerson);
            auto& replay = replay::ReplaySession::getInstance();
            replay.syncFollowedPlayerHud();
            replay.publishCompatSnapshot();
            // The hand and sleep-vignette hooks read the view weight sampled for the frame being drawn.
            if (firstPerson) (void)visuals::sampleReplaySubjectViewWeight(sample->sample.clientTime);
            auto pose   = replay::ReplaySession::getInstance().createReplayEntityRenderScope(sample->sample.clientTime);
            poseApplied = pose != nullptr;

            // The renderers' clock moves by the same step the timer override just applied.
            advanceOfflineRenderTime(sample->sample.kind, sample->sample.deltaTicks, sample->firstRender);
            markClockSampleRenderReady(sample->token, sample->renderSerial, true);
            origin(client, timer);
            finishOfflineRenderTime();
        }
        replay::ReplaySession::getInstance().publishCompatSnapshot();
        completeClockSample(sample->token, sample->renderSerial, poseApplied);
        return;
    }

    if (isOfflineRenderActivityActive()) {
        // Nothing has been rendered yet that could be drawn again.
        if (isExportActivityActive()) return;
        setOfflineRenderActivityActive(false);
        if (!gOfflineFlagMismatchLogged.exchange(true, std::memory_order_acq_rel)) {
            ports::logWarn(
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
    if (!std::exchange(tTickGrantPending, false)) return;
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
        this->origin(preferredFrameStep, forceOnlySingleTick);
        onTimerAfterAdvanceTime(*this);
    }
};

template <typename T = ::Timer>
bool hookTimerAdvanceTime(bool enable) {
    if constexpr (profiles::kActiveProfile.quirks.useRenderClockAdvanceTimeHook && Has2ArgTimerAdvanceTime<T>) {
        return enable ? OfflineReplayTickGrantHook<T>::hook() == 0 : OfflineReplayTickGrantHook<T>::unhook();
    } else {
        (void)enable;
        return true;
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
    auto* const sample = gRenderSample ? &*gRenderSample : nullptr;
    if (!sample || !sample->token) {
        origin(partialTick);
        return;
    }
    ++sample->gameRenderCalls;
    recordGameRenderStart(sample->token, sample->renderSerial, sample->gameRenderCalls);
    replay::ReplaySession::getInstance().enforceReplayWorldTime(partialTick);
    origin(partialTick);
}

} // namespace

bool hookOfflineRenderClock(bool enable) {
    struct HookState {
        bool clock{};
        bool gameFrame{};
        bool tickGrant{};
    };
    static HookState state;

    constexpr bool kUsesTickGrantHook =
        profiles::kActiveProfile.quirks.useRenderClockAdvanceTimeHook && Has2ArgTimerAdvanceTime<::Timer>;

    auto removeAll = [&] {
        gHookInstalled.store(false, std::memory_order_release);
        endOfflineRenderTime();
        visuals::hookReplayFirstPersonHands(false, visuals::SubjectHideReason::Export);
        visuals::hookReplayAttachables(false, visuals::SubjectHideReason::Export);
        visuals::hookReplaySubjectHide(false, visuals::SubjectHideReason::Export);
        resetOfflineRenderClock();
        reportSceneRetries();
        if (state.gameFrame && OfflineRenderGameFrameHook::unhook()) state.gameFrame = false;
        if (state.tickGrant && hookTimerAdvanceTime(false)) state.tickGrant = false;
        if (state.clock && OfflineRenderClockUpdateGraphicsHook::unhook()) state.clock = false;
        gSimTimer.store(nullptr, std::memory_order_release);
        return !state.clock && !state.gameFrame && !state.tickGrant;
    };

    if (enable) {
        if (gHookInstalled.load(std::memory_order_acquire)) return true;
        if (!state.clock) state.clock = OfflineRenderClockUpdateGraphicsHook::hook() == 0;
        if (!state.gameFrame) state.gameFrame = OfflineRenderGameFrameHook::hook() == 0;
        if constexpr (kUsesTickGrantHook) {
            if (!state.tickGrant) state.tickGrant = hookTimerAdvanceTime(true);
        }
        bool const tickGrantReady = !kUsesTickGrantHook || state.tickGrant;
        bool const ready          = state.clock && state.gameFrame && tickGrantReady;
        gHookInstalled.store(ready, std::memory_order_release);
        if (ready) {
            visuals::hookReplaySubjectHide(true, visuals::SubjectHideReason::Export);
            visuals::hookReplayAttachables(true, visuals::SubjectHideReason::Export);
            visuals::hookReplayFirstPersonHands(true, visuals::SubjectHideReason::Export);
            gInitialCameraSampleLogged.store(false, std::memory_order_release);
            gMissingCameraSampleLogged.store(false, std::memory_order_release);
            beginOfflineRenderTime();
            return true;
        }

        bool const clockInstalled     = state.clock;
        bool const gameFrameInstalled = state.gameFrame;
        bool const tickGrantInstalled = state.tickGrant;
        bool const rolledBack         = removeAll();
        ports::logError(
            "Unable to install export-scoped render hooks (updateGraphics={}, gameFrame={}, advanceTime={}, "
            "rollback={})",
            clockInstalled,
            gameFrameInstalled,
            tickGrantInstalled,
            rolledBack
        );
        return false;
    }

    return removeAll();
}

bool isOfflineRenderClockInstalled() { return gHookInstalled.load(std::memory_order_acquire); }

void grantPendingOfflineReplayTick() {
    if constexpr (profiles::kActiveProfile.quirks.useRenderClockAdvanceTimeHook) {
        tTickGrantPending = gHookInstalled.load(std::memory_order_acquire) && runtime::hasPendingOfflineReplayTick();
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
    if (!gHookInstalled.load(std::memory_order_acquire)) return OfflineRenderClockPublishResult::Unavailable;

    auto cameraSample = keyframe::sampleCameraTimeline(keyframe::CameraTimelineSource::Export, sample.replayTime);
    if (!cameraSample) {
        if (auto const viewpoint = replay::ReplaySession::getInstance().exportCameraViewpoint()) {
            cameraSample = keyframe::CameraTimelineSample{
                keyframe::CameraRenderState{
                                            viewpoint->x,
                                            viewpoint->y,
                                            viewpoint->z,
                                            viewpoint->yaw,
                                            viewpoint->pitch,
                                            viewpoint->roll,
                                            viewpoint->fov,
                                            },
                "__playback_export_observer__",
            };
        }
    }
    if (cameraSample && !editor::graphics::isCameraRenderInstalled())
        return OfflineRenderClockPublishResult::Unavailable;
    if (cameraSample) {
        replay::ReplaySession::getInstance().setExportCompatCamera(cameraSample->mode, cameraSample->subject);
    } else {
        replay::ReplaySession::getInstance().setExportCompatCamera(
            state::editing::model::CameraKeyframeMode::Interpolated,
            std::nullopt
        );
    }
    auto const cameraAppliedFlag =
        cameraSample ? std::make_shared<std::atomic_bool>(false) : keyframe::CameraTimelineAppliedFlag{};
    {
        std::scoped_lock lock(gClockMutex);
        if (!gHookInstalled.load(std::memory_order_relaxed)) return OfflineRenderClockPublishResult::Unavailable;
        if (gActiveSample) return OfflineRenderClockPublishResult::Busy;

        token.id = gNextTokenId++;
        if (gNextTokenId == 0) ++gNextTokenId;

        auto const cameraContext = keyframe::publishCameraTimelineRenderContext(
            keyframe::CameraTimelineRenderContext{
                sample.replayTime,
                keyframe::CameraTimelineSource::Export,
                token.id,
                cameraSample,
                cameraAppliedFlag,
                sample.frameIndex,
            }
        );
        ActiveClockSample active{};
        active.token             = token;
        active.sample            = sample;
        active.cameraContext     = cameraContext;
        active.captureGeneration = captureSample ? beginOfflineRenderSceneSample() : 0;
        active.cameraRequired    = cameraSample.has_value();
        gActiveSample            = std::move(active);
    }
    bool const logSample  = cameraSample && !gInitialCameraSampleLogged.exchange(true, std::memory_order_acq_rel);
    bool const logMissing = !cameraSample && !gMissingCameraSampleLogged.exchange(true, std::memory_order_acq_rel);
    if (logSample || logMissing) {
        if (cameraSample) {
            auto const& state = cameraSample->state;
            ports::logDebug(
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
            ports::logWarn(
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

void markOfflineRenderClockCaptureArmed(OfflineRenderClockToken token) {
    std::scoped_lock lock(gClockMutex);
    if (gActiveSample && gActiveSample->token.id == token.id && gActiveSample->captureGeneration != 0) {
        gActiveSample->captureArmed = true;
    }
}

bool retryMissedOfflineRenderScene(OfflineRenderClockToken token) {
    if (!token) return false;
    uint64_t frameIndex{};
    uint32_t attempt{};
    uint32_t overlays{};
    int64_t  waitedMs{};
    int64_t  retryingMs{};
    bool     early{};
    {
        std::scoped_lock lock(gClockMutex);
        if (!gActiveSample || gActiveSample->token.id != token.id) return false;
        auto& active = *gActiveSample;
        if (active.captureGeneration == 0 || !active.captureArmed || !active.renderReturned
            || active.sceneRetries >= MaxMissedSceneRetries || !isOfflineRenderScenePending(active.captureGeneration)) {
            return false;
        }
        auto const now = std::chrono::steady_clock::now();
        if (active.sceneRetries != 0 && now - active.sceneRetryStartedAt >= MaxSceneRetryDuration) return false;
        auto const sinceReturn = now - active.renderReturnedAt;
        early                  = wasOfflineRenderSceneMissed(active.captureGeneration);
        overlays               = offlineRenderOverlaySubmitsAfterPermit(active.captureGeneration);
        bool const due         = overlays >= LostSceneOverlaySubmits
                      || sinceReturn >= (early ? MissedSceneRetryDelay : lostSceneRetryDelay());
        if (!due) return false;

        if (active.sceneRetries == 0) active.sceneRetryStartedAt = now;
        waitedMs   = std::chrono::duration_cast<std::chrono::milliseconds>(sinceReturn).count();
        retryingMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - active.sceneRetryStartedAt).count();
        ++(early ? gSceneLatency.earlyRetries : gSceneLatency.lostRetries);

        active.captureGeneration = beginOfflineRenderSceneSample();
        active.claimed           = false;
        active.renderReady       = false;
        active.entityApplied     = false;
        active.renderReturned    = false;
        if (active.cameraContext && active.cameraContext->appliedFlag) {
            active.cameraContext->appliedFlag->store(false, std::memory_order_release);
        }
        attempt    = ++active.sceneRetries;
        frameIndex = active.sample.frameIndex;
    }
    // Fast retries can run hundreds of times during a long stall.
    if (attempt <= 3 || attempt % 100 == 0) {
        ports::logDebug(
            "Offline scene sample missed; re-rendering (frame={}, attempt={}, reason={}, waitedMs={}, overlays={}, "
            "retryingMs={})",
            frameIndex,
            attempt,
            early ? "early-submit" : "no-scene-after-render",
            waitedMs,
            overlays,
            retryingMs
        );
    }
    return true;
}

bool wasOfflineRenderClockSampleApplied(OfflineRenderClockToken token) {
    if (!token) return false;
    std::scoped_lock lock(gClockMutex);
    if (!gActiveSample || gActiveSample->token.id != token.id || !gActiveSample->renderReady
        || !gActiveSample->renderReturned) {
        return false;
    }
    if (!gActiveSample->cameraRequired) return true;
    auto const& cameraContext = gActiveSample->cameraContext;
    bool const  applied =
        cameraContext && cameraContext->appliedFlag && cameraContext->appliedFlag->load(std::memory_order_acquire);
    if (!applied && !gActiveSample->cameraApplicationFailureLogged) {
        gActiveSample->cameraApplicationFailureLogged = true;
        ports::logError(
            "Export camera sample missed the final ViewRenderObject boundary (frame={})",
            gActiveSample->sample.frameIndex
        );
    }
    return applied;
}

void clearOfflineRenderClockSample(OfflineRenderClockToken token) {
    if (!token) return;
    keyframe::CameraTimelineRenderContextHandle cameraContext;
    {
        std::scoped_lock lock(gClockMutex);
        if (!gActiveSample || gActiveSample->token.id != token.id) return;
        recordSceneLatency(*gActiveSample);
        if (auto const retries = gActiveSample->sceneRetries; retries != 0) {
            ++gSceneLatency.framesRetried;
            if (retries > gSceneLatency.maxFrameRetries) {
                gSceneLatency.maxFrameRetries      = retries;
                gSceneLatency.maxFrameRetriesFrame = gActiveSample->sample.frameIndex;
                gSceneLatency.maxFrameRetrying = std::chrono::steady_clock::now() - gActiveSample->sceneRetryStartedAt;
            }
        }
        cameraContext = std::move(gActiveSample->cameraContext);
        if (gActiveSample->captureGeneration != 0) {
            (void)invalidateOfflineRenderSceneSampleIfCurrent(gActiveSample->captureGeneration);
        }
        gActiveSample.reset();
    }
    keyframe::clearCameraTimelineRenderContext(keyframe::CameraTimelineSource::Export, cameraContext);
}

void resetOfflineRenderClock() {
    keyframe::CameraTimelineRenderContextHandle cameraContext;
    {
        std::scoped_lock lock(gClockMutex);
        if (gActiveSample) {
            cameraContext = std::move(gActiveSample->cameraContext);
            if (gActiveSample->captureGeneration != 0) {
                (void)invalidateOfflineRenderSceneSampleIfCurrent(gActiveSample->captureGeneration);
            }
        }
        gActiveSample.reset();
        gLastRenderedSample.reset();
    }
    keyframe::clearCameraTimelineRenderContext(keyframe::CameraTimelineSource::Export, cameraContext);
    gRenderSample.reset();
}

} // namespace playback::exporting
