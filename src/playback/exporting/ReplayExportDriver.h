#pragma once

#include "ExportCoordinator.h"
#include "ExportDriverPlatformPort.h"
#include "ExportKeyframeApplier.h"
#include "ExportPauseClock.h"
#include "OfflineRenderBoundary.h"

#include "playback/ports/IReplaySession.h"
#include "playback/state/editing/models/Track.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace playback::exporting {

class ReplayExportDriver {
public:
    ReplayExportDriver(
        ExportCoordinator&       coordinator,
        ports::IReplaySession&   replay,
        ExportDriverPlatformPort platform,
        ExportKeyframePorts      keyframePorts
    );
    ~ReplayExportDriver();

    ReplayExportDriver(ReplayExportDriver const&)            = delete;
    ReplayExportDriver& operator=(ReplayExportDriver const&) = delete;

    // Export needs the ImGui renderer alive to capture frames, so the boundary only exists while it is up.
    void setRendererAvailable(bool available);

    [[nodiscard]] bool start(
        ExportSettings                               settings,
        state::editing::model::EditorStateExt const& project,
        std::optional<std::string>                   cameraFallback = std::nullopt
    );
    void tick();
    void cancel();
    // The frame being captured still finishes; the driver then parks before the next one until resumed or cancelled.
    [[nodiscard]] bool pause();
    [[nodiscard]] bool resume();
    void               reset();

    [[nodiscard]] bool isAvailable() const;
    [[nodiscard]] bool isGameAudioCaptureAvailable() const;
    [[nodiscard]] bool isActive() const;

private:
    enum class Phase : uint8_t {
        Idle,
        Rendering,
        Draining,
        Finalizing,
        Cancelling,
        Faulted,
        Completed,
        Cancelled,
    };

    enum class SubmissionResult : uint8_t { Ready, Backpressured, Failed };

    [[nodiscard]] SubmissionResult submitReadyFrames();
    [[nodiscard]] SubmissionResult collectDownloads();
    // Records a wait and keeps the renderer drawing for its duration, so a waiting frame is never a render-free frame.
    void                      waitFor(OfflineRenderWaitReason reason);
    [[nodiscard]] ExportError mapBoundaryError(OfflineRenderBoundaryError error) const;
    void                      finish();
    bool                      captureWriterCompletion();
    void                      fail(ExportError error, std::string message);
    void                      restoreReplayState();
    void                      discardAudioScratch();
    [[nodiscard]] bool        beginAudioCapture();
    [[nodiscard]] bool        acquireExportTimingLease();
    void                      releaseExportTimingLease();
    void                      closeCapture(bool cancelled);
    // Charges elapsed time to whichever reason the driver was parked on, so a frame's cost splits by cause.
    void accumulateWait(std::chrono::steady_clock::time_point now);
    void reportWaitProfile() const;
    // True when parked; only called where the boundary holds no frame, so none of its wait timers are running.
    [[nodiscard]] bool parkIfPaused(ExportState state);
    // Muxes the finished video's audio, or keeps the sidecar WAV when the container has no audio stream.
    [[nodiscard]] bool finalizeAudio();

    ExportCoordinator&                             mCoordinator;
    ports::IReplaySession&                         mReplay;
    ExportDriverPlatformPort                       mPlatform;
    ExportKeyframePorts                            mKeyframePorts;
    std::unique_ptr<OfflineRenderBoundary>         mRenderBoundary;
    std::optional<CompiledExportPlan>              mPlan;
    std::vector<state::editing::model::AudioTrack> mExportAudioTracks;
    std::string                                    mStartedEncoderName;
    std::deque<visuals::CapturedFrame>             mReadyFrames;
    std::optional<bool>                            mPreviousPaused;
    uint64_t                                       mNextFrameIndex{};
    static constexpr size_t                WaitReasonCount = static_cast<size_t>(OfflineRenderWaitReason::Count);
    std::array<uint64_t, WaitReasonCount>  mWaitMicros{};
    std::array<uint64_t, WaitReasonCount>  mWaitHits{};
    std::chrono::steady_clock::time_point  mWaitChargedAt{};
    std::chrono::steady_clock::time_point  mStartedAt{};
    ExportPauseClock                       mPauseClock;
    std::optional<OfflineRenderWaitReason> mWaitCharged;
    uint64_t                               mDriverTicks{};
    bool                                   mClockLeaseAcquired{};
    bool                                   mThrottlingLeaseAcquired{};
    bool                                   mGameAudioCaptureRequested{false};
    bool                                   mGameAudioCaptureArmed{false};
    bool                                   mStagedVideoOwned{false};
    std::filesystem::path                  mTemporaryAudioCapture;
    std::filesystem::path                  mTemporaryAudioMix;
    // No frame has been handed to the boundary since the last one was submitted.
    bool  mAtFrameBoundary{true};
    bool  mParked{};
    Phase mPhase{Phase::Idle};
};

} // namespace playback::exporting
