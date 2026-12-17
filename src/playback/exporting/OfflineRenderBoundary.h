#pragma once

#include "ExportKeyframeApplier.h"
#include "ExportTypes.h"
#include "IOfflineRenderFrameExecutor.h"
#include "OfflineRenderPlatformPort.h"
#include "OfflineRenderWaitReason.h"

#include "playback/core/replay/EntityVisibilityDiff.h"
#include "playback/core/replay/ReplaySampleTime.h"
#include "playback/ports/IReplaySession.h"
#include "playback/state/editing/models/Track.h"
#include "playback/visuals/FrameTap.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace playback::exporting {

enum class OfflineRenderBoundaryState : uint8_t {
    Closed,
    Ready,
    InitializingReplay,
    PreparingReplay,
    WarmingUp,
    AwaitingDownload,
    Draining,
    Cancelled,
    Faulted,
};

enum class OfflineRenderBoundaryError : uint8_t {
    None,
    ReplayUnavailable,
    ReplayFailed,
    TickUnavailable,
    ClockUnavailable,
    CaptureUnavailable,
    CaptureFailed,
    InvalidFrame,
    InvalidState,
};

enum class OfflineRenderStepResult : uint8_t { Waiting, Backpressured, FrameSubmitted, Failed };

struct OfflineRenderBoundaryStatus {
    OfflineRenderBoundaryState       state{OfflineRenderBoundaryState::Closed};
    OfflineRenderBoundaryError       error{OfflineRenderBoundaryError::None};
    std::string                      message;
    visuals::FrameTapStatus          capture;
    OfflineRenderFrameExecutorStatus executor;
    uint32_t                         warmupFramesRemaining{};
    uint32_t                         warmupStableFrames{};
};

class OfflineRenderBoundary {
public:
    OfflineRenderBoundary(
        ports::IReplaySession&                       replay,
        OfflineRenderPlatformPort                    platform,
        std::unique_ptr<IOfflineRenderFrameExecutor> executor
    );
    ~OfflineRenderBoundary();

    OfflineRenderBoundary(OfflineRenderBoundary const&)            = delete;
    OfflineRenderBoundary& operator=(OfflineRenderBoundary const&) = delete;

    void setKeyframePorts(ExportKeyframePorts ports);

    [[nodiscard]] bool open(
        uint32_t                                     capacity,
        ExportSettings const&                        settings,
        state::editing::model::EditorStateExt const& project,
        std::optional<std::string>                   cameraFallback = std::nullopt
    );
    void close();
    void cancel();

    [[nodiscard]] OfflineRenderStepResult advance(ExportFramePlan const& frame);
    [[nodiscard]] bool                    beginDrain();
    [[nodiscard]] bool                    isDrained();

    [[nodiscard]] std::optional<visuals::CapturedFrame> finishDownload();

    [[nodiscard]] OfflineRenderBoundaryStatus status();
    [[nodiscard]] OfflineRenderWaitReason     lastWaitReason() const noexcept { return mLastWaitReason; }

private:
    [[nodiscard]] OfflineRenderStepResult
    waiting(OfflineRenderWaitReason reason, OfflineRenderStepResult result = OfflineRenderStepResult::Waiting) noexcept;
    [[nodiscard]] int                                     targetTick(ExportFramePlan const& frame) const;
    [[nodiscard]] std::optional<OfflineRenderClockSample> clockSample(ExportFramePlan const& frame) const;
    void                                                  prepareExportObserver(ExportFramePlan const& frame);
    void                                                  updateExportCamera(ExportFramePlan const& frame);
    void updateExportCameraAt(core::replay::ReplaySampleTime const& time, bool allowObserverFallback);
    [[nodiscard]] OfflineRenderStepResult                 advanceWarmup(ExportFramePlan const& frame);
    [[nodiscard]] bool                                    warmupComplete() const;
    [[nodiscard]] bool                                    hasStep(OfflineRenderClockKind kind) const;
    // A step that is still published is a fault.
    [[nodiscard]] bool publishStep(ExportFramePlan const& frame, OfflineRenderClockKind kind);
    [[nodiscard]] bool                               advanceChunkSettle(ExportFramePlan const& frame);
    void                                             resetChunkSettleState() noexcept;
    void                                             setExportChunkFadeSkip(bool enabled);
    void                                             snapExportChunkFade();
    [[nodiscard]] std::optional<std::pair<int, int>> currentExportChunk() const;
    // Fixed accumulation passes after the chunk queues settle.
    [[nodiscard]] bool advanceExtraRenders(ExportFramePlan const& frame);
    // How long finishDownload may block for the capture of the render that has just returned; zero is a plain poll.
    [[nodiscard]] std::chrono::milliseconds submittedCaptureWait();
    void               clearStep();
    void               fault(OfflineRenderBoundaryError error, std::string message);
    void                                    restoreForcedSky();
    void applyExportWorldEnv(double replayTick, std::optional<float> partialTick = std::nullopt);
    [[nodiscard]] visuals::IExportFrameCapture*         capture() const noexcept { return mPort.capture; }
    [[nodiscard]] std::chrono::steady_clock::time_point now() const { return nowOr(mPort); }

    // The clock hooks hold one render step at a time.
    struct PublishedStep {
        OfflineRenderClockToken token;
        OfflineRenderClockKind  kind{OfflineRenderClockKind::KeepAlive};
    };

    ports::IReplaySession&                         mReplay;
    OfflineRenderPlatformPort                      mPort;
    uint32_t                                       mCaptureCapacity{};
    bool                                           mCaptureArmed{};
    // Each render of the capture step is blocked on once; a capture that misses that wait is polled for.
    bool                                           mSubmittedCaptureAwaited{};
    std::unique_ptr<IOfflineRenderFrameExecutor>   mExecutor;
    std::optional<ExportKeyframeApplier>           mKeyframes;
    std::optional<ExportFramePlan>                 mPendingFrame;
    std::optional<ExportFramePlan>                 mLastSubmittedFrame;
    std::optional<visuals::FrameTicket>            mCompletedFrameTicket;
    std::optional<runtime::OfflineReplayTickToken> mReplayTickToken;
    std::optional<PublishedStep>                   mStep;
    // Set once a step of the pending frame carried the time since the last submitted frame.
    bool                                           mFrameTimeSpent{};
    int64_t                                        mMaximumReplayTick{};
    // The configured warm-up budget; it is owed again after every dimension change.
    uint32_t                                       mWarmupFrames{};
    uint32_t                                       mWarmupFramesRemaining{};
    uint32_t                                       mWarmupStableFrames{};
    uint32_t                                       mExtraRendersDone{};
    bool                                           mExtraRendersComplete{};
    bool                                           mChunkSettleComplete{};
    bool                                           mInitialChunkSettleDone{};
    uint32_t                                       mChunkSettlePasses{};
    uint32_t                                       mChunkSettleZeroStreak{};
    std::optional<std::chrono::steady_clock::time_point> mChunkSettleStartedAt;
    std::chrono::steady_clock::time_point mChunkSettleEndedAt{};
    std::chrono::steady_clock::time_point mChunkSettleLastProgressAt{};
    std::chrono::steady_clock::time_point mChunkSettleLastQueueChangeAt{};
    uint64_t                              mChunkSettleLastChunkQueueSize{};
    uint64_t                              mChunkSettleLastTerrainQueueSize{};
    size_t                                mChunkSettleBestInFlight{};
    uint64_t                              mChunkSettleLastProgressCount{};
    std::optional<std::pair<int, int>>    mLastSettledChunk;
    // Track preparation, chunk settling, extra renders and capture separately.
    std::chrono::steady_clock::time_point mFrameStartedAt{};
    std::chrono::steady_clock::time_point mExtraRendersStartedAt{};
    std::chrono::steady_clock::time_point mExtraRendersEndedAt{};
    uint64_t                              mPrepareMicros{};
    uint64_t                              mChunkSettleMicros{};
    uint64_t                              mExtraRenderMicros{};
    uint64_t                              mCaptureMicros{};
    uint64_t                              mExtraRenderPasses{};
    uint64_t                              mTotalChunkSettlePasses{};
    uint64_t                              mCaptureWaits{};
    uint64_t                              mCaptureWaitsMissed{};
    uint64_t                              mProfiledFrames{};
    std::chrono::steady_clock::time_point mRenderWaitStartedAt{};
    std::chrono::steady_clock::time_point mRenderWaitLastLoggedAt{};
    std::chrono::steady_clock::time_point mReplayTickRequestedAt{};
    std::chrono::steady_clock::time_point mWarmupStartedAt{};
    std::chrono::steady_clock::time_point mWarmupLastLoggedAt{};
    bool                                  mTickGateOpen{};
    bool                                  mTickGateSuspendedForDimension{};
    bool                                  mDimensionLoadingForced{};
    bool                                  mTimelineInitialized{};
    bool                                  mInitializationTickObserved{};
    bool                                  mTimelapse{};
    bool                                   mPendingCutHandled{};
    state::editing::model::TimeOfDayTrack  mExportTimeOfDayTrack;
    state::editing::model::WeatherTrack    mExportWeatherTrack;
    bool                                   mExportDaytimeOverrideEnabled{false};
    int                                    mExportDaytimeOverrideTicks{6000};
    state::editing::model::WeatherOverride mExportWeatherOverride{state::editing::model::WeatherOverride::Recorded};
    state::editing::model::SkyMode         mExportSkyMode{state::editing::model::SkyMode::Vanilla};
    int                                    mExportSkyColor{state::editing::model::DefaultSkyColor};
    // Solid sky state from before a transparent export forced it; restored when the export ends.
    std::optional<std::pair<bool, uint32_t>> mSkyBeforeExport;
    state::editing::model::SceneVisibility mExportVisibility;
    core::replay::EntityVisibilityDiff       mExportVisibilityDiff;
    OfflineRenderBoundaryState             mState{OfflineRenderBoundaryState::Closed};
    OfflineRenderBoundaryError            mError{OfflineRenderBoundaryError::None};
    OfflineRenderWaitReason               mLastWaitReason{OfflineRenderWaitReason::Unknown};
    std::string                           mMessage;
};

} // namespace playback::exporting
