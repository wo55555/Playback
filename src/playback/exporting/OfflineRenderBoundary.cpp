#include "OfflineRenderBoundary.h"

#include "EncoderCatalog.h"
#include "ExportActivity.h"
#include "TransparentBackground.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/keyframe/FreezeTimelineEvaluator.h"
#include "playback/keyframe/TimeOfDayTimelineEvaluator.h"
#include "playback/keyframe/TimelapseTimelineEvaluator.h"
#include "playback/keyframe/WeatherTimelineEvaluator.h"
#include "playback/ports/PlatformHost.h"
#include "playback/visuals/ExportFrameCapture.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <string_view>
#include <utility>

namespace playback::exporting {

namespace {

constexpr auto     ReplayTickWaitTimeout = std::chrono::seconds{2};
constexpr auto     RenderWaitTimeout     = std::chrono::seconds{30};
constexpr auto     RenderWaitLogInterval = std::chrono::seconds{2};
// Far longer than a frame takes to render; it only bounds the stall when the capture does not come.
constexpr auto     SubmittedCaptureWait  = std::chrono::milliseconds{1000};
constexpr auto     WarmupSceneTimeout    = std::chrono::seconds{30};
constexpr auto     ForcedLoadingDelay    = std::chrono::seconds{5};
constexpr uint32_t StableWarmupFrames    = 3;
// Renderer time per warm-up render: one tick, 50 ms.
constexpr float WarmupStepTicks = 1.0f;

bool ticketsEqual(visuals::FrameTicket const& left, visuals::FrameTicket const& right) {
    return left.frameIndex == right.frameIndex && left.ptsNumerator == right.ptsNumerator
        && left.ptsDenominator == right.ptsDenominator;
}

// True when the world is frozen or client time still trails replay time during slowdown easing.
[[nodiscard]] bool isClientTimeLagged(ExportFramePlan const& frame) noexcept {
    if (frame.worldFrozen) return true;
    if (frame.replayTickDenominator <= 0 || frame.clientTickDenominator <= 0) return false;
    long double const replayTick =
        static_cast<long double>(frame.replayTickNumerator) / static_cast<long double>(frame.replayTickDenominator);
    long double const clientTick =
        static_cast<long double>(frame.clientTickNumerator) / static_cast<long double>(frame.clientTickDenominator);
    return clientTick + 1e-6L < replayTick;
}

[[nodiscard]] visuals::FrameTapStatus missingCaptureStatus() {
    visuals::FrameTapStatus status;
    status.state   = visuals::FrameTapState::Faulted;
    status.message = "The export frame capture is unavailable";
    return status;
}

} // namespace

OfflineRenderBoundary::OfflineRenderBoundary(
    ports::IReplaySession&                       replay,
    OfflineRenderPlatformPort                    platform,
    std::unique_ptr<IOfflineRenderFrameExecutor> executor
)
: mReplay(replay),
  mPort(std::move(platform)),
  mExecutor(std::move(executor)) {}

OfflineRenderBoundary::~OfflineRenderBoundary() { close(); }

void OfflineRenderBoundary::setKeyframePorts(ExportKeyframePorts ports) {
    if (mKeyframes) mKeyframes->reset();
    mKeyframes.emplace(std::move(ports));
}

bool OfflineRenderBoundary::open(
    uint32_t                                     capacity,
    ExportSettings const&                        settings,
    state::editing::model::EditorStateExt const& project,
    std::optional<std::string>                   cameraFallback
) {
    close();
    setOfflineRenderActivityActive(false);
    if (!mExecutor || !mPort.isClockInstalled || !mPort.isClockInstalled()) return false;
    if (!mExecutor->open(settings, project, cameraFallback)) return false;
    if (mKeyframes) mKeyframes->configure(project, std::move(cameraFallback));
    auto* const frameCapture = capture();
    if (!frameCapture) {
        if (mKeyframes) mKeyframes->reset();
        mExecutor->close();
        return false;
    }
    std::optional<uint32_t> alphaKey;
    if (settings.transparentBackground && supportsAlpha(settings.container, settings.videoCodec)) {
        alphaKey = transparentKeyColor(
            project.skyMode == state::editing::model::SkyMode::Solid,
            static_cast<uint32_t>(project.skyColor)
        );
    }
    // Downsample only when the executor actually rendered at the supersampled size. Otherwise the
    // capture would shrink a 1x frame and the encoder would scale it back up.
    uint32_t const captureDownsample =
        mExecutor->status().renderSizeChanged ? std::max<uint32_t>(settings.ssaa, 1u) : 1u;
    if (!frameCapture->openExportCapture(capacity, captureDownsample, alphaKey)) {
        frameCapture->closeExportCapture();
        if (mKeyframes) mKeyframes->reset();
        mExecutor->close();
        return false;
    }
    mCaptureCapacity          = capacity;
    mMaximumReplayTick        = std::max<int64_t>(0, settings.endTick);
    auto const maximumIntTick = std::min<int64_t>(mMaximumReplayTick, std::numeric_limits<int>::max());
    auto const startTick      = std::clamp<int64_t>(settings.startTick, 0, maximumIntTick);
    visuals::ReplaySampleTime const startTime{startTick, 1};
    auto const cameraSample = keyframe::sampleCameraTimeline(keyframe::CameraTimelineSource::Export, startTime);
    std::optional<keyframe::CameraRenderState> cameraViewpoint;
    if (mPort.rendererCamera) {
        if (auto const rendererCamera = mPort.rendererCamera()) cameraViewpoint = rendererCamera;
    }
    if (!cameraViewpoint) cameraViewpoint = mReplay.currentCameraViewpoint();
    if (cameraSample) cameraViewpoint = cameraSample->state;
    mReplay.setExportCameraViewpoint(cameraViewpoint);
    if (!cameraSample && cameraViewpoint) {
        ports::logDebug("Export camera timeline has no sample at the start tick; using the observer viewpoint");
    }
    bool const keyframeTimelapse = keyframe::hasActiveTimelapseTrack(project);
    if (!mReplay.beginExportTimeline(static_cast<int>([&]() -> int64_t {
            if ((!settings.timelapse || keyframeTimelapse) && keyframe::hasActiveFreezeTrack(project)) {
                auto const freezeEval =
                    keyframe::evaluateFreezeAt(project.freezeTrack, static_cast<long double>(startTick));
                if (freezeEval.frozen) {
                    auto const cNum = static_cast<int64_t>(std::llround(freezeEval.clientTick * 1'000'000.0L));
                    if (auto const cTime =
                            visuals::ReplaySampleTime::fromRational(std::max<int64_t>(0, cNum), 1'000'000)) {
                        return std::clamp<int64_t>(cTime->requiredAppliedTick(), 0, maximumIntTick);
                    }
                }
            }
            return startTick;
        }()))) {
        mReplay.endExportTimeline();
        frameCapture->closeExportCapture();
        if (mKeyframes) mKeyframes->reset();
        mExecutor->close();
        mMaximumReplayTick = 0;
        return false;
    }

    mTimelineInitialized           = false;
    mInitializationTickObserved    = false;
    mTimelapse                     = settings.timelapse || keyframeTimelapse;
    mPendingCutHandled             = false;
    mExportTimeOfDayTrack          = project.timeOfDayTrack;
    mExportWeatherTrack            = project.weatherTrack;
    mExportDaytimeOverrideEnabled  = project.daytimeOverrideEnabled;
    mExportDaytimeOverrideTicks    = state::editing::model::clampTimeOfDayTicks(project.daytimeOverrideTicks);
    mExportWeatherOverride         = project.weatherOverride;
    mExportSkyMode                 = project.skyMode;
    mExportSkyColor                = project.skyColor;
    if (alphaKey && mPort.skyBeforeForce) {
        // The key only exists while the solid sky is drawn, so the export forces it whatever the world page says.
        mSkyBeforeExport = mPort.skyBeforeForce();
        mExportSkyMode   = state::editing::model::SkyMode::Solid;
        mExportSkyColor  = static_cast<int>(*alphaKey);
    }
    mExportVisibility = project.visibility;
    mExportVisibilityDiff.invalidate();
    applyExportWorldEnv(static_cast<double>(startTick), 0.0f);
    mCaptureArmed                  = false;
    mWarmupFrames                  = settings.warmupFrames;
    mWarmupFramesRemaining         = mWarmupFrames;
    mWarmupStableFrames            = 0;
    mExtraRendersDone              = 0;
    mExtraRendersComplete          = false;
    setExportChunkFadeSkip(true);
    snapExportChunkFade();
    mWarmupStartedAt               = {};
    mWarmupLastLoggedAt            = {};
    mReplayTickRequestedAt         = {};
    mTickGateSuspendedForDimension = false;
    mState                         = OfflineRenderBoundaryState::Ready;
    mError                         = OfflineRenderBoundaryError::None;
    mMessage.clear();
    return true;
}

void OfflineRenderBoundary::close() {
    if (mProfiledFrames != 0) {
        auto const   frames        = mProfiledFrames;
        double const prepareMs     = static_cast<double>(mPrepareMicros) / 1000.0;
        double const chunkSettleMs = static_cast<double>(mChunkSettleMicros) / 1000.0;
        double const extraRenderMs = static_cast<double>(mExtraRenderMicros) / 1000.0;
        double const captureMs     = static_cast<double>(mCaptureMicros) / 1000.0;
        ports::logDebug(
            "Offline render frame profile: frames={}, extraRenders={} ({:.2f}/frame), chunkSettlePasses={}, "
            "chunkSettleMs={:.0f} ({:.2f}/frame), prepareMs={:.0f} ({:.2f}/frame), "
            "extraRenderMs={:.0f} ({:.2f}/frame), captureMs={:.0f} ({:.2f}/frame), "
            "captureWaits={} (missed={})",
            frames,
            mExtraRenderPasses,
            static_cast<double>(mExtraRenderPasses) / static_cast<double>(frames),
            mTotalChunkSettlePasses,
            chunkSettleMs,
            chunkSettleMs / static_cast<double>(frames),
            prepareMs,
            prepareMs / static_cast<double>(frames),
            extraRenderMs,
            extraRenderMs / static_cast<double>(frames),
            captureMs,
            captureMs / static_cast<double>(frames),
            mCaptureWaits,
            mCaptureWaitsMissed
        );
    }
    mPrepareMicros          = 0;
    mChunkSettleMicros      = 0;
    mExtraRenderMicros      = 0;
    mCaptureMicros          = 0;
    mExtraRenderPasses      = 0;
    mTotalChunkSettlePasses = 0;
    mCaptureWaits           = 0;
    mCaptureWaitsMissed     = 0;
    mProfiledFrames         = 0;
    mFrameStartedAt         = {};
    mExtraRendersStartedAt  = {};
    mExtraRendersEndedAt    = {};
    setExportChunkFadeSkip(false);
    setOfflineRenderActivityActive(false);
    clearStep();
    mReplayTickToken.reset();
    if (mTickGateOpen) {
        if (mPort.endTickGate) mPort.endTickGate();
        mTickGateOpen = false;
    }
    mReplay.endExportTimeline();
    if (auto* const frameCapture = capture()) frameCapture->closeExportCapture();
    if (mExecutor) mExecutor->close();
    if (mKeyframes) mKeyframes->reset();
    mPendingFrame.reset();
    mLastSubmittedFrame.reset();
    mCompletedFrameTicket.reset();
    mMaximumReplayTick             = 0;
    mWarmupFramesRemaining         = 0;
    mWarmupStableFrames            = 0;
    mRenderWaitStartedAt           = {};
    mRenderWaitLastLoggedAt        = {};
    mReplayTickRequestedAt         = {};
    mWarmupStartedAt               = {};
    mWarmupLastLoggedAt            = {};
    mTickGateSuspendedForDimension = false;
    mTimelineInitialized           = false;
    mInitializationTickObserved    = false;
    mTimelapse                     = false;
    mPendingCutHandled             = false;
    mExportTimeOfDayTrack          = {};
    mExportWeatherTrack            = {};
    mExportDaytimeOverrideEnabled  = false;
    mExportDaytimeOverrideTicks    = 6000;
    mExportWeatherOverride         = state::editing::model::WeatherOverride::Recorded;
    mExportSkyMode                 = state::editing::model::SkyMode::Vanilla;
    restoreForcedSky();
    mExportVisibility = {};
    mExportVisibilityDiff.invalidate();
    mCaptureArmed                  = false;
    mState                         = OfflineRenderBoundaryState::Closed;
    mError                         = OfflineRenderBoundaryError::None;
    mMessage.clear();
}

void OfflineRenderBoundary::cancel() {
    setExportChunkFadeSkip(false);
    setOfflineRenderActivityActive(false);
    clearStep();
    mReplayTickToken.reset();
    if (mTickGateOpen) {
        if (mPort.endTickGate) mPort.endTickGate();
        mTickGateOpen = false;
    }
    mReplay.endExportTimeline();
    if (auto* const frameCapture = capture()) frameCapture->closeExportCapture();
    if (mExecutor) mExecutor->close();
    if (mKeyframes) mKeyframes->reset();
    mPendingFrame.reset();
    mLastSubmittedFrame.reset();
    mCompletedFrameTicket.reset();
    mMaximumReplayTick             = 0;
    mWarmupFramesRemaining         = 0;
    mWarmupStableFrames            = 0;
    mRenderWaitStartedAt           = {};
    mRenderWaitLastLoggedAt        = {};
    mReplayTickRequestedAt         = {};
    mWarmupStartedAt               = {};
    mWarmupLastLoggedAt            = {};
    mTickGateSuspendedForDimension = false;
    mTimelineInitialized           = false;
    mInitializationTickObserved    = false;
    mTimelapse                     = false;
    mPendingCutHandled             = false;
    mExportTimeOfDayTrack          = {};
    mExportWeatherTrack            = {};
    mExportDaytimeOverrideEnabled  = false;
    mExportDaytimeOverrideTicks    = 6000;
    mExportWeatherOverride         = state::editing::model::WeatherOverride::Recorded;
    mExportSkyMode                 = state::editing::model::SkyMode::Vanilla;
    restoreForcedSky();
    mExportVisibility = {};
    mExportVisibilityDiff.invalidate();
    mCaptureArmed                  = false;
    mState                         = OfflineRenderBoundaryState::Cancelled;
    mError                         = OfflineRenderBoundaryError::None;
    mMessage                       = "Offline rendering was cancelled";
}

OfflineRenderStepResult OfflineRenderBoundary::advance(ExportFramePlan const& frame) {
    mLastWaitReason = OfflineRenderWaitReason::Unknown;
    if (mState == OfflineRenderBoundaryState::Faulted) return OfflineRenderStepResult::Failed;
    if (mState != OfflineRenderBoundaryState::Ready && mState != OfflineRenderBoundaryState::InitializingReplay
        && mState != OfflineRenderBoundaryState::PreparingReplay && mState != OfflineRenderBoundaryState::WarmingUp
        && mState != OfflineRenderBoundaryState::AwaitingDownload) {
        fault(OfflineRenderBoundaryError::InvalidState, "The offline renderer cannot accept another frame");
        return OfflineRenderStepResult::Failed;
    }
    if (frame.replayTickDenominator <= 0 || frame.ticket.ptsDenominator <= 0) {
        fault(OfflineRenderBoundaryError::InvalidFrame, "The offline render frame has an invalid time base");
        return OfflineRenderStepResult::Failed;
    }
    if (mCompletedFrameTicket) {
        if (!ticketsEqual(*mCompletedFrameTicket, frame.ticket)) {
            fault(
                OfflineRenderBoundaryError::InvalidFrame,
                "The completed render sample was not acknowledged in order"
            );
            return OfflineRenderStepResult::Failed;
        }
        mCompletedFrameTicket.reset();
        mLastWaitReason = OfflineRenderWaitReason::None;
        if (mFrameStartedAt != std::chrono::steady_clock::time_point{}) {
            auto const now = this->now();
            auto const begin =
                mExtraRendersStartedAt == std::chrono::steady_clock::time_point{} ? now : mExtraRendersStartedAt;
            auto const end =
                mExtraRendersEndedAt == std::chrono::steady_clock::time_point{} ? begin : mExtraRendersEndedAt;
            uint64_t settleMicros{};
            if (mChunkSettleStartedAt && mChunkSettleEndedAt >= *mChunkSettleStartedAt) {
                auto const elapsed = mChunkSettleEndedAt - *mChunkSettleStartedAt;
                settleMicros =
                    static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count());
            }
            auto const prepareAndSettleMicros = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(begin - mFrameStartedAt).count()
            );
            mChunkSettleMicros += settleMicros;
            mPrepareMicros += prepareAndSettleMicros > settleMicros ? prepareAndSettleMicros - settleMicros : 0;
            mExtraRenderMicros +=
                static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(end - begin).count());
            mCaptureMicros +=
                static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(now - end).count());
            ++mProfiledFrames;
            mFrameStartedAt = {};
        }
        return OfflineRenderStepResult::FrameSubmitted;
    }

    if (mPendingFrame && !ticketsEqual(mPendingFrame->ticket, frame.ticket)) {
        fault(OfflineRenderBoundaryError::InvalidFrame, "The offline render frame changed before it was submitted");
        return OfflineRenderStepResult::Failed;
    }
    if (!mPendingFrame) {
        auto* const frameCapture  = capture();
        auto const  captureStatus = frameCapture ? frameCapture->exportCaptureStatus() : missingCaptureStatus();
        if (captureStatus.state != visuals::FrameTapState::Active) {
            fault(OfflineRenderBoundaryError::CaptureUnavailable, "The export frame capture is not open");
            return OfflineRenderStepResult::Failed;
        }
        if (captureStatus.bufferedFrames + captureStatus.inFlightFrames >= mCaptureCapacity) {
            return waiting(OfflineRenderWaitReason::CaptureCapacity, OfflineRenderStepResult::Backpressured);
        }
        mPendingFrame           = frame;
        mPendingCutHandled      = false;
        mFrameTimeSpent         = false;
        mExtraRendersDone       = 0;
        mExtraRendersComplete   = false;
        resetChunkSettleState();
        mFrameStartedAt         = now();
        mExtraRendersStartedAt  = {};
        mExtraRendersEndedAt    = {};
        // Only the first frame and the first one of a new dimension have a warm-up to run.
        mState = !mTimelineInitialized ? OfflineRenderBoundaryState::InitializingReplay
               : warmupComplete()      ? OfflineRenderBoundaryState::PreparingReplay
                                       : OfflineRenderBoundaryState::WarmingUp;
    }

    if (mTimelineInitialized && !mPendingCutHandled) {
        mPendingCutHandled  = true;
        int const  nextTick     = targetTick(*mPendingFrame);
        int const  applied      = mReplay.getAppliedReplayTick();
        bool const hardCut      = mPendingFrame->hardCut;
        bool const unfreezeJump = mLastSubmittedFrame && isClientTimeLagged(*mLastSubmittedFrame)
                               && !isClientTimeLagged(*mPendingFrame) && nextTick - applied > 1;
        bool const needSeek = hardCut || nextTick < applied || (mTimelapse && nextTick - applied > 1) || unfreezeJump;
        if (needSeek) {
            if (!mReplay.beginExportCutSeek(nextTick, hardCut || nextTick < applied)) {
                fault(
                    OfflineRenderBoundaryError::ReplayUnavailable,
                    "The replay could not seek to the next export segment"
                );
                return OfflineRenderStepResult::Failed;
            }
            mTimelineInitialized        = false;
            mInitializationTickObserved = false;
            mCaptureArmed               = false;
            if (hardCut) {
                mWarmupFramesRemaining = mWarmupFrames;
                mWarmupStableFrames    = 0;
                mWarmupStartedAt       = {};
                mWarmupLastLoggedAt    = {};
            }
            mState = OfflineRenderBoundaryState::InitializingReplay;
        }
    }

    if (mTickGateOpen && mReplay.isDimensionTransitionPending()
        && (mState == OfflineRenderBoundaryState::InitializingReplay
            || mState == OfflineRenderBoundaryState::PreparingReplay)) {
        mReplayTickToken.reset();
        mReplayTickRequestedAt = {};
        if (mPort.endTickGate) mPort.endTickGate();
        mTickGateOpen                  = false;
        mTickGateSuspendedForDimension = true;
        mDimensionLoadingForced        = false;
        // The new dimension starts from a cold renderer, so it is owed the whole warm-up again.
        mWarmupFramesRemaining         = mWarmupFrames;
        mWarmupStableFrames            = 0;
        mWarmupStartedAt               = {};
        mWarmupLastLoggedAt            = {};
        mLastSettledChunk.reset();
        mInitialChunkSettleDone = false;
        setOfflineRenderActivityActive(false);
        ports::logDebug(
            "Offline replay tick gate suspended for a native dimension transition at replay tick {}",
            mReplay.getAppliedReplayTick()
        );
        return waiting(OfflineRenderWaitReason::DimensionTransition);
    }

    if (!mTickGateOpen
        && (mState == OfflineRenderBoundaryState::InitializingReplay
            || mState == OfflineRenderBoundaryState::PreparingReplay)) {
        prepareExportObserver(*mPendingFrame);
        switch (mReplay.prepareExportTick(targetTick(*mPendingFrame))) {
        case ports::ReplayExportTickState::Unavailable:
            fault(OfflineRenderBoundaryError::ReplayUnavailable, "The replay became unavailable during export");
            return OfflineRenderStepResult::Failed;
        case ports::ReplayExportTickState::Invalid:
            fault(
                OfflineRenderBoundaryError::InvalidFrame,
                "The export frame moved backwards or changed its initialization tick"
            );
            return OfflineRenderStepResult::Failed;
        case ports::ReplayExportTickState::Failed:
            fault(OfflineRenderBoundaryError::ReplayFailed, "The replay failed while preparing an export frame");
            return OfflineRenderStepResult::Failed;
        case ports::ReplayExportTickState::Waiting:
            return waiting(OfflineRenderWaitReason::ReplayPreparation);
        case ports::ReplayExportTickState::Ready:
            break;
        }

        if (mTickGateSuspendedForDimension) {
            updateExportCamera(*mPendingFrame);
            auto const now = this->now();
            if (mWarmupStartedAt == std::chrono::steady_clock::time_point{}) mWarmupStartedAt = now;
            if (!mExecutor || !mExecutor->isUiStable()) {
                if (!mDimensionLoadingForced && now - mWarmupStartedAt > ForcedLoadingDelay && mExecutor) {
                    mDimensionLoadingForced = mExecutor->forceFinishDimensionLoading();
                }
                if (now - mWarmupStartedAt > WarmupSceneTimeout) {
                    fault(
                        OfflineRenderBoundaryError::ReplayUnavailable,
                        "The native dimension loading screen did not become stable within 30 seconds"
                    );
                    return OfflineRenderStepResult::Failed;
                }
                return waiting(OfflineRenderWaitReason::UiStable);
            }
            mWarmupStartedAt    = {};
            mWarmupLastLoggedAt = {};
        }

        if (!mTimelineInitialized) {
            if (!mReplay.finishExportTimelineInitialization()) {
                fault(
                    OfflineRenderBoundaryError::ReplayFailed,
                    "The replay was not stable after export initialization"
                );
                return OfflineRenderStepResult::Failed;
            }
            mTimelineInitialized        = true;
            mInitializationTickObserved = false;
            mCaptureArmed               = false;
        }

        if (!mPort.beginTickGate || !mPort.beginTickGate()) {
            fault(OfflineRenderBoundaryError::TickUnavailable, "The offline replay tick gate is unavailable");
            return OfflineRenderStepResult::Failed;
        }
        mTickGateOpen = true;
        if (mTickGateSuspendedForDimension) {
            ports::logDebug(
                "Offline replay tick gate resumed after the native dimension transition at replay tick {}",
                mReplay.getAppliedReplayTick()
            );
            mTickGateSuspendedForDimension = false;
        }
        setOfflineRenderActivityActive(true);
        mState = OfflineRenderBoundaryState::PreparingReplay;
    }

    if (mState == OfflineRenderBoundaryState::InitializingReplay
        || mState == OfflineRenderBoundaryState::PreparingReplay) {
        if (mReplayTickToken) {
            if (!mPort.wasTickCompleted || !mPort.wasTickCompleted(*mReplayTickToken)) {
                auto const now = this->now();
                if (mReplayTickRequestedAt == std::chrono::steady_clock::time_point{}) {
                    mReplayTickRequestedAt = now;
                }
                if (now - mReplayTickRequestedAt < ReplayTickWaitTimeout) {
                    return waiting(OfflineRenderWaitReason::NativeTick);
                }
                fault(OfflineRenderBoundaryError::TickUnavailable, "The offline replay tick did not execute");
                return OfflineRenderStepResult::Failed;
            }

            auto const completion = mPort.tickCompletion ? mPort.tickCompletion(*mReplayTickToken) : std::nullopt;
            if (!completion || !completion->clientTickExecuted) {
                fault(
                    OfflineRenderBoundaryError::TickUnavailable,
                    "The offline replay tick completed without a native client tick"
                );
                return OfflineRenderStepResult::Failed;
            }
            int const advancedTicks = completion->replayTicksAdvanced();
            if (mTimelineInitialized && (advancedTicks < 0 || advancedTicks > 1)) {
                fault(
                    OfflineRenderBoundaryError::TickUnavailable,
                    "A continuous export client tick advanced more than one replay tick"
                );
                return OfflineRenderStepResult::Failed;
            }
            if (!mTimelineInitialized && completion->replayTickAfter == targetTick(*mPendingFrame)
                && !mReplay.isSeekPending()) {
                mInitializationTickObserved = true;
            }
            mReplayTickToken.reset();
            mReplayTickRequestedAt = {};
        }

        auto requestReplayTick = [&]() -> OfflineRenderStepResult {
            runtime::OfflineReplayTickToken token;
            auto const                      requested =
                mPort.requestTick ? mPort.requestTick(token) : runtime::OfflineReplayTickRequestResult::Unavailable;
            switch (requested) {
            case runtime::OfflineReplayTickRequestResult::Requested:
                mReplayTickToken       = token;
                mReplayTickRequestedAt = now();
                return waiting(OfflineRenderWaitReason::NativeTick);
            case runtime::OfflineReplayTickRequestResult::Unavailable:
                fault(OfflineRenderBoundaryError::TickUnavailable, "The offline replay tick gate is unavailable");
                return OfflineRenderStepResult::Failed;
            case runtime::OfflineReplayTickRequestResult::Busy:
                fault(OfflineRenderBoundaryError::TickUnavailable, "The offline replay tick gate is already in use");
                return OfflineRenderStepResult::Failed;
            }
            return waiting(OfflineRenderWaitReason::NativeTick);
        };

        prepareExportObserver(*mPendingFrame);
        switch (mReplay.prepareExportTick(targetTick(*mPendingFrame))) {
        case ports::ReplayExportTickState::Unavailable:
            fault(OfflineRenderBoundaryError::ReplayUnavailable, "The replay became unavailable during export");
            return OfflineRenderStepResult::Failed;
        case ports::ReplayExportTickState::Invalid:
            fault(
                OfflineRenderBoundaryError::InvalidFrame,
                "The export frame moved backwards or changed its initialization tick"
            );
            return OfflineRenderStepResult::Failed;
        case ports::ReplayExportTickState::Failed:
            fault(OfflineRenderBoundaryError::ReplayFailed, "The replay failed while preparing an export frame");
            return OfflineRenderStepResult::Failed;
        case ports::ReplayExportTickState::Waiting:
            return requestReplayTick();
        case ports::ReplayExportTickState::Ready:
            break;
        }

        updateExportCamera(*mPendingFrame);

        if (!mTimelineInitialized) {
            if (!mInitializationTickObserved) return requestReplayTick();
            if (!mReplay.finishExportTimelineInitialization()) {
                fault(
                    OfflineRenderBoundaryError::ReplayFailed,
                    "The replay was not stable after export initialization"
                );
                return OfflineRenderStepResult::Failed;
            }
            mTimelineInitialized        = true;
            mInitializationTickObserved = false;
            mCaptureArmed               = false;
            mState                      = OfflineRenderBoundaryState::WarmingUp;
        }

        if (!warmupComplete()) {
            mState = OfflineRenderBoundaryState::WarmingUp;
            return advanceWarmup(*mPendingFrame);
        }

        if (!mChunkSettleComplete) {
            if (!advanceChunkSettle(*mPendingFrame)) return OfflineRenderStepResult::Failed;
            if (!mChunkSettleComplete) return waiting(OfflineRenderWaitReason::ExtraRender);
        }

        if (!mExtraRendersComplete) {
            if (!advanceExtraRenders(*mPendingFrame)) return OfflineRenderStepResult::Failed;
            if (!mExtraRendersComplete) return waiting(OfflineRenderWaitReason::ExtraRender);
        }

        if (!hasStep(OfflineRenderClockKind::Capture)
            && !publishStep(*mPendingFrame, OfflineRenderClockKind::Capture)) {
            return OfflineRenderStepResult::Failed;
        }
        mState                   = OfflineRenderBoundaryState::AwaitingDownload;
        mSubmittedCaptureAwaited = false;
        mRenderWaitStartedAt     = now();
        mRenderWaitLastLoggedAt  = {};
    }

    if (mState == OfflineRenderBoundaryState::WarmingUp) return advanceWarmup(*mPendingFrame);

    if (mState != OfflineRenderBoundaryState::AwaitingDownload) {
        return waiting(OfflineRenderWaitReason::ReplayPreparation);
    }
    if (!hasStep(OfflineRenderClockKind::Capture)) {
        fault(OfflineRenderBoundaryError::ClockUnavailable, "The explicit offline render lost its clock sample");
        return OfflineRenderStepResult::Failed;
    }

    auto* const frameCapture = capture();
    if (!frameCapture) {
        fault(OfflineRenderBoundaryError::CaptureUnavailable, "The export frame capture is unavailable");
        return OfflineRenderStepResult::Failed;
    }

    // Retried every step: the tap refuses while a previous capture is in flight.
    if (!mCaptureArmed) {
        mCaptureArmed = frameCapture->armExportCapture(mPendingFrame->ticket);
        if (mCaptureArmed && mPort.markCaptureArmed) mPort.markCaptureArmed(mStep->token);
    }

    auto const captureStatus = frameCapture->exportCaptureStatus();
    if (captureStatus.state == visuals::FrameTapState::Faulted) {
        fault(
            OfflineRenderBoundaryError::CaptureFailed,
            captureStatus.message.empty() ? "The export frame capture failed" : captureStatus.message
        );
        return OfflineRenderStepResult::Failed;
    }
    if (captureStatus.state != visuals::FrameTapState::Active) {
        fault(
            OfflineRenderBoundaryError::CaptureUnavailable,
            captureStatus.message.empty() ? "The export frame capture became unavailable" : captureStatus.message
        );
        return OfflineRenderStepResult::Failed;
    }

    // executeSample only reports the clock being applied, not that the capture landed.
    auto const executed =
        mExecutor ? mExecutor->executeSample(*mPendingFrame, mStep->token) : OfflineRenderFrameExecutionResult::Failed;
    if (executed == OfflineRenderFrameExecutionResult::Failed) {
        auto const executorStatus = mExecutor ? mExecutor->status() : OfflineRenderFrameExecutorStatus{};
        fault(
            OfflineRenderBoundaryError::CaptureUnavailable,
            executorStatus.message.empty() ? "The explicit offline render failed" : executorStatus.message
        );
        return OfflineRenderStepResult::Failed;
    }

    if (captureStatus.bufferedFrames != 0) {
        mRenderWaitStartedAt    = {};
        mRenderWaitLastLoggedAt = {};
        return waiting(OfflineRenderWaitReason::CollectPending);
    }

    // The capture is still armed, so a scene submit that raced the permit was discarded and must be rendered again.
    // Each re-render gets its own timeout; the retry cap bounds the total wait.
    if (captureStatus.armed && captureStatus.inFlightFrames == 0 && mPort.retryMissedScene
        && mPort.retryMissedScene(mStep->token)) {
        mRenderWaitStartedAt     = {};
        mSubmittedCaptureAwaited = false;
    }

    auto const now = this->now();
    if (mRenderWaitStartedAt == std::chrono::steady_clock::time_point{}) mRenderWaitStartedAt = now;
    if (mRenderWaitLastLoggedAt == std::chrono::steady_clock::time_point{}
        || now - mRenderWaitLastLoggedAt >= RenderWaitLogInterval) {
        auto const elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - mRenderWaitStartedAt);
        ports::logDebug(
            "Offline render waiting for the frame capture (frame={}, elapsedMs={}, armed={}, inFlight={}, "
            "buffered={}, state={})",
            mPendingFrame->ticket.frameIndex,
            elapsed.count(),
            captureStatus.armed,
            captureStatus.inFlightFrames,
            captureStatus.bufferedFrames,
            static_cast<uint32_t>(captureStatus.state)
        );
        mRenderWaitLastLoggedAt = now;
    }
    if (now - mRenderWaitStartedAt > RenderWaitTimeout) {
        fault(OfflineRenderBoundaryError::CaptureFailed, "The export frame was not captured within 30 seconds");
        return OfflineRenderStepResult::Failed;
    }
    if (!mCaptureArmed) return waiting(OfflineRenderWaitReason::CaptureArm);
    if (executed == OfflineRenderFrameExecutionResult::Waiting) return waiting(OfflineRenderWaitReason::CpuSample);
    return waiting(OfflineRenderWaitReason::CapturePending);
}

bool OfflineRenderBoundary::beginDrain() {
    if (mState != OfflineRenderBoundaryState::Ready || mPendingFrame || mCompletedFrameTicket) return false;
    clearStep();
    mReplay.endExportTimeline();
    mState = OfflineRenderBoundaryState::Draining;
    return true;
}

bool OfflineRenderBoundary::isDrained() {
    if (mState != OfflineRenderBoundaryState::Draining) return false;
    if (mExecutor) mExecutor->pollCapture();
    auto* const frameCapture = capture();
    if (!frameCapture) return false;
    auto const captureStatus = frameCapture->exportCaptureStatus();
    return captureStatus.bufferedFrames == 0 && captureStatus.inFlightFrames == 0 && !captureStatus.armed;
}

// The render thread captures a frame as soon as it has submitted it, so once the render has returned its capture is on
// the way. Blocking for it costs less than another pass of the game loop, and that pass would send the renderer the
// same frame a second time.
std::chrono::milliseconds OfflineRenderBoundary::submittedCaptureWait() {
    if (mState != OfflineRenderBoundaryState::AwaitingDownload || !mCaptureArmed || mSubmittedCaptureAwaited
        || !hasStep(OfflineRenderClockKind::Capture)) {
        return {};
    }
    auto* const frameCapture = capture();
    if (!frameCapture || !frameCapture->canCaptureSubmittedScene()) return {};
    if (!mPort.wasSampleApplied || !mPort.wasSampleApplied(mStep->token)) return {};
    mSubmittedCaptureAwaited = true;
    return SubmittedCaptureWait;
}

std::optional<visuals::CapturedFrame> OfflineRenderBoundary::finishDownload() {
    if (mExecutor) mExecutor->pollCapture();
    auto* const frameCapture = capture();
    if (!frameCapture) return std::nullopt;
    auto const wait  = submittedCaptureWait();
    auto       frame = frameCapture->collectExportFrame(wait);
    if (wait > std::chrono::milliseconds::zero()) {
        ++mCaptureWaits;
        if (!frame) ++mCaptureWaitsMissed;
    }
    if (!frame) return std::nullopt;

    if (!mPendingFrame) {
        if (mState == OfflineRenderBoundaryState::Draining) return frame;
        fault(OfflineRenderBoundaryError::CaptureFailed, "The GPU download completed outside its render sample");
        return std::nullopt;
    }

    if (!ticketsEqual(mPendingFrame->ticket, frame->ticket)) {
        fault(OfflineRenderBoundaryError::CaptureFailed, "The GPU download ticket does not match its render sample");
        return std::nullopt;
    }
    if (!hasStep(OfflineRenderClockKind::Capture) || !mPort.wasSampleApplied || !mPort.wasSampleApplied(mStep->token)) {
        fault(
            OfflineRenderBoundaryError::ClockUnavailable,
            "The captured frame completed before its fractional clock was applied"
        );
        return std::nullopt;
    }

    if (mExecutor) mExecutor->completeSample(mPendingFrame->ticket);
    clearStep();
    mCaptureArmed       = false;
    mLastSubmittedFrame = mPendingFrame;
    mPendingFrame.reset();
    mCompletedFrameTicket = frame->ticket;
    mState                = OfflineRenderBoundaryState::Ready;
    return frame;
}

OfflineRenderBoundaryStatus OfflineRenderBoundary::status() {
    OfflineRenderBoundaryStatus result;
    result.state                 = mState;
    result.error                 = mError;
    result.message               = mMessage;
    if (auto* const frameCapture = capture()) {
        result.capture = frameCapture->exportCaptureStatus();
    } else {
        result.capture = missingCaptureStatus();
    }
    result.executor              = mExecutor ? mExecutor->status() : OfflineRenderFrameExecutorStatus{};
    result.warmupFramesRemaining = mWarmupFramesRemaining;
    result.warmupStableFrames    = mWarmupStableFrames;
    // A drained capture reports Completed, so only an explicit failure or cancellation is a fault here.
    if (result.state != OfflineRenderBoundaryState::Faulted) {
        if (result.capture.state == visuals::FrameTapState::Faulted) {
            fault(
                OfflineRenderBoundaryError::CaptureFailed,
                result.capture.message.empty() ? "The export frame capture failed" : result.capture.message
            );
        } else if (result.state != OfflineRenderBoundaryState::Closed
                   && result.state != OfflineRenderBoundaryState::Cancelled
                   && result.capture.state == visuals::FrameTapState::Cancelled) {
            fault(
                OfflineRenderBoundaryError::CaptureUnavailable,
                result.capture.message.empty() ? "The export frame capture became unavailable" : result.capture.message
            );
        }
    }
    if (mState == OfflineRenderBoundaryState::Faulted) {
        result.state   = mState;
        result.error   = mError;
        result.message = mMessage;
    }
    return result;
}

int OfflineRenderBoundary::targetTick(ExportFramePlan const& frame) const {
    auto const sample = visuals::ReplaySampleTime::fromRational(frame.clientTickNumerator, frame.clientTickDenominator);
    if (!sample) return 0;
    auto const clamped = std::clamp<int64_t>(sample->requiredAppliedTick(), 0, mMaximumReplayTick);
    return clamped > std::numeric_limits<int>::max() ? std::numeric_limits<int>::max() : static_cast<int>(clamped);
}

std::optional<OfflineRenderClockSample> OfflineRenderBoundary::clockSample(ExportFramePlan const& frame) const {
    auto const replayTime =
        visuals::ReplaySampleTime::fromRational(frame.replayTickNumerator, frame.replayTickDenominator);
    auto const clientTime =
        visuals::ReplaySampleTime::fromRational(frame.clientTickNumerator, frame.clientTickDenominator);
    if (!replayTime || !clientTime) return std::nullopt;

    long double const current = clientTime->value();
    if (current < 0.0L || current > static_cast<long double>(mMaximumReplayTick)) return std::nullopt;

    bool unfreezeJump = false;
    if (mLastSubmittedFrame && isClientTimeLagged(*mLastSubmittedFrame) && !isClientTimeLagged(frame)) {
        if (auto const lastClientTime = visuals::ReplaySampleTime::fromRational(
                mLastSubmittedFrame->clientTickNumerator,
                mLastSubmittedFrame->clientTickDenominator
            )) {
            unfreezeJump = clientTime->requiredAppliedTick() - lastClientTime->requiredAppliedTick() > 1;
        }
    }

    long double delta             = 0.0L;
    int64_t     previousWholeTick = frame.clientTickNumerator / frame.clientTickDenominator;
    if (mLastSubmittedFrame && !frame.hardCut && !unfreezeJump) {
        delta = current
              - static_cast<long double>(mLastSubmittedFrame->clientTickNumerator)
                    / static_cast<long double>(mLastSubmittedFrame->clientTickDenominator);
        previousWholeTick = mLastSubmittedFrame->clientTickNumerator / mLastSubmittedFrame->clientTickDenominator;
    }
    if (delta < 0.0L || delta > static_cast<long double>(std::numeric_limits<float>::max())) return std::nullopt;

    int64_t const currentWholeTick = frame.clientTickNumerator / frame.clientTickDenominator;
    int64_t const wholeTicks       = currentWholeTick - previousWholeTick;
    if (wholeTicks < 0 || wholeTicks > std::numeric_limits<int>::max()) return std::nullopt;

    return OfflineRenderClockSample{
        *replayTime,
        *clientTime,
        static_cast<float>(delta),
        static_cast<int>(wholeTicks),
        frame.ticket.frameIndex,
    };
}

void OfflineRenderBoundary::prepareExportObserver(ExportFramePlan const& frame) {
    if (mReplay.isDimensionTransitionPending()) return;
    int const nextTick = targetTick(frame);
    if (mTimelineInitialized && mReplay.getAppliedReplayTick() >= nextTick) return;
    auto const sample = clockSample(frame);
    if (!sample) return;
    applyExportWorldEnv(static_cast<double>(sample->replayTime.value()), sample->clientTime.partialTick());
    updateExportCameraAt(sample->replayTime, !mTickGateSuspendedForDimension && mTimelineInitialized);
}

void OfflineRenderBoundary::updateExportCamera(ExportFramePlan const& frame) {
    auto const sample = clockSample(frame);
    if (!sample) {
        mReplay.setExportCameraViewpoint(std::nullopt);
        return;
    }
    updateExportCameraAt(sample->replayTime, !mTickGateSuspendedForDimension);
}

void OfflineRenderBoundary::updateExportCameraAt(visuals::ReplaySampleTime const& time, bool allowObserverFallback) {
    auto const cameraSample = keyframe::sampleCameraTimeline(keyframe::CameraTimelineSource::Export, time);
    if (cameraSample) {
        mReplay.setExportCompatCamera(cameraSample->mode, cameraSample->subject);
    } else {
        mReplay.setExportCompatCamera(state::editing::model::CameraKeyframeMode::Interpolated, std::nullopt);
    }
    auto viewpoint = mReplay.exportCameraViewpoint();
    if (cameraSample) {
        viewpoint = cameraSample->state;
    } else if (!viewpoint && allowObserverFallback) {
        // A dimension change drops the viewpoint, whose coordinates belong to the old dimension. Without a camera of
        // its own the export goes on from where the replay put the observer in the new one. Not behind the game's
        // loading screen, though: moving the observer there keeps the screen up.
        viewpoint = mReplay.currentCameraViewpoint();
    }
    mReplay.setExportCameraViewpoint(viewpoint);
    if (viewpoint) mReplay.updateExportObserver(*viewpoint);
}

OfflineRenderStepResult
OfflineRenderBoundary::waiting(OfflineRenderWaitReason reason, OfflineRenderStepResult result) noexcept {
    mLastWaitReason = reason;
    return result;
}

OfflineRenderStepResult OfflineRenderBoundary::advanceWarmup(ExportFramePlan const& frame) {
    if (warmupComplete()) {
        mState = OfflineRenderBoundaryState::PreparingReplay;
        return waiting(OfflineRenderWaitReason::ReplayPreparation);
    }
    auto const warmupNow = now();
    if (mWarmupStartedAt == std::chrono::steady_clock::time_point{}) mWarmupStartedAt = warmupNow;
    if (!hasStep(OfflineRenderClockKind::Warmup) && !publishStep(frame, OfflineRenderClockKind::Warmup)) {
        return OfflineRenderStepResult::Failed;
    }

    switch (mExecutor ? mExecutor->executeWarmup(mStep->token) : OfflineRenderFrameExecutionResult::Failed) {
    case OfflineRenderFrameExecutionResult::Waiting: {
        auto const now = this->now();
        if (mRenderWaitStartedAt == std::chrono::steady_clock::time_point{}) mRenderWaitStartedAt = now;
        if (mRenderWaitLastLoggedAt == std::chrono::steady_clock::time_point{}
            || now - mRenderWaitLastLoggedAt >= RenderWaitLogInterval) {
            auto const elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - mRenderWaitStartedAt);
            ports::logDebug(
                "Offline warm-up waiting for render completion (remaining={}, elapsedMs={})",
                mWarmupFramesRemaining,
                elapsed.count()
            );
            mRenderWaitLastLoggedAt = now;
        }
        if (now - mRenderWaitStartedAt > RenderWaitTimeout) {
            fault(
                OfflineRenderBoundaryError::CaptureFailed,
                "The matching warm-up scene submission did not complete within 30 seconds"
            );
            return OfflineRenderStepResult::Failed;
        }
    }
        return waiting(OfflineRenderWaitReason::WarmupCpu);
    case OfflineRenderFrameExecutionResult::Failed: {
        auto const executorStatus = mExecutor ? mExecutor->status() : OfflineRenderFrameExecutorStatus{};
        fault(
            OfflineRenderBoundaryError::CaptureUnavailable,
            executorStatus.message.empty() ? "The offline warm-up render failed" : executorStatus.message
        );
        return OfflineRenderStepResult::Failed;
    }
    case OfflineRenderFrameExecutionResult::Executed:
        break;
    }

    if (!mPort.wasSampleApplied || !mPort.wasSampleApplied(mStep->token)) {
        fault(OfflineRenderBoundaryError::ClockUnavailable, "The warm-up render did not apply its clock sample");
        return OfflineRenderStepResult::Failed;
    }

    mRenderWaitStartedAt    = {};
    mRenderWaitLastLoggedAt = {};
    if (mExecutor) mExecutor->completeWarmup();
    auto const executor = mExecutor ? mExecutor->status() : OfflineRenderFrameExecutorStatus{};
    clearStep();
    if (mWarmupFramesRemaining != 0) --mWarmupFramesRemaining;
    bool const stableFrame = executor.uiStable;
    mWarmupStableFrames    = stableFrame ? mWarmupStableFrames + 1 : 0;

    auto const now = this->now();
    if (!stableFrame
        && (mWarmupLastLoggedAt == std::chrono::steady_clock::time_point{}
            || now - mWarmupLastLoggedAt >= RenderWaitLogInterval)) {
        auto const elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - mWarmupStartedAt);
        ports::logWarn(
            "Offline scene is not stable during warm-up (elapsedMs={}, frame={}, uiStable={}, remaining={}, "
            "stableFrames={}/{})",
            elapsed.count(),
            frame.ticket.frameIndex,
            executor.uiStable,
            mWarmupFramesRemaining,
            mWarmupStableFrames,
            StableWarmupFrames
        );
        mWarmupLastLoggedAt = now;
    }

    if (mWarmupFramesRemaining == 0 && !stableFrame && now - mWarmupStartedAt > WarmupSceneTimeout) {
        fault(OfflineRenderBoundaryError::ReplayUnavailable, "The export scene did not become stable during warm-up");
        return OfflineRenderStepResult::Failed;
    }
    if (warmupComplete()) mState = OfflineRenderBoundaryState::PreparingReplay;
    if (mWarmupFramesRemaining != 0) return waiting(OfflineRenderWaitReason::WarmupBudget);
    if (mWarmupStableFrames < StableWarmupFrames) return waiting(OfflineRenderWaitReason::WarmupUi);
    return waiting(OfflineRenderWaitReason::ReplayPreparation);
}

bool OfflineRenderBoundary::warmupComplete() const {
    return mWarmupFramesRemaining == 0 && mWarmupStableFrames >= StableWarmupFrames;
}

bool OfflineRenderBoundary::hasStep(OfflineRenderClockKind kind) const { return mStep && mStep->kind == kind; }

bool OfflineRenderBoundary::publishStep(ExportFramePlan const& frame, OfflineRenderClockKind kind) {
    auto sample = clockSample(frame);
    if (!sample) {
        fault(OfflineRenderBoundaryError::InvalidFrame, "The offline render clock sample is invalid");
        return false;
    }
    applyExportWorldEnv(static_cast<double>(sample->replayTime.value()), sample->clientTime.partialTick());
    sample->kind = kind;
    if (kind == OfflineRenderClockKind::Warmup) {
        // The scene holds still while the renderers' time runs.
        sample->deltaTicks = WarmupStepTicks;
        sample->wholeTicks = 0;
    } else if (mFrameTimeSpent) {
        sample->deltaTicks = 0.0f;
        sample->wholeTicks = 0;
    }

    if (!mPort.publishClockSample) {
        fault(OfflineRenderBoundaryError::ClockUnavailable, "The fractional render clock is unavailable");
        return false;
    }
    OfflineRenderClockToken token;
    switch (mPort.publishClockSample(*sample, token)) {
    case OfflineRenderClockPublishResult::Published:
        mStep = PublishedStep{token, kind};
        if (kind != OfflineRenderClockKind::Warmup) mFrameTimeSpent = true;
        return true;
    case OfflineRenderClockPublishResult::Unavailable:
        fault(OfflineRenderBoundaryError::ClockUnavailable, "The fractional render clock is unavailable");
        return false;
    case OfflineRenderClockPublishResult::Busy:
        fault(OfflineRenderBoundaryError::ClockUnavailable, "The fractional render clock is already in use");
        return false;
    case OfflineRenderClockPublishResult::InvalidSample:
        fault(OfflineRenderBoundaryError::InvalidFrame, "The fractional render clock rejected the frame sample");
        return false;
    }
    return false;
}

// Extra renders draw this frame's scene without a capture, which lets the denoiser accumulate on it before the frame
// is saved. Only the first non-warmup step, including a chunk settle pass, advances the frame's time.
bool OfflineRenderBoundary::advanceExtraRenders(ExportFramePlan const& frame) {
    if (mExtraRendersStartedAt == std::chrono::steady_clock::time_point{}) mExtraRendersStartedAt = now();
    if (!mExecutor || mExtraRendersDone >= mExecutor->extraRenders()) {
        if (hasStep(OfflineRenderClockKind::ExtraRender)) clearStep();
        mExtraRendersComplete = true;
        if (mExtraRendersEndedAt == std::chrono::steady_clock::time_point{}) mExtraRendersEndedAt = now();
        return true;
    }
    if (!hasStep(OfflineRenderClockKind::ExtraRender) && !publishStep(frame, OfflineRenderClockKind::ExtraRender)) {
        return false;
    }
    mExecutor->pollCapture();
    // One step per render, so a step that stays published cannot be counted twice.
    if (mPort.wasSampleApplied && mPort.wasSampleApplied(mStep->token)) {
        clearStep();
        ++mExtraRendersDone;
        ++mExtraRenderPasses;
        if (mExtraRendersDone >= mExecutor->extraRenders()) {
            mExtraRendersComplete = true;
            mExtraRendersEndedAt  = now();
        }
    }
    return true;
}

void OfflineRenderBoundary::resetChunkSettleState() noexcept {
    mChunkSettleComplete             = false;
    mChunkSettlePasses               = 0;
    mChunkSettleZeroStreak           = 0;
    mChunkSettleStartedAt            = std::nullopt;
    mChunkSettleEndedAt              = {};
    mChunkSettleLastProgressAt       = {};
    mChunkSettleLastQueueChangeAt    = {};
    mChunkSettleLastChunkQueueSize   = 0;
    mChunkSettleLastTerrainQueueSize = 0;
    mChunkSettleBestInFlight         = 0;
    mChunkSettleLastProgressCount    = 0;
}

void OfflineRenderBoundary::setExportChunkFadeSkip(bool enabled) {
    resetChunkSettleState();
    mLastSettledChunk.reset();
    mInitialChunkSettleDone = false;
    if (mPort.setExportChunkFadeSkip) mPort.setExportChunkFadeSkip(enabled);
}

void OfflineRenderBoundary::snapExportChunkFade() {
    if (mPort.snapLoadedRenderChunkFade) mPort.snapLoadedRenderChunkFade();
}

std::optional<std::pair<int, int>> OfflineRenderBoundary::currentExportChunk() const {
    auto const vp = mReplay.exportCameraViewpoint();
    if (!vp) return std::nullopt;
    return std::pair<int, int>{
        static_cast<int>(std::floor(vp->x / 16.0)),
        static_cast<int>(std::floor(vp->z / 16.0)),
    };
}

bool OfflineRenderBoundary::advanceChunkSettle(ExportFramePlan const& frame) {
    using namespace std::chrono_literals;
    if (!mPort.sampleChunkSettle) {
        mChunkSettleComplete = true;
        return true;
    }
    auto const now             = nowOr(mPort);
    auto const curChunk        = currentExportChunk();
    bool const isMajorBoundary = !mInitialChunkSettleDone || frame.ticket.frameIndex == 0 || frame.hardCut;
    auto const sampleSettle    = [this] { return mPort.sampleChunkSettle().value_or(ExportChunkSettleSample{}); };
    auto const progressCount   = [this] {
        return mPort.renderChunkProgressCounter ? mPort.renderChunkProgressCounter() : uint64_t{0};
    };

    if (!mChunkSettleStartedAt) {
        bool const chunkChanged = curChunk && mLastSettledChunk != curChunk;
        auto const snap         = sampleSettle();
        bool const forceCheck   = isMajorBoundary || chunkChanged || snap.observerServerSyncPending;
        if (!forceCheck && snap.inFlight == 0 && !snap.cullPending) {
            mChunkSettleComplete = true;
            return true;
        }
        mChunkSettleStartedAt         = now;
        mChunkSettleLastQueueChangeAt = now;
        mChunkSettleLastProgressAt    = now;
        mChunkSettleBestInFlight      = snap.inFlight > 0 ? snap.inFlight : std::numeric_limits<size_t>::max();
        mChunkSettleLastProgressCount = progressCount();
        if (isMajorBoundary) snapExportChunkFade();
    }

    if (!hasStep(OfflineRenderClockKind::ExtraRender) && !publishStep(frame, OfflineRenderClockKind::ExtraRender)) {
        return false;
    }
    mExecutor->pollCapture();
    auto const maxTime = isMajorBoundary ? 20000ms : 4000ms;
    auto const elapsed = now - *mChunkSettleStartedAt;
    auto const finish  = [&] {
        if (curChunk) mLastSettledChunk = curChunk;
        mInitialChunkSettleDone = true;
        mChunkSettleEndedAt     = now;
        mChunkSettleComplete    = true;
    };
    if (!mPort.wasSampleApplied || !mPort.wasSampleApplied(mStep->token)) {
        if (elapsed < maxTime) return true;
        clearStep();
        ports::logDebug(
            "Offline render chunk settle timed out waiting for clock application (frame={}, passes={})",
            frame.ticket.frameIndex,
            mChunkSettlePasses
        );
        finish();
        return true;
    }

    clearStep();
    ++mChunkSettlePasses;
    ++mTotalChunkSettlePasses;

    auto const progress     = progressCount();
    bool const madeProgress = progress != mChunkSettleLastProgressCount;
    if (madeProgress) {
        mChunkSettleLastProgressCount = progress;
        mChunkSettleLastProgressAt    = now;
    }

    auto const snap         = sampleSettle();
    bool const queueChanged = snap.chunkQueueSize != mChunkSettleLastChunkQueueSize
                           || snap.terrainChunkQueueSize != mChunkSettleLastTerrainQueueSize;
    if (queueChanged) {
        mChunkSettleLastChunkQueueSize   = snap.chunkQueueSize;
        mChunkSettleLastTerrainQueueSize = snap.terrainChunkQueueSize;
        mChunkSettleLastQueueChangeAt    = now;
        mChunkSettleLastProgressAt       = now;
        mChunkSettleZeroStreak           = 0;
    }

    // The async culler can publish several queue updates after geometry builds finish.
    bool const awaitingInitialQueue =
        isMajorBoundary && snap.builtChunks > 0 && snap.chunkQueueSize == 0 && elapsed < 2500ms;
    bool const   queueQuiet        = now - mChunkSettleLastQueueChangeAt >= 650ms;
    size_t const inFlight          = snap.inFlight;
    auto const   pendingSyncWindow = isMajorBoundary ? 1500ms : 300ms;
    bool const   pendingSync       = snap.observerServerSyncPending && elapsed < pendingSyncWindow;
    if (inFlight == 0) {
        mChunkSettleBestInFlight   = std::numeric_limits<size_t>::max();
        mChunkSettleLastProgressAt = now;
        bool const idle = !madeProgress && !queueChanged && !pendingSync && !snap.cullPending && !awaitingInitialQueue
                       && (!isMajorBoundary || queueQuiet);
        mChunkSettleZeroStreak = idle ? mChunkSettleZeroStreak + 1 : 0;
    } else {
        mChunkSettleZeroStreak = 0;
        if (inFlight < mChunkSettleBestInFlight) {
            mChunkSettleBestInFlight   = inFlight;
            mChunkSettleLastProgressAt = now;
        }
    }

    uint32_t const requiredZeroStreak = isMajorBoundary ? 3u : 2u;
    uint32_t const maxPasses          = isMajorBoundary ? 600u : 80u;
    bool const     settled            = mChunkSettleZeroStreak >= requiredZeroStreak;
    bool const     hitCap             = mChunkSettlePasses >= maxPasses || elapsed >= maxTime;
    bool const     stalled = inFlight > 0 && !madeProgress && inFlight >= mChunkSettleBestInFlight
                          && now - mChunkSettleLastProgressAt >= 1500ms;
    if (settled || hitCap || stalled) {
        if (!settled) {
            ports::logDebug(
                "Offline render chunk settle ended before zero-streak (frame={}, passes={}, inFlight={}, "
                "pendingSync={}, elapsedMs={}, stalled={})",
                frame.ticket.frameIndex,
                mChunkSettlePasses,
                inFlight,
                pendingSync,
                std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(),
                stalled
            );
        }
        finish();
    }
    return true;
}

void OfflineRenderBoundary::restoreForcedSky() {
    if (!mSkyBeforeExport || !mPort.setSolidSky) {
        mSkyBeforeExport.reset();
        return;
    }
    mPort.setSolidSky(mSkyBeforeExport->first, mSkyBeforeExport->second);
    mSkyBeforeExport.reset();
}

void OfflineRenderBoundary::clearStep() {
    if (!mStep) return;
    if (mPort.clearClockSample) mPort.clearClockSample(mStep->token);
    mStep.reset();
}

void OfflineRenderBoundary::fault(OfflineRenderBoundaryError error, std::string message) {
    setExportChunkFadeSkip(false);
    setOfflineRenderActivityActive(false);
    clearStep();
    mReplayTickToken.reset();
    if (mTickGateOpen) {
        if (mPort.endTickGate) mPort.endTickGate();
        mTickGateOpen = false;
    }
    mReplay.endExportTimeline();
    if (auto* const frameCapture = capture()) frameCapture->closeExportCapture();
    if (mExecutor) mExecutor->close();
    if (mKeyframes) mKeyframes->reset();
    mPendingFrame.reset();
    mCompletedFrameTicket.reset();
    mWarmupFramesRemaining         = 0;
    mWarmupStableFrames            = 0;
    mRenderWaitStartedAt           = {};
    mRenderWaitLastLoggedAt        = {};
    mReplayTickRequestedAt         = {};
    mWarmupStartedAt               = {};
    mWarmupLastLoggedAt            = {};
    mTickGateSuspendedForDimension = false;
    mTimelapse                     = false;
    mPendingCutHandled             = false;
    mExportTimeOfDayTrack          = {};
    mExportWeatherTrack            = {};
    mExportDaytimeOverrideEnabled  = false;
    mExportDaytimeOverrideTicks    = 6000;
    mExportWeatherOverride         = state::editing::model::WeatherOverride::Recorded;
    mExportSkyMode                 = state::editing::model::SkyMode::Vanilla;
    restoreForcedSky();
    mExportVisibility = {};
    mExportVisibilityDiff.invalidate();
    mState                         = OfflineRenderBoundaryState::Faulted;
    mError                         = error;
    mMessage                       = std::move(message);
}

void OfflineRenderBoundary::applyExportWorldEnv(double replayTick, std::optional<float> partialTick) {
    auto timeOverride = keyframe::evaluateTimeOfDayAt(mExportTimeOfDayTrack, replayTick);
    if (!timeOverride && mExportDaytimeOverrideEnabled) {
        timeOverride = static_cast<double>(state::editing::model::clampTimeOfDayTicks(mExportDaytimeOverrideTicks));
    }
    mReplay.setTimeOfDayOverride(timeOverride);
    auto const weatherOverride =
        keyframe::evaluateWeatherAt(mExportWeatherTrack, replayTick).value_or(mExportWeatherOverride);
    mReplay.setWeatherOverride(static_cast<core::replay::ReplayWeatherMode>(static_cast<uint8_t>(weatherOverride)));
    if (mPort.setSolidSky) {
        mPort.setSolidSky(
            mExportSkyMode == state::editing::model::SkyMode::Solid,
            static_cast<uint32_t>(mExportSkyColor)
        );
    }
    mReplay.enforceReplayWorldTime(partialTick);
    // Player keys resolve once the player has been seen, so retry when the player list grows.
    size_t const subjectGeneration = mExportVisibility.hiddenEntities.empty() ? 0 : mReplay.replayPlayers().size();
    if (auto update =
            mExportVisibilityDiff.computeUpdate(mExportVisibility, subjectGeneration, [this](std::string_view key) {
                return mReplay.resolveReplaySubjectRawId(std::string(key));
            })) {
        if (mPort.pushEntityVisibility) mPort.pushEntityVisibility(std::move(*update));
    }
}

} // namespace playback::exporting
