#pragma once

#include "ExportKeyframeApplier.h"
#include "ExportTypes.h"
#include "OfflineRenderRetryPolicy.h"
#include "OfflineRenderWaitReason.h"
#include "playback/core/replay/OfflineTickGate.h"
#include "playback/game/PlatformHost.h"

#include "playback/state/editing/models/Track.h"
#include "playback/visuals/FrameTap.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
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

struct OfflineRenderFrameExecutorStatus {
    bool        open{}, renderSizeChanged{}, uiStable{};
    uint32_t    renderWidth{}, renderHeight{};
    std::string message;
};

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
    OfflineRenderBoundary(game::IPlatformHost& host, core::replay::Replayer& replayer);
    OfflineRenderBoundary(game::Context& context, core::replay::Replayer& replayer);
    [[nodiscard]] game::IPlatformHost& host() noexcept { return mHost; }
    ~OfflineRenderBoundary();

    OfflineRenderBoundary(OfflineRenderBoundary const&)            = delete;
    OfflineRenderBoundary& operator=(OfflineRenderBoundary const&) = delete;

    [[nodiscard]] bool         beforeTick(game::TickSample const&, int before);
    void                       afterTick(game::TickSample const&, int after);
    [[nodiscard]] game::Status pollClose();
    [[nodiscard]] auto         takePacing() { return mGate.takePacing(); }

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
    waiting(OfflineRenderWaitReason reason, OfflineRenderStepResult result = OfflineRenderStepResult::Waiting);
    [[nodiscard]] int                               targetTick(ExportFramePlan const& frame) const;
    [[nodiscard]] std::optional<game::RenderSample> clockSample(ExportFramePlan const& frame) const;
    void                                            prepareExportObserver(ExportFramePlan const& frame);
    void                                            updateExportCamera(ExportFramePlan const& frame);
    void updateExportCameraAt(core::replay::ReplaySampleTime const& time, bool allowObserverFallback);
    [[nodiscard]] OfflineRenderStepResult advanceWarmup(ExportFramePlan const& frame);
    [[nodiscard]] bool                    warmupComplete() const;
    enum class Step { Pending, Complete, Failed };
    [[nodiscard]] Step                               render(ExportFramePlan const&, game::RenderPass);
    [[nodiscard]] game::Status                       beginBinding();
    [[nodiscard]] game::Status                       endBinding();
    [[nodiscard]] game::Status                       releaseGate();
    [[nodiscard]] bool                               advanceChunkSettle(ExportFramePlan const& frame);
    void                                             resetChunkSettleState() noexcept;
    void                                             setExportChunkFadeSkip(bool enabled);
    void                                             snapExportChunkFade();
    [[nodiscard]] std::optional<std::pair<int, int>> currentExportChunk() const;
    // Fixed accumulation passes after the chunk queues settle.
    [[nodiscard]] bool advanceExtraRenders(ExportFramePlan const& frame);
    void               fault(OfflineRenderBoundaryError error, std::string message);
    void               applyExportWorldEnv(double replayTick, std::optional<float> partialTick = std::nullopt);
    [[nodiscard]] std::chrono::steady_clock::time_point now() const;

    // Render callbacks only deposit receipts. Each binding gets fresh storage.
    struct Receipts {
        std::mutex                               mutex;
        std::optional<game::RenderReceipt>       render;
        std::optional<game::FrameCaptureReceipt> capture;
    };
    game::IPlatformHost&                   mHost;
    core::replay::Replayer&                mReplay;
    core::runtime::OfflineTickGate         mGate;
    std::optional<game::Ticket>            mStep, mArmedCapture;
    std::shared_ptr<Receipts>              mReceipts;
    game::WorldGuard                       mGuard{};
    game::OfflineRenderSettings            mSettings{};
    OfflineRenderFrameExecutorStatus       mRenderStatus;
    std::optional<game::ChunkSettleSample> mChunks;
    uint32_t                               mWidth{}, mHeight{}, mExtraRenders{};
    std::optional<uint32_t>                mAlphaKey;
    int                                    mTickBefore{};
    bool mHideHud{}, mSkipFade{}, mSnapFade{}, mSceneReady{}, mTimelineOpen{}, mClosing{}, mReleaseGatePending{};
    bool mStepTimeSpent{};
    OfflineRenderRetryPolicy                             mRetry;
    uint32_t                                             mRetries{};
    std::chrono::steady_clock::time_point                mRetryStartedAt{}, mSubmittedAt{};
    std::optional<std::chrono::steady_clock::time_point> mMissedAt;
    ExportKeyframeApplier                                mKeyframes;
    std::optional<ExportFramePlan>                       mPendingFrame;
    std::optional<ExportFramePlan>                       mLastSubmittedFrame;
    std::optional<visuals::FrameTicket>                  mCompletedFrameTicket;
    std::optional<core::runtime::OfflineReplayTickToken> mReplayTickToken;
    // Set once a step of the pending frame carried the time since the last submitted frame.
    bool    mFrameTimeSpent{};
    int64_t mMaximumReplayTick{};
    // The configured warm-up budget; it is owed again after every dimension change.
    uint32_t                                             mWarmupFrames{};
    uint32_t                                             mWarmupFramesRemaining{};
    uint32_t                                             mWarmupStableFrames{};
    uint32_t                                             mExtraRendersDone{};
    bool                                                 mExtraRendersComplete{};
    bool                                                 mChunkSettleComplete{};
    bool                                                 mInitialChunkSettleDone{};
    uint32_t                                             mChunkSettlePasses{};
    uint32_t                                             mChunkSettleZeroStreak{};
    std::optional<std::chrono::steady_clock::time_point> mChunkSettleStartedAt;
    std::chrono::steady_clock::time_point                mChunkSettleEndedAt{};
    std::chrono::steady_clock::time_point                mChunkSettleLastProgressAt{};
    std::chrono::steady_clock::time_point                mChunkSettleLastQueueChangeAt{};
    uint64_t                                             mChunkSettleLastChunkQueueSize{};
    uint64_t                                             mChunkSettleLastTerrainQueueSize{};
    size_t                                               mChunkSettleBestInFlight{};
    uint64_t                                             mChunkSettleLastProgressCount{};
    std::optional<std::pair<int, int>>                   mLastSettledChunk;
    // Track preparation, chunk settling, extra renders and capture separately.
    std::chrono::steady_clock::time_point  mFrameStartedAt{};
    std::chrono::steady_clock::time_point  mLastFrameProgressAt{}, mLastProgressLogAt{};
    std::chrono::steady_clock::time_point  mExtraRendersStartedAt{};
    std::chrono::steady_clock::time_point  mExtraRendersEndedAt{};
    uint64_t                               mPrepareMicros{};
    uint64_t                               mChunkSettleMicros{};
    uint64_t                               mExtraRenderMicros{};
    uint64_t                               mCaptureMicros{};
    uint64_t                               mExtraRenderPasses{};
    uint64_t                               mTotalChunkSettlePasses{};
    uint64_t                               mCaptureWaits{};
    uint64_t                               mCaptureWaitsMissed{};
    uint64_t                               mProfiledFrames{};
    std::chrono::steady_clock::time_point  mRenderWaitStartedAt{};
    std::chrono::steady_clock::time_point  mReplayTickRequestedAt{};
    std::chrono::steady_clock::time_point  mWarmupStartedAt{};
    std::chrono::steady_clock::time_point  mWarmupLastLoggedAt{};
    bool                                   mTickGateSuspendedForDimension{};
    bool                                   mDimensionRebound{};
    bool                                   mTimelineInitialized{};
    bool                                   mInitializationTickObserved{};
    bool                                   mTimelapse{};
    bool                                   mPendingCutHandled{};
    state::editing::model::TimeOfDayTrack  mExportTimeOfDayTrack;
    state::editing::model::WeatherTrack    mExportWeatherTrack;
    bool                                   mExportDaytimeOverrideEnabled{false};
    int                                    mExportDaytimeOverrideTicks{6000};
    state::editing::model::WeatherOverride mExportWeatherOverride{state::editing::model::WeatherOverride::Recorded};
    state::editing::model::SkyMode         mExportSkyMode{state::editing::model::SkyMode::Vanilla};
    int                                    mExportSkyColor{state::editing::model::DefaultSkyColor};
    state::editing::model::SceneVisibility mExportVisibility;
    OfflineRenderBoundaryState             mState{OfflineRenderBoundaryState::Closed};
    OfflineRenderBoundaryError             mError{OfflineRenderBoundaryError::None};
    OfflineRenderWaitReason                mLastWaitReason{OfflineRenderWaitReason::Unknown};
    std::string                            mMessage;
};

} // namespace playback::exporting
