#pragma once

#include "playback/core/format/AsyncArchiveWriter.h"
#include "playback/core/format/ModDataCodec.h"
#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/format/PlaybackMeta.h"
#include "playback/core/recording/DimensionTransitionStaging.h"
#include "playback/core/recording/LocalViewTracker.h"
#include "playback/core/recording/MemorySoundRecorder.h"
#include "playback/core/recording/ModDataRecorder.h"
#include "playback/core/recording/RecordingTypes.h"
#include "playback/core/recording/WorldCapture.h"
#include "playback/game/PlatformHost.h"
#include "playback/game/caps/PacketBridgeCap.h"
#include "playback/game/caps/RenderAudioCap.h"
#include "playback/game/caps/SessionCap.h"
#include <deque>
#include <variant>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace playback::core::recording {

// The context must outlive the engine and its export worker.
class Recorder final {
public:
    using TargetUuidGeneratorFn = std::function<std::array<uint8_t, 16>()>;

    static constexpr int RECORD_CHUNK_TICKS      = 20 * 60 * 5;
    static constexpr int THUMBNAIL_CAPTURE_TICKS = 20;
    static constexpr int THUMBNAIL_SETTLE_TICKS  = 10;
    static constexpr int kMaxPendingCatchupTicks = 200;

    explicit Recorder(game::IPlatformHost& host, std::filesystem::path replaysDirOverride = {});
    explicit Recorder(game::Context& context, std::filesystem::path replaysDirOverride = {});
    ~Recorder();

    Recorder(Recorder const&)            = delete;
    Recorder& operator=(Recorder const&) = delete;
    Recorder(Recorder&&)                 = delete;
    Recorder& operator=(Recorder&&)      = delete;

    void setTargetUuidGenerator(TargetUuidGeneratorFn fn);
    void setReplaysDirectory(std::filesystem::path dir);
    void setChunkDurationTicks(int ticks) noexcept;
    void setDimensionTransitionTimeoutTicks(int ticks) noexcept;

    [[nodiscard]] WorldCapture&       capture() noexcept;
    [[nodiscard]] WorldCapture const& capture() const noexcept;

    void                                  onTick(game::TickSample const&);
    void                                  onPacket(game::PacketView const&);
    void                                  onSessionChanged(game::SessionState const&);
    void                                  onDimensionPending(std::int32_t);
    void                                  onLocalViewSample(float);
    void                                  onMemorySound(game::MemorySoundEvent const&);
    [[nodiscard]] game::PacketCaptureMode captureMode() const noexcept;
    [[nodiscard]] game::Status            shutdown();
    [[nodiscard]] bool                    startRecording(std::string* error = nullptr);
    [[nodiscard]] bool                    pause();
    [[nodiscard]] bool                    resume();
    [[nodiscard]] bool                    togglePause();
    [[nodiscard]] bool stopAndSave(std::filesystem::path* outSavedPath = nullptr, std::string* error = nullptr);
    [[nodiscard]] bool finishToPending(std::string* error = nullptr);
    void               discard();
    bool               savePendingRecording(std::string_view name);
    bool               savePendingRecording(
                      std::string_view       customName,
                      std::filesystem::path* outSavedPath,
                      std::string*           error = nullptr
                  );
    void discardPendingRecording();
    void onWorldExited();
    void waitForExport();

    bool recordModData(
        std::string_view         name,
        uint32_t                 kind,
        uint32_t                 version,
        int64_t                  actorRuntimeId,
        std::span<uint8_t const> payload
    );


    [[nodiscard]] bool                            isReplayMode() const;
    [[nodiscard]] bool                            isActive() const noexcept;
    [[nodiscard]] bool                            isRecording() const noexcept;
    [[nodiscard]] bool                            isPaused() const noexcept;
    [[nodiscard]] bool                            isThumbnailPending() const noexcept;
    [[nodiscard]] bool                            hasPendingRecording() const noexcept;
    [[nodiscard]] std::string                     pendingRecordingName() const;
    [[nodiscard]] int                             recordedTicks() const noexcept;
    [[nodiscard]] int64_t                         getCurrentTick() const noexcept;
    [[nodiscard]] uint64_t                        recordedPacketCount() const noexcept;
    [[nodiscard]] std::filesystem::path           lastSavedPath() const;
    [[nodiscard]] RecordingSessionIdentity        activeSessionIdentity() const;
    [[nodiscard]] RecordingExportStatus           exportStatus() const;
    [[nodiscard]] DimensionTransitionStagingStats dimensionTransitionStats() const;
    [[nodiscard]] int                             pendingCatchupTicks() const noexcept;

private:
    struct Observed {
        game::WorldGuard                                                 guard;
        uint64_t                                                         connectionId{}, tick{}, generation{};
        game::PacketCaptureMode                                          mode{};
        uint8_t                                                          subClientId{};
        uint16_t                                                         packetId{};
        std::optional<uint32_t>                                          serializationMode;
        std::variant<std::string, game::MemorySoundPlayRequest, int32_t> data;
        bool                                                             promoted{};
    };
    bool reserveIngressLocked(size_t bytes);
    void drainIngress(std::optional<game::PacketCaptureMode> nextMode = {}, std::optional<uint64_t> tick = {});
    void pollSnapshotCommitLocked();
    enum class State : uint8_t { Idle, Recording, Paused, Closing };

    [[nodiscard]] uint64_t sessionGeneration() const noexcept;
    [[nodiscard]] bool     isRecordingSession(uint64_t generation) const noexcept;
    void                   transitionSessionLocked(State state);
    void                   tickForSession(uint64_t generation, int tickDelta);
    void                   observePacketForSession(
                          uint64_t                generation,
                          uint16_t                packetId,
                          std::string             payload,
                          std::optional<uint32_t> serializationMode
                      );
    void notifyDimensionForSession(uint64_t generation, int32_t targetDimensionId);
    void recordLocalViewForSession(uint64_t generation, float alpha);
    template <typename... Args>
    void recordSoundForSession(uint64_t generation, Args... args);

    bool                  closeRecording(std::string* error);
    std::filesystem::path finishSaver(std::string* error);
    bool                  exportRecording(
                         std::filesystem::path const& stagingDir,
                         std::string const&           fileBaseName,
                         std::string_view             metaName,
                         std::filesystem::path*       outSavedPath,
                         std::string*                 error,
                         bool                         clearPendingOnSuccess = false
                     );
    bool savePendingRecordingImpl(std::string_view customName, std::filesystem::path* outSavedPath, std::string* error);

    void                    endTickLocked(bool close, int tickDelta = 1);
    void                    advanceLogicalTicksLocked(bool close, int tickDelta);
    void                    beginDimensionTransitionStagingLocked(int32_t targetDimensionId);
    void                    abortDimensionTransitionStagingLocked(bool isClose);
    void                    advanceDimensionTransitionTimeoutLocked(int tickDelta);
    RecordingSnapshotStatus tryWriteInitialSnapshotLocked();
    bool                    writeInitialSnapshotIfNeededLocked();
    bool                    writeSnapshotBundleLocked(RecordingSnapshotBundle&& bundle);
    bool                    commitChunkSnapshotLocked(WorldSnapshotStepResult&& bundle);
    bool                    flushCaptureDeltaLocked(bool packetsOnly, LivePoseSample const* pinnedPose = nullptr);
    bool                    flushMemorySoundsLocked();
    void                    clearMemorySounds();
    bool                    flushModDataLocked();
    void                    clearModData();
    bool                    writeLocalViewSamplesLocked();
    void                    discardLocalViewFrames();
    bool                    writeTickBoundaryLocked();
    bool                    finishCurrentChunkLocked(bool close);

    void failRecordingLocked(std::string_view reason);
    void abortRecordingLocked(bool discardStaging);
    void clearPendingStateLocked();
    void resetActiveRecordingStateLocked();
    void logRecordedGamePacketSummaryLocked() const;

    game::IPlatformHost&               mHost;
    WorldCapture                       mCapture;
    std::shared_ptr<std::atomic<bool>> mAlive;

    mutable std::mutex mOpMutex;
    mutable std::mutex mMutex;

    // Serialize local-view/mod commits with session changes without taking mMutex in callbacks.
    std::mutex            mSessionCommitMutex;
    std::atomic<uint64_t> mSessionGeneration{0};

    std::filesystem::path mReplaysDirOverride;
    TargetUuidGeneratorFn mTargetUuidGenerator;

    std::mutex                             mIngressMutex;
    std::deque<Observed>                   mIngress;
    std::optional<game::PacketCaptureMode> mAdmissionOverride;
    size_t                                 mIngressBytes{};
    bool                                   mOverflow{};
    std::atomic<bool>                      mShutdown{};
    game::WorldGuard                       mGuard{};
    uint64_t                               mConnectionId{};
    std::optional<uint64_t>                mLastTick;
    int32_t                                mRecordedWorldDefaultGameType{};
    int32_t                                mLastRecordedGameType{};
    std::shared_ptr<std::atomic<bool>>     mSnapshotWritten;
    std::optional<WorldSnapshotStepResult> mAwaitingCommit;
    game::WorldGuard                       mSnapshotGuard{};
    std::atomic<uint64_t>                  mNextSessionId{0};
    RecordingSessionIdentity               mActiveSessionIdentity{};
    RecordingExportStatus                  mExportStatus{};

    std::unique_ptr<core::format::AsyncArchiveWriter> mArchiveWriter;
    core::format::PlaybackMeta                        mMetadata;

    std::atomic<State>    mState{State::Idle};
    std::atomic<bool>     mHasPendingRecording{false};
    std::atomic<bool>     mSaving{false};
    std::atomic<bool>     mHasOpenChunk{false};
    std::atomic<bool>     mNeedsInitialSnapshot{true};
    std::atomic<bool>     mDimensionTransitionPending{false};
    std::atomic<int32_t>  mDimensionTransitionTargetId{0};
    std::atomic<bool>     mThumbnailCaptureRequested{false};
    std::atomic<int>      mThumbnailRequestTick{0};
    std::atomic<int>      mRecordedTicks{0};
    std::atomic<uint64_t> mRecordedPacketCount{0};

    std::string           mCurrentDisplayName;
    std::filesystem::path mLastSavedPath;
    std::filesystem::path mPendingRecordPath;
    std::string           mPendingRecordingName;
    std::string           mLastError;
    std::string           mSnapshotFailure;

    std::atomic<int>       mChunkDurationTicks{RECORD_CHUNK_TICKS};
    int                    mChunkIndex{0};
    int                    mTicksInCurrentChunk{0};
    int                    mPendingCatchupTicks{0};
    bool                   mOpenChunkHasData{false};
    bool                   mCurrentChunkForcePlaySnapshot{false};
    bool                   mPendingDimensionSnapshot{false};
    bool                   mRotationInProgress{false};
    std::optional<int32_t> mRecordingDimension;

    DimensionTransitionStaging                  mDimensionTransitionStaging;
    std::vector<core::format::SerializedPacket> mPendingObservedPackets;
    std::unordered_map<int32_t, uint64_t>       mRecordedGamePacketCounts;

    MemorySoundRecorder mMemorySounds;
    ModDataRecorder     mModData;
    LocalViewTracker    mLocalView;

    // Declared last so any async export finishes before other members are destroyed.
    std::thread mExportThread;
};

} // namespace playback::core::recording
