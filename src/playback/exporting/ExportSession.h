#pragma once

#include "ExportCoordinator.h"
#include "ExportPauseClock.h"
#include "OfflineRenderBoundary.h"

#include "playback/game/PlatformHost.h"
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

class ExportSession final {
public:
    ExportSession(game::IPlatformHost& host, core::replay::Replayer& replayer);
    ExportSession(game::Context& context, core::replay::Replayer& replayer);
    ~ExportSession();

    ExportSession(ExportSession const&)            = delete;
    ExportSession& operator=(ExportSession const&) = delete;

    [[nodiscard]] bool beforeTick(game::TickSample const& sample, int before) {
        return mBoundary.beforeTick(sample, before);
    }
    void afterTick(game::TickSample const& sample, int after) { mBoundary.afterTick(sample, after); }
    [[nodiscard]] game::Status shutdown();
    [[nodiscard]] ExportStatus exportStatus() const { return mCoordinator.status(); }
    [[nodiscard]] bool isExportFormatAvailable(ExportFormat format) const {
        return mCoordinator.isFormatAvailable(format);
    }
    void               failExport(ExportError error, std::string message);

    [[nodiscard]] bool startExport(
        ExportSettings                               settings,
        state::editing::model::EditorStateExt const& project,
        std::optional<std::string>                   cameraFallback = std::nullopt
    );
    void onClientUpdate(game::ClientUpdateSample const&);
    void cancelExport();
    // Finish the current frame before pausing.
    [[nodiscard]] bool pauseExport();
    [[nodiscard]] bool resumeExport();
    void               resetExport();

    [[nodiscard]] bool isVideoExportAvailable() const;
    [[nodiscard]] bool isExportAvailable() const { return isVideoExportAvailable(); }
    [[nodiscard]] bool isGameAudioCaptureAvailable() const;
    [[nodiscard]] bool isExportActive() const;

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
    void                       waitFor(OfflineRenderWaitReason reason);
    [[nodiscard]] ExportError  mapBoundaryError(OfflineRenderBoundaryError error) const;
    void                       finish();
    bool                       captureWriterCompletion();
    void                       restoreReplayState();
    void                       discardAudioScratch();
    [[nodiscard]] bool         beginAudioCapture();
    [[nodiscard]] game::Status pollCleanup();
    void                       frameAccepted(uint64_t index, bool cut, bool muted);
    void                       closeCapture(bool cancelled);
    // Charge elapsed time to the current wait reason.
    void accumulateWait(std::chrono::steady_clock::time_point now);
    void reportWaitProfile() const;
    // True when parked; only called where the boundary holds no frame, so none of its wait timers are running.
    [[nodiscard]] bool parkIfPaused(ExportState state);
    // Muxes the finished video's audio, or keeps the sidecar WAV when the container has no audio stream.
    [[nodiscard]] bool finalizeAudio();

    game::IPlatformHost&    mHost;
    core::replay::Replayer& mReplay;
    ExportCoordinator       mCoordinator;
    OfflineRenderBoundary   mBoundary;
    struct AudioJob;
    std::shared_ptr<AudioJob>                      mJob;
    std::optional<game::Ticket>                    mAudio;
    bool                                           mStopping{}, mStopped{};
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
    uint64_t                               mClientUpdates{};
    bool                                   mGameAudioCaptureRequested{false};
    bool                                   mStagedVideoOwned{false};
    std::filesystem::path                  mTemporaryAudioCapture;
    std::filesystem::path                  mTemporaryAudioMix;
    // No frame has been handed to the boundary since the last one was submitted.
    bool  mAtFrameBoundary{true};
    bool  mParked{};
    Phase mPhase{Phase::Idle};
};

} // namespace playback::exporting
