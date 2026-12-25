#include "OfflineRenderBoundary.h"

#include "EncoderCatalog.h"
#include "ExportActivity.h"
#include "FfmpegVideoWriter.h"
#include "TransparentBackground.h"
#include "playback/core/replay/ReplaySampleTime.h"
#include "playback/game/caps/CameraPresentationCap.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/keyframe/FreezeTimelineEvaluator.h"
#include "playback/keyframe/TimeOfDayTimelineEvaluator.h"
#include "playback/keyframe/TimelapseTimelineEvaluator.h"
#include "playback/keyframe/WeatherTimelineEvaluator.h"
#include "playback/utils/Log.h"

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

} // namespace

OfflineRenderBoundary::OfflineRenderBoundary(game::Context& context, core::replay::Replayer& replayer)
: OfflineRenderBoundary(game::host(context), replayer) {}

OfflineRenderBoundary::OfflineRenderBoundary(game::IPlatformHost& host, core::replay::Replayer& replayer)
: mHost(host),
  mReplay(replayer),
  mKeyframes(&replayer) {}
OfflineRenderBoundary::~OfflineRenderBoundary() { close(); }

std::chrono::steady_clock::time_point OfflineRenderBoundary::now() const {
    using std::chrono::steady_clock;
    return steady_clock::time_point{
        std::chrono::duration_cast<steady_clock::duration>(std::chrono::nanoseconds{mHost.system().steadyNowNs()})
    };
}

game::Status OfflineRenderBoundary::beginBinding() {
    auto receipts = std::make_shared<Receipts>();
    mGuard        = mHost.clientSession().sessionState().guard;
    auto result   = mHost.render().beginOfflineRender(mGuard, mSettings);
    if (game::isOk(result)) {
        mReceipts     = std::move(receipts);
        mRenderStatus = {true, false, false, mWidth, mHeight, {}};
        mChunks.reset();
        mSnapFade = true;
    }
    return result;
}

game::Status OfflineRenderBoundary::endBinding() {
    if (!mRenderStatus.open) return game::okStatus();
    auto result = mHost.render().endOfflineRender();
    if (game::isOk(result)) {
        mRenderStatus.open = false;
        mReceipts.reset();
        mStep.reset();
        mArmedCapture.reset();
        mSceneReady = mStepTimeSpent = false;
        mMissedAt.reset();
        mRetries             = 0;
        mRenderWaitStartedAt = {};
    }
    return result;
}

bool OfflineRenderBoundary::beforeTick(game::TickSample const& sample, int before) {
    if (!mGate.isActive()) return true;
    if (sample.guard != mGuard || !mReplayTickToken || sample.offlineTick != mReplayTickToken->id) return false;
    if (mGate.claim(now()).token != sample.offlineTick) return false;
    mTickBefore = before;
    return true;
}

void OfflineRenderBoundary::afterTick(game::TickSample const& sample, int after) {
    if (sample.guard == mGuard && sample.offlineTick && mGate.complete(*sample.offlineTick, mTickBefore, after)) {
        if (auto result = mReplay.setOfflineGate(true, std::nullopt); !game::isOk(result))
            fault(OfflineRenderBoundaryError::TickUnavailable, game::errorOf(result)->reason);
    }
}

game::Status OfflineRenderBoundary::releaseGate() {
    if (!mGate.isActive() && !mReleaseGatePending) return game::okStatus();
    mGate.end();
    mReplayTickToken.reset();
    auto result         = mReplay.setOfflineGate(false, std::nullopt);
    mReleaseGatePending = !game::isOk(result);
    return result;
}

bool OfflineRenderBoundary::open(
    uint32_t                                     capacity,
    ExportSettings const&                        settings,
    state::editing::model::EditorStateExt const& project,
    std::optional<std::string>                   cameraFallback
) {
    close();
    if (mClosing) return false;
    auto const bits    = mHost.clientSession().capabilityBits();
    auto       surface = mHost.render().surfaceMetrics();
    auto       reject  = [this](std::string reason) {
        fault(OfflineRenderBoundaryError::CaptureUnavailable, std::move(reason));
        return false;
    };
    if (!bits.has(game::CapBit::OfflineRender) || !bits.has(game::CapBit::ExportClock)
        || !bits.has(game::CapBit::FrameCapture))
        return reject("Offline rendering, clock or capture unavailable");
    if (auto error = game::errorOf(surface)) return reject(error->reason);
    auto const metrics = std::get<game::SurfaceMetrics>(surface);
    if (!metrics.width || !metrics.height || !capacity || (settings.resolutionX == 0) != (settings.resolutionY == 0))
        return reject("Invalid export surface or capacity");
    if (settings.format != exportFormatForContainer(settings.container)
        || (settings.format == ExportFormat::Mp4Video && !FfmpegVideoWriter::isAvailable()))
        return reject("Export format unavailable");
    mWidth  = settings.resolutionX ? settings.resolutionX : metrics.width;
    mHeight = settings.resolutionY ? settings.resolutionY : metrics.height;
    if ((!settings.resolutionX && settings.ssaa != 1) || settings.ssaa > MaxExportSsaa
        || !supersampleFits(mWidth, mHeight, settings.ssaa))
        return reject("Unsupported offline render size");
    mSettings     = {settings.resolutionX, settings.resolutionY, capacity, settings.ssaa, true, true};
    mExtraRenders = settings.extraRenders;
    mHideHud      = settings.hideHud;
    if (auto result = beginBinding(); !game::isOk(result)) return reject(game::errorOf(result)->reason);
    mKeyframes.configure(project, std::move(cameraFallback));
    std::optional<uint32_t> alphaKey;
    if (settings.transparentBackground && supportsAlpha(settings.container, settings.videoCodec)) {
        alphaKey = transparentKeyColor(
            project.skyMode == state::editing::model::SkyMode::Solid,
            static_cast<uint32_t>(project.skyColor)
        );
    }
    mAlphaKey = alphaKey;
    mRetry.reset();
    mMaximumReplayTick        = std::max<int64_t>(0, settings.endTick);
    auto const maximumIntTick = std::min<int64_t>(mMaximumReplayTick, std::numeric_limits<int>::max());
    auto const startTick      = std::clamp<int64_t>(settings.startTick, 0, maximumIntTick);
    core::replay::ReplaySampleTime const startTime{startTick, 1};
    auto const cameraSample = keyframe::sampleCameraTimeline(keyframe::CameraTimelineSource::Export, startTime);
    std::optional<keyframe::CameraRenderState> cameraViewpoint;
    auto                                       camera = mHost.camera().readRenderedCamera(mGuard);
    if (auto rendered = std::get_if<game::RenderedCamera>(&camera); rendered && rendered->pose.valid) {
        auto const& pose = rendered->pose;
        cameraViewpoint  = keyframe::CameraRenderState{
            static_cast<float>(pose.position.x),
            static_cast<float>(pose.position.y),
            static_cast<float>(pose.position.z),
            pose.yaw,
            pose.pitch,
            pose.roll,
            pose.fov
        };
    }
    if (!cameraViewpoint) cameraViewpoint = mReplay.currentCameraViewpoint();
    if (cameraSample) cameraViewpoint = cameraSample->state;
    mReplay.setExportCameraViewpoint(cameraViewpoint);
    if (!cameraSample && cameraViewpoint) {
        log::debug(mHost.context(), "Export camera timeline has no sample at the start tick; using the observer viewpoint");
    }
    bool const keyframeTimelapse = keyframe::hasActiveTimelapseTrack(project);
    if (!mReplay.beginExportTimeline(static_cast<int>([&]() -> int64_t {
            if ((!settings.timelapse || keyframeTimelapse) && keyframe::hasActiveFreezeTrack(project)) {
                auto const freezeEval =
                    keyframe::evaluateFreezeAt(project.freezeTrack, static_cast<long double>(startTick));
                if (freezeEval.frozen) {
                    auto const cNum = static_cast<int64_t>(std::llround(freezeEval.clientTick * 1'000'000.0L));
                    if (auto const cTime =
                            core::replay::ReplaySampleTime::fromRational(std::max<int64_t>(0, cNum), 1'000'000)) {
                        return std::clamp<int64_t>(cTime->requiredAppliedTick(), 0, maximumIntTick);
                    }
                }
            }
            return startTick;
        }()))) {
        mReplay.endExportTimeline();
        return reject("Replay export timeline could not start");
    }
    mTimelineOpen = true;
    if (cameraSample) mReplay.setExportCompatCamera(cameraSample->mode, cameraSample->subject);
    else mReplay.setExportCompatCamera(state::editing::model::CameraKeyframeMode::Interpolated, std::nullopt);
    if (cameraViewpoint) mReplay.updateExportObserver(*cameraViewpoint);

    mTimelineInitialized          = false;
    mInitializationTickObserved   = false;
    mTimelapse                    = settings.timelapse || keyframeTimelapse;
    mPendingCutHandled            = false;
    mExportTimeOfDayTrack         = project.timeOfDayTrack;
    mExportWeatherTrack           = project.weatherTrack;
    mExportDaytimeOverrideEnabled = project.daytimeOverrideEnabled;
    mExportDaytimeOverrideTicks   = state::editing::model::clampTimeOfDayTicks(project.daytimeOverrideTicks);
    mExportWeatherOverride        = project.weatherOverride;
    mExportSkyMode                = project.skyMode;
    mExportSkyColor               = project.skyColor;
    if (alphaKey) {
        mExportSkyMode  = state::editing::model::SkyMode::Solid;
        mExportSkyColor = static_cast<int>(*alphaKey);
    }
    mExportVisibility = project.visibility;
    applyExportWorldEnv(static_cast<double>(startTick), 0.0f);
    mWarmupFrames          = settings.warmupFrames;
    mWarmupFramesRemaining = mWarmupFrames;
    mWarmupStableFrames    = 0;
    mExtraRendersDone      = 0;
    mExtraRendersComplete  = false;
    setExportChunkFadeSkip(true);
    snapExportChunkFade();
    mLastFrameProgressAt = mLastProgressLogAt = now();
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
    if (mClosing) {
        (void)pollClose();
        return;
    }
    if (mProfiledFrames != 0) {
        auto const   frames        = mProfiledFrames;
        double const prepareMs     = static_cast<double>(mPrepareMicros) / 1000.0;
        double const chunkSettleMs = static_cast<double>(mChunkSettleMicros) / 1000.0;
        double const extraRenderMs = static_cast<double>(mExtraRenderMicros) / 1000.0;
        double const captureMs     = static_cast<double>(mCaptureMicros) / 1000.0;
        log::debug(
            mHost.context(),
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
    mLastFrameProgressAt = mLastProgressLogAt = {};
    mExtraRendersStartedAt  = {};
    mExtraRendersEndedAt    = {};
    setExportChunkFadeSkip(false);
    setOfflineRenderActivityActive(false);
    mClosing = true;
    (void)pollClose();
    mPendingFrame.reset();
    mLastSubmittedFrame.reset();
    mCompletedFrameTicket.reset();
    mMaximumReplayTick             = 0;
    mWarmupFramesRemaining         = 0;
    mWarmupStableFrames            = 0;
    mRenderWaitStartedAt           = {};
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
    mExportVisibility              = {};
    mState                         = OfflineRenderBoundaryState::Closed;
    mError                         = OfflineRenderBoundaryError::None;
    mMessage.clear();
}


game::Status OfflineRenderBoundary::pollClose() {
    if (!mClosing) return game::okStatus();
    auto gate    = releaseGate();
    auto binding = endBinding();
    if (!game::isOk(gate)) return gate;
    if (!game::isOk(binding)) return binding;
    mKeyframes.reset();
    // Replayer owns the presentation snapshot and restores it on the live guard.
    if (std::exchange(mTimelineOpen, false)) mReplay.endExportTimeline();
    mClosing = false;
    return game::okStatus();
}

void OfflineRenderBoundary::cancel() {
    close();
    mState = OfflineRenderBoundaryState::Cancelled;
}

void OfflineRenderBoundary::fault(OfflineRenderBoundaryError error, std::string message) {
    close();
    mState   = OfflineRenderBoundaryState::Faulted;
    mError   = error;
    mMessage = std::move(message);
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
    if (frame.replayTickDenominator <= 0 || frame.clientTickDenominator <= 0 || frame.ticket.ptsDenominator <= 0) {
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
        mLastFrameProgressAt = mLastProgressLogAt = now();
        mLastWaitReason = OfflineRenderWaitReason::None;
        if (mFrameStartedAt != std::chrono::steady_clock::time_point{}) {
            auto const now = mLastFrameProgressAt;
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
            mPrepareMicros     += prepareAndSettleMicros > settleMicros ? prepareAndSettleMicros - settleMicros : 0;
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
        mPendingFrame         = frame;
        mPendingCutHandled    = false;
        mFrameTimeSpent       = false;
        mExtraRendersDone     = 0;
        mExtraRendersComplete = false;
        resetChunkSettleState();
        mFrameStartedAt        = now();
        mExtraRendersStartedAt = {};
        mExtraRendersEndedAt   = {};
        // Only the first frame and the first one of a new dimension have a warm-up to run.
        mState = !mTimelineInitialized ? OfflineRenderBoundaryState::InitializingReplay
               : warmupComplete()      ? OfflineRenderBoundaryState::PreparingReplay
                                       : OfflineRenderBoundaryState::WarmingUp;
    }

    if (mTimelineInitialized && !mPendingCutHandled) {
        mPendingCutHandled      = true;
        int const  nextTick     = targetTick(*mPendingFrame);
        int const  applied      = mReplay.appliedTick();
        bool const hardCut      = mPendingFrame->hardCut;
        bool const unfreezeJump = mLastSubmittedFrame && isClientTimeLagged(*mLastSubmittedFrame)
                               && !isClientTimeLagged(*mPendingFrame) && nextTick - applied > 1;
        bool const needSeek = hardCut || nextTick < applied || (mTimelapse && nextTick - applied > 1) || unfreezeJump;
        if (needSeek) {
            mKeyframes.resetSubjectPresentation();
            if (!mReplay.beginExportCutSeek(nextTick, hardCut || nextTick < applied)) {
                fault(
                    OfflineRenderBoundaryError::ReplayUnavailable,
                    "The replay could not seek to the next export segment"
                );
                return OfflineRenderStepResult::Failed;
            }
            mTimelineInitialized        = false;
            mInitializationTickObserved = false;

            if (hardCut) {
                mWarmupFramesRemaining = mWarmupFrames;
                mWarmupStableFrames    = 0;
                mWarmupStartedAt       = {};
                mWarmupLastLoggedAt    = {};
            }
            mState = OfflineRenderBoundaryState::InitializingReplay;
        }
    }

    if (!mTickGateSuspendedForDimension
        && (mReplay.isDimensionTransitionPending() || mHost.clientSession().sessionState().guard != mGuard)) {
        mState = mTimelineInitialized ? OfflineRenderBoundaryState::PreparingReplay
                                      : OfflineRenderBoundaryState::InitializingReplay;
        resetChunkSettleState();
        mExtraRendersDone     = 0;
        mExtraRendersComplete = false;
        mReplayTickToken.reset();
        mReplayTickRequestedAt         = {};
        mTickGateSuspendedForDimension = true;
        mRenderStatus.uiStable         = false;
        mDimensionRebound              = false;
        // The new dimension starts from a cold renderer, so it is owed the whole warm-up again.
        mWarmupFramesRemaining = mWarmupFrames;
        mWarmupStableFrames    = 0;
        mWarmupStartedAt       = {};
        mWarmupLastLoggedAt    = {};
        mLastSettledChunk.reset();
        mInitialChunkSettleDone = false;
        setOfflineRenderActivityActive(false);
        log::debug(
            mHost.context(),
            "Offline replay tick gate suspended for a native dimension transition at replay tick {}",
            mReplay.appliedTick()
        );
    }
    if (mTickGateSuspendedForDimension && !mRenderStatus.uiStable) {
        if (mWarmupStartedAt == std::chrono::steady_clock::time_point{}) mWarmupStartedAt = now();
        if (now() - mWarmupStartedAt > WarmupSceneTimeout) {
            fault(OfflineRenderBoundaryError::ReplayUnavailable, "Dimension did not become ready for export");
            return OfflineRenderStepResult::Failed;
        }
        if (!mDimensionRebound) {
            auto        gate    = releaseGate();
            auto        binding = endBinding();
            auto const& result  = !game::isOk(gate) ? gate : binding;
            if (auto error = game::errorOf(result)) {
                if (error->code == game::ErrorCode::Busy) return waiting(OfflineRenderWaitReason::DimensionTransition);
                fault(OfflineRenderBoundaryError::ReplayUnavailable, error->reason);
                return OfflineRenderStepResult::Failed;
            }
            if (mReplay.isDimensionTransitionPending() || !mHost.clientSession().sessionState().worldReady)
                return waiting(OfflineRenderWaitReason::DimensionTransition);
            if (auto result = beginBinding(); !game::isOk(result)) {
                if (game::errorOf(result)->code == game::ErrorCode::Busy)
                    return waiting(OfflineRenderWaitReason::DimensionTransition);
                fault(OfflineRenderBoundaryError::CaptureUnavailable, game::errorOf(result)->reason);
                return OfflineRenderStepResult::Failed;
            }
            mDimensionRebound = true;
        }
        updateExportCamera(*mPendingFrame);
        if (render(*mPendingFrame, game::RenderPass::Warmup) == Step::Failed) return OfflineRenderStepResult::Failed;
        return waiting(OfflineRenderWaitReason::UiStable);
    }

    if (!mGate.isActive()
        && (mState == OfflineRenderBoundaryState::InitializingReplay
            || mState == OfflineRenderBoundaryState::PreparingReplay)) {
        prepareExportObserver(*mPendingFrame);
        switch (mReplay.prepareExportTick(targetTick(*mPendingFrame))) {
        case core::replay::ReplayExportTickState::Unavailable:
            fault(OfflineRenderBoundaryError::ReplayUnavailable, "The replay became unavailable during export");
            return OfflineRenderStepResult::Failed;
        case core::replay::ReplayExportTickState::Invalid:
            fault(
                OfflineRenderBoundaryError::InvalidFrame,
                "The export frame moved backwards or changed its initialization tick"
            );
            return OfflineRenderStepResult::Failed;
        case core::replay::ReplayExportTickState::Failed:
            fault(OfflineRenderBoundaryError::ReplayFailed, "The replay failed while preparing an export frame");
            return OfflineRenderStepResult::Failed;
        case core::replay::ReplayExportTickState::Waiting:
            return waiting(OfflineRenderWaitReason::ReplayPreparation);
        case core::replay::ReplayExportTickState::Ready:
            break;
        }
        if (mTickGateSuspendedForDimension) {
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
        }

        if (!mGate.begin() || !game::isOk(mReplay.setOfflineGate(true, std::nullopt))) {
            fault(OfflineRenderBoundaryError::TickUnavailable, "The offline replay tick gate is unavailable");
            return OfflineRenderStepResult::Failed;
        }
        if (mTickGateSuspendedForDimension) {
            log::debug(
                mHost.context(),
                "Offline replay tick gate resumed after the native dimension transition at replay tick {}",
                mReplay.appliedTick()
            );
            mTickGateSuspendedForDimension = false;
        }
        setOfflineRenderActivityActive(true);
        mState = OfflineRenderBoundaryState::PreparingReplay;
    }

    if (mState == OfflineRenderBoundaryState::InitializingReplay
        || mState == OfflineRenderBoundaryState::PreparingReplay) {
        if (mReplayTickToken) {
            if (!mGate.wasCompleted(*mReplayTickToken)) {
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

            auto const completion = mGate.completion(*mReplayTickToken);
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
            core::runtime::OfflineReplayTickToken token;
            auto const                            requested = mGate.request(token, now());
            switch (requested) {
            case core::runtime::OfflineReplayTickRequestResult::Requested:
                mReplayTickToken = token;
                if (auto result = mReplay.setOfflineGate(true, token.id); !game::isOk(result)) {
                    fault(OfflineRenderBoundaryError::TickUnavailable, game::errorOf(result)->reason);
                    return OfflineRenderStepResult::Failed;
                }
                mReplayTickRequestedAt = now();
                return waiting(OfflineRenderWaitReason::NativeTick);
            case core::runtime::OfflineReplayTickRequestResult::Unavailable:
                fault(OfflineRenderBoundaryError::TickUnavailable, "The offline replay tick gate is unavailable");
                return OfflineRenderStepResult::Failed;
            case core::runtime::OfflineReplayTickRequestResult::Busy:
                fault(OfflineRenderBoundaryError::TickUnavailable, "The offline replay tick gate is already in use");
                return OfflineRenderStepResult::Failed;
            }
            return waiting(OfflineRenderWaitReason::NativeTick);
        };

        prepareExportObserver(*mPendingFrame);
        switch (mReplay.prepareExportTick(targetTick(*mPendingFrame))) {
        case core::replay::ReplayExportTickState::Unavailable:
            fault(OfflineRenderBoundaryError::ReplayUnavailable, "The replay became unavailable during export");
            return OfflineRenderStepResult::Failed;
        case core::replay::ReplayExportTickState::Invalid:
            fault(
                OfflineRenderBoundaryError::InvalidFrame,
                "The export frame moved backwards or changed its initialization tick"
            );
            return OfflineRenderStepResult::Failed;
        case core::replay::ReplayExportTickState::Failed:
            fault(OfflineRenderBoundaryError::ReplayFailed, "The replay failed while preparing an export frame");
            return OfflineRenderStepResult::Failed;
        case core::replay::ReplayExportTickState::Waiting:
            return requestReplayTick();
        case core::replay::ReplayExportTickState::Ready:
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

            mState = OfflineRenderBoundaryState::WarmingUp;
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

        mState = OfflineRenderBoundaryState::AwaitingDownload;
    }
    if (mState == OfflineRenderBoundaryState::WarmingUp) return advanceWarmup(*mPendingFrame);
    if (!mSceneReady) {
        auto result = render(*mPendingFrame, game::RenderPass::Capture);
        if (result == Step::Failed) return OfflineRenderStepResult::Failed;
        if (result == Step::Pending)
            return mArmedCapture
                     ? waiting(OfflineRenderWaitReason::CpuSample)
                     : waiting(OfflineRenderWaitReason::CaptureCapacity, OfflineRenderStepResult::Backpressured);
        mSceneReady          = true;
        mRenderWaitStartedAt = now();
        ++mCaptureWaits;
    } else if (now() - mRenderWaitStartedAt > RenderWaitTimeout) {
        fault(OfflineRenderBoundaryError::CaptureFailed, "Export capture receipt timed out");
        return OfflineRenderStepResult::Failed;
    }
    return waiting(OfflineRenderWaitReason::CapturePending);
}

bool OfflineRenderBoundary::beginDrain() {
    if (mState != OfflineRenderBoundaryState::Ready || mPendingFrame || mCompletedFrameTicket) return false;
    mState = OfflineRenderBoundaryState::Draining;
    return true;
}

bool OfflineRenderBoundary::isDrained() {
    if (mState != OfflineRenderBoundaryState::Draining) return false;
    return !mStep && !mArmedCapture && !mPendingFrame;
}

std::optional<visuals::CapturedFrame> OfflineRenderBoundary::finishDownload() {
    if (!mArmedCapture || !mPendingFrame || !mReceipts || mClosing) return std::nullopt;
    std::optional<game::FrameCaptureReceipt> receipt;
    {
        std::lock_guard lock(mReceipts->mutex);
        if (!mReceipts->capture) {
            if (mSceneReady) ++mCaptureWaitsMissed;
            return std::nullopt;
        }
        if (!mSceneReady && mReceipts->capture->error.code == game::ErrorCode::None) return std::nullopt;
        receipt = std::exchange(mReceipts->capture, std::nullopt);
    }
    auto&                r = *receipt;
    visuals::FrameTicket ticket{r.frameIndex, r.ptsNumerator, r.ptsDenominator};
    if (r.error.code != game::ErrorCode::None || r.ticket != *mArmedCapture || r.ptsDenominator <= 0
        || !ticketsEqual(ticket, mPendingFrame->ticket) || r.width != mWidth || r.height != mHeight
        || !supersampleFits(r.width, r.height, 1) || r.rgbaBytes.size() != size_t{r.width} * r.height * 4
        || r.alphaKeyed != mAlphaKey.has_value()) {
        fault(
            OfflineRenderBoundaryError::CaptureFailed,
            r.error.reason.empty() ? "Invalid export capture receipt" : r.error.reason
        );
        return std::nullopt;
    }
    visuals::CapturedFrame frame{};
    frame.ticket      = ticket;
    frame.width       = r.width;
    frame.height      = r.height;
    frame.rowPitch    = r.width * 4;
    frame.pixelFormat = visuals::FramePixelFormat::Rgba8;
    frame.colorSpace  = visuals::FrameColorSpace::SdrSrgb;
    frame.alphaKey    = mAlphaKey;
    frame.alphaKeyed  = r.alphaKeyed;
    frame.pixels      = std::move(r.rgbaBytes);
    mArmedCapture.reset();
    mRenderWaitStartedAt  = {};
    mSceneReady           = false;
    mLastSubmittedFrame   = std::exchange(mPendingFrame, std::nullopt);
    mCompletedFrameTicket = ticket;
    mState                = OfflineRenderBoundaryState::Ready;
    return frame;
}

OfflineRenderBoundaryStatus OfflineRenderBoundary::status() {
    OfflineRenderBoundaryStatus
        result{mState, mError, mMessage, {}, mRenderStatus, mWarmupFramesRemaining, mWarmupStableFrames};
    result.executor.message = mMessage;
    auto& capture           = result.capture;
    capture.message         = mMessage;
    if (mState == OfflineRenderBoundaryState::Faulted) capture.state = visuals::FrameTapState::Faulted;
    else if (mState == OfflineRenderBoundaryState::Cancelled) capture.state = visuals::FrameTapState::Cancelled;
    else if (mRenderStatus.open) capture.state = visuals::FrameTapState::Active;
    if (mReceipts) {
        std::lock_guard lock(mReceipts->mutex);
        capture.bufferedFrames = mReceipts->capture.has_value();
        capture.armed          = mArmedCapture && !mSceneReady && !capture.bufferedFrames;
        capture.inFlightFrames = mSceneReady && !capture.bufferedFrames;
    }
    return result;
}

int OfflineRenderBoundary::targetTick(ExportFramePlan const& frame) const {
    auto const sample =
        core::replay::ReplaySampleTime::fromRational(frame.clientTickNumerator, frame.clientTickDenominator);
    if (!sample) return 0;
    auto const clamped = std::clamp<int64_t>(sample->requiredAppliedTick(), 0, mMaximumReplayTick);
    return clamped > std::numeric_limits<int>::max() ? std::numeric_limits<int>::max() : static_cast<int>(clamped);
}

std::optional<game::RenderSample> OfflineRenderBoundary::clockSample(ExportFramePlan const& frame) const {
    auto const replayTime =
        core::replay::ReplaySampleTime::fromRational(frame.replayTickNumerator, frame.replayTickDenominator);
    auto const clientTime =
        core::replay::ReplaySampleTime::fromRational(frame.clientTickNumerator, frame.clientTickDenominator);
    if (!replayTime || !clientTime) return std::nullopt;

    long double const current = clientTime->value();
    if (current < 0.0L || current > static_cast<long double>(mMaximumReplayTick)) return std::nullopt;

    bool unfreezeJump = false;
    if (mLastSubmittedFrame && isClientTimeLagged(*mLastSubmittedFrame) && !isClientTimeLagged(frame)) {
        if (auto const lastClientTime = core::replay::ReplaySampleTime::fromRational(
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

    game::RenderSample sample{};
    sample.replayTime = *replayTime;
    sample.clientTime = *clientTime;
    sample.deltaTicks = static_cast<float>(delta);
    sample.wholeTicks = static_cast<int>(wholeTicks);
    sample.frameIndex = frame.ticket.frameIndex;
    return sample;
}

void OfflineRenderBoundary::prepareExportObserver(ExportFramePlan const& frame) {
    if (mReplay.isDimensionTransitionPending()) return;
    int const nextTick = targetTick(frame);
    if (mTimelineInitialized && mReplay.appliedTick() >= nextTick) return;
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

void OfflineRenderBoundary::updateExportCameraAt(
    core::replay::ReplaySampleTime const& time,
    bool                                  allowObserverFallback
) {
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
OfflineRenderBoundary::waiting(OfflineRenderWaitReason reason, OfflineRenderStepResult result) {
    mLastWaitReason = reason;
    constexpr auto interval = std::chrono::seconds{5};
    auto const     current  = now();
    if (current - mLastFrameProgressAt >= interval && current - mLastProgressLogAt >= interval) {
        mLastProgressLogAt = current;
        log::warn(
            mHost.context(),
            "Offline export stalled: state={} waitReason={} frameIndex={} targetTick={} appliedTick={} "
            "timelineInit={} gateActive={} warmupRem={} warmupStable={} chunkSettleDone={} sceneReady={} "
            "armedCapture={} stepActive={} observerPending={} settled={}",
            static_cast<int>(mState),
            static_cast<int>(reason),
            mPendingFrame ? static_cast<int64_t>(mPendingFrame->ticket.frameIndex) : -1,
            mPendingFrame ? targetTick(*mPendingFrame) : -1,
            mReplay.appliedTick(),
            mTimelineInitialized,
            mGate.isActive(),
            mWarmupFramesRemaining,
            mWarmupStableFrames,
            mChunkSettleComplete,
            mSceneReady,
            mArmedCapture.has_value(),
            mStep.has_value(),
            mReplay.observerSyncPending(),
            mReplay.isReadyForExport()
        );
    }
    return result;
}

OfflineRenderStepResult OfflineRenderBoundary::advanceWarmup(ExportFramePlan const& frame) {
    if (warmupComplete()) {
        mState = OfflineRenderBoundaryState::PreparingReplay;
        return waiting(OfflineRenderWaitReason::ReplayPreparation);
    }
    auto const warmupNow = now();
    if (mWarmupStartedAt == std::chrono::steady_clock::time_point{}) mWarmupStartedAt = warmupNow;
    auto step = render(frame, game::RenderPass::Warmup);
    if (step == Step::Pending) return waiting(OfflineRenderWaitReason::WarmupCpu);
    if (step == Step::Failed) return OfflineRenderStepResult::Failed;
    auto const& executor = mRenderStatus;
    if (mWarmupFramesRemaining != 0) --mWarmupFramesRemaining;
    bool const stableFrame = executor.uiStable;
    mWarmupStableFrames    = stableFrame ? mWarmupStableFrames + 1 : 0;

    auto const now = this->now();
    if (!stableFrame
        && (mWarmupLastLoggedAt == std::chrono::steady_clock::time_point{}
            || now - mWarmupLastLoggedAt >= RenderWaitLogInterval)) {
        auto const elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - mWarmupStartedAt);
        log::warn(
            mHost.context(),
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

OfflineRenderBoundary::Step OfflineRenderBoundary::render(ExportFramePlan const& frame, game::RenderPass pass) {
    auto const  time   = now();
    auto const& ticket = frame.ticket;
    auto        failed = [this](std::string reason) {
        fault(OfflineRenderBoundaryError::CaptureFailed, std::move(reason));
        return Step::Failed;
    };
    auto admission = [&](game::Error const& error) {
        return error.code == game::ErrorCode::Busy ? Step::Pending : failed(error.reason);
    };
    if (mRenderWaitStartedAt == std::chrono::steady_clock::time_point{}) mRenderWaitStartedAt = time;
    if (mRetries && time - mRetryStartedAt >= OfflineRenderRetryPolicy::kMaxSceneRetryDuration)
        return failed("Offline render scene retry limit reached");
    if (time - mRenderWaitStartedAt > RenderWaitTimeout) return failed("Offline render step timed out");

    if (mStep) {
        std::optional<game::RenderReceipt> receipt;
        {
            std::lock_guard lock(mReceipts->mutex);
            receipt = std::exchange(mReceipts->render, std::nullopt);
        }
        if (!receipt) return Step::Pending;
        auto const& r = *receipt;
        if (r.ticket != *mStep || r.frameIndex != ticket.frameIndex) return failed("Mismatched offline render receipt");
        if (r.error.code != game::ErrorCode::None) return failed(r.error.reason);
        mStep.reset();
        mRenderStatus.renderWidth        = r.surface.width;
        mRenderStatus.renderHeight       = r.surface.height;
        mRenderStatus.renderSizeChanged  = r.renderSizeChanged;
        mRenderStatus.uiStable           = r.uiStable && r.sceneSubmitted;
        mChunks                          = r.chunks;
        mStepTimeSpent                  |= r.clockApplied;
        if (pass != game::RenderPass::Warmup) mFrameTimeSpent |= r.clockApplied;
        if (r.sceneSubmitted) {
            if (!mStepTimeSpent) {
                fault(OfflineRenderBoundaryError::ClockUnavailable, "Offline scene did not apply its clock");
                return Step::Failed;
            }
            mRetry.recordSceneLatency(time - mSubmittedAt);
            mRetry.noteCompletedFrameRetries(ticket.frameIndex, mRetries, time - mRetryStartedAt);
            mRetries             = 0;
            mStepTimeSpent       = false;
            mSnapFade            = false;
            mRenderWaitStartedAt = {};
            return Step::Complete;
        }
        mMissedAt = time;
    }
    if (mMissedAt) {
        if (!mRetry.evaluateAndRecordRetry(time, *mMissedAt, mRetryStartedAt, mRetries, true, 0).shouldRetry)
            return Step::Pending;
        mMissedAt.reset();
        mRenderWaitStartedAt = time;
    }

    auto sample = clockSample(frame);
    if (!sample) return failed("Invalid offline render time");
    sample->pass          = pass;
    sample->skipChunkFade = mSkipFade;
    sample->snapChunkFade = mSnapFade;
    sample->forceFinishDimensionLoading =
        mTickGateSuspendedForDimension && time - mWarmupStartedAt > ForcedLoadingDelay;
    if (pass == game::RenderPass::Warmup) {
        sample->deltaTicks = mStepTimeSpent ? 0.f : WarmupStepTicks;
        sample->wholeTicks = 0;
    } else if (mFrameTimeSpent) {
        sample->deltaTicks = 0.f;
        sample->wholeTicks = 0;
    }
    applyExportWorldEnv(static_cast<double>(sample->replayTime.value()), sample->clientTime.partialTick());
    if (pass == game::RenderPass::Capture) {
        // Snapshot injection or a cut can replace the binding after the initial observer move.
        // Rebind against the settled roster before arming this frame, including on capture retries.
        auto const viewpoint = mReplay.exportCameraViewpoint();
        if (!viewpoint || !mReplay.updateExportObserver(*viewpoint))
            return failed("Could not apply the export camera and subject before capture");
    }
    auto presentation                = mReplay.presentation();
    presentation.visibility.hideHud |= mHideHud;
    if (auto result = mReplay.present(mGuard, presentation); !game::isOk(result))
        return admission(*game::errorOf(result));
    mReplay.publishCompatSnapshot();

    if (pass == game::RenderPass::Capture) {
        if (!mArmedCapture) {
            game::FrameCaptureRequest request{
                game::CapturePurpose::Export,
                mWidth,
                mHeight,
                ticket.frameIndex,
                ticket.ptsNumerator,
                ticket.ptsDenominator,
                mAlphaKey
            };
            auto capture = mHost.render().requestFrameCapture(
                mGuard,
                request,
                [queue = mReceipts](game::FrameCaptureReceipt result) {
                    std::lock_guard lock(queue->mutex);
                    queue->capture = std::move(result);
                }
            );
            if (auto error = game::errorOf(capture)) return admission(*error);
            mArmedCapture = std::get<game::Ticket>(capture);
        }
        sample->capture = mArmedCapture;
    }
    auto submitted =
        mHost.render().renderSample(mGuard, *sample, [queue = mReceipts](game::RenderReceipt result) {
            std::lock_guard lock(queue->mutex);
            queue->render = std::move(result);
        });
    if (auto error = game::errorOf(submitted)) return admission(*error);
    mStep        = std::get<game::Ticket>(submitted);
    mSubmittedAt = time;
    return Step::Pending;
}

bool OfflineRenderBoundary::advanceExtraRenders(ExportFramePlan const& frame) {
    if (mExtraRendersStartedAt == std::chrono::steady_clock::time_point{}) mExtraRendersStartedAt = now();
    if (mExtraRendersDone < mExtraRenders) {
        auto step = render(frame, game::RenderPass::ExtraRender);
        if (step == Step::Failed) return false;
        if (step == Step::Pending) return true;
        ++mExtraRendersDone;
        ++mExtraRenderPasses;
    }
    if (mExtraRendersDone == mExtraRenders) {
        mExtraRendersComplete = true;
        mExtraRendersEndedAt  = now();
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
    mSkipFade               = enabled;
}
void OfflineRenderBoundary::snapExportChunkFade() { mSnapFade = true; }

std::optional<std::pair<int, int>> OfflineRenderBoundary::currentExportChunk() const {
    auto const vp = mReplay.exportCameraViewpoint();
    if (!vp) return std::nullopt;
    return std::pair<int, int>{
        static_cast<int>(std::floor(vp->x / 16.0)),
        static_cast<int>(std::floor(vp->z / 16.0)),
    };
}

bool OfflineRenderBoundary::advanceChunkSettle(ExportFramePlan const& frame) {
    using std::chrono::milliseconds;
    if (!mChunks && !mReplay.observerSyncPending() && !mChunkSettleStartedAt) {
        mChunkSettleComplete = true;
        return true;
    }
    auto const now             = this->now();
    auto const curChunk        = currentExportChunk();
    bool const isMajorBoundary = !mInitialChunkSettleDone || frame.ticket.frameIndex == 0 || frame.hardCut;
    auto const sampleSettle    = [this] { return mChunks.value_or(game::ChunkSettleSample{}); };
    auto const progressCount   = [&] { return sampleSettle().progressCounter; };

    if (!mChunkSettleStartedAt) {
        bool const chunkChanged = curChunk && mLastSettledChunk != curChunk;
        auto const snap         = sampleSettle();
        bool const forceCheck   = isMajorBoundary || chunkChanged || mReplay.observerSyncPending();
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

    auto step = render(frame, game::RenderPass::Settle);
    if (step == Step::Failed) return false;
    if (step == Step::Pending) return true;
    auto const maxTime = milliseconds{isMajorBoundary ? 20000 : 4000};
    auto const elapsed = now - *mChunkSettleStartedAt;
    auto const finish  = [&] {
        if (curChunk) mLastSettledChunk = curChunk;
        mInitialChunkSettleDone = true;
        mChunkSettleEndedAt     = now;
        mChunkSettleComplete    = true;
    };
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
        isMajorBoundary && snap.builtChunks > 0 && snap.chunkQueueSize == 0 && elapsed < milliseconds{2500};
    bool const   queueQuiet        = now - mChunkSettleLastQueueChangeAt >= milliseconds{650};
    size_t const inFlight          = snap.inFlight;
    auto const   pendingSyncWindow = milliseconds{isMajorBoundary ? 1500 : 300};
    bool const   pendingSync       = mReplay.observerSyncPending() && elapsed < pendingSyncWindow;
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
    bool const     stalled            = inFlight > 0 && !madeProgress && inFlight >= mChunkSettleBestInFlight
                      && now - mChunkSettleLastProgressAt >= milliseconds{1500};
    if (settled || hitCap || stalled) {
        if (!settled) {
            log::debug(
                mHost.context(),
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

void OfflineRenderBoundary::applyExportWorldEnv(double replayTick, std::optional<float> partialTick) {
    auto timeOverride = keyframe::evaluateTimeOfDayAt(mExportTimeOfDayTrack, replayTick);
    if (!timeOverride && mExportDaytimeOverrideEnabled) {
        timeOverride = static_cast<double>(state::editing::model::clampTimeOfDayTicks(mExportDaytimeOverrideTicks));
    }
    mReplay.setTimeOfDayOverride(timeOverride);
    auto const weatherOverride =
        keyframe::evaluateWeatherAt(mExportWeatherTrack, replayTick).value_or(mExportWeatherOverride);
    mReplay.setWeatherOverride(static_cast<core::replay::ReplayWeatherMode>(static_cast<uint8_t>(weatherOverride)));
    mReplay.setSolidSky(
        mExportSkyMode == state::editing::model::SkyMode::Solid,
        static_cast<uint32_t>(mExportSkyColor)
    );
    mReplay.enforceReplayWorldTime(partialTick);
    mReplay.applyEntityVisibility(mExportVisibility, mReplay.entityBindingRevision());
}

} // namespace playback::exporting
