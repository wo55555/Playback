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
#include "playback/core/recording/RecordingWorldCapture.h"
#include "playback/game/Client.h"
#include "playback/ports/IRecordingSession.h"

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
class RecordingEngine final : public ports::IRecordingSession {
public:
    using TargetUuidGeneratorFn = std::function<std::array<uint8_t, 16>()>;

    static constexpr int RECORD_CHUNK_TICKS      = 20 * 60 * 5;
    static constexpr int THUMBNAIL_CAPTURE_TICKS = 20;
    static constexpr int THUMBNAIL_SETTLE_TICKS  = 10;
    static constexpr int kMaxPendingCatchupTicks = 200;

    explicit RecordingEngine(game::Context& context, std::filesystem::path replaysDirOverride = {});
    ~RecordingEngine() override;

    RecordingEngine(RecordingEngine const&)            = delete;
    RecordingEngine& operator=(RecordingEngine const&) = delete;
    RecordingEngine(RecordingEngine&&)                 = delete;
    RecordingEngine& operator=(RecordingEngine&&)      = delete;

    void setTargetUuidGenerator(TargetUuidGeneratorFn fn);
    void setReplaysDirectory(std::filesystem::path dir);
    void setChunkDurationTicks(int ticks) noexcept;
    void setDimensionTransitionTimeoutTicks(int ticks) noexcept;

    void                                       setReplayModeProvider(std::function<bool()> fn);
    [[nodiscard]] RecordingWorldCapture&       capture() noexcept;
    [[nodiscard]] RecordingWorldCapture const& capture() const noexcept;

    // The host owns hook installation. Close outside callbacks and obtain fresh callbacks after closing.
    void                                 openIngress();
    void                                 closeIngress();
    [[nodiscard]] game::IngressCallbacks makeIngressCallbacks();
    void                                 onClientTick(game::TickSample const& sample);
    void                                 onPacket(game::PacketView const& packet);
    void                                 onSessionChanged(game::SessionState const& session);
    void                                 onDimensionTransitionPending(std::int32_t targetDimensionId);
    void                                 onLocalViewFrame(float alpha);
    void                                 onMemorySound(game::MemorySoundEvent const& event);

    [[nodiscard]] bool startRecording(std::string* error = nullptr);
    [[nodiscard]] bool pause();
    [[nodiscard]] bool resume();
    [[nodiscard]] bool togglePause();
    [[nodiscard]] bool stopAndSave(std::filesystem::path* outSavedPath = nullptr, std::string* error = nullptr);
    [[nodiscard]] bool finishToPending(std::string* error = nullptr);
    void               discard() override;
    bool               savePendingRecording(std::string_view name) override;
    bool               savePendingRecording(
                      std::string_view       customName,
                      std::filesystem::path* outSavedPath,
                      std::string*           error = nullptr
                  );
    void discardPendingRecording() override;
    void onWorldExited();
    void waitForExport();
    void releaseWorkerPool();

    void
    onObservedPacket(uint16_t packetId, std::string payload, std::optional<uint32_t> serializationMode = std::nullopt);
    void onGameTick(int tickDelta, uint32_t packetsThisTick);
    void endTick(bool close);
    void syncPassiveCapture(bool inWorld, bool replayActive);
    void notifyDimensionTransitionPending(int32_t targetDimensionId);

    void recordMemorySound(
        std::string_view soundName,
        char const*      data,
        size_t           dataSize,
        bool             is3D,
        float            minDistance,
        float            maxDistance,
        float            volume,
        float            pitch,
        bool             useLegacyMaxDistance,
        bool             isTTS
    );

    bool recordModData(
        std::string_view         name,
        uint32_t                 kind,
        uint32_t                 version,
        int64_t                  actorRuntimeId,
        std::span<uint8_t const> payload
    );

    void recordLocalViewFrame(float alpha);

    [[nodiscard]] bool                            isReplayMode() const override;
    [[nodiscard]] bool                            isActive() const noexcept override;
    [[nodiscard]] bool                            isRecording() const noexcept;
    [[nodiscard]] bool                            isPaused() const noexcept;
    [[nodiscard]] bool                            isThumbnailPending() const noexcept;
    [[nodiscard]] bool                            hasPendingRecording() const noexcept override;
    [[nodiscard]] std::string                     pendingRecordingName() const override;
    [[nodiscard]] int                             recordedTicks() const noexcept;
    [[nodiscard]] int64_t                         getCurrentTick() const noexcept;
    [[nodiscard]] uint64_t                        recordedPacketCount() const noexcept;
    [[nodiscard]] std::filesystem::path           lastSavedPath() const;
    [[nodiscard]] RecordingSessionIdentity        activeSessionIdentity() const;
    [[nodiscard]] RecordingExportStatus           exportStatus() const;
    [[nodiscard]] DimensionTransitionStagingStats dimensionTransitionStats() const;
    [[nodiscard]] int                             pendingCatchupTicks() const noexcept;

private:
    struct CallbackGate;
    class InFlightLease;

    enum class State : uint8_t { Idle, Recording, Paused, Closing };

    [[nodiscard]] uint64_t sessionGeneration() const noexcept;
    [[nodiscard]] bool     isRecordingSession(uint64_t generation) const noexcept;
    void                   transitionSessionLocked(State state);
    void                   handleClientTick(uint64_t generation, game::TickSample const& sample);
    void                   handlePacket(uint64_t generation, game::PacketView const& packet);
    void                   handleSessionChanged(uint64_t generation, game::SessionState const& session);
    void                   handleMemorySound(uint64_t generation, game::MemorySoundEvent const& event);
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
    bool                    writeSnapshotBundleLocked(RecordingSnapshotBundle& bundle);
    void                    commitChunkSnapshotLocked(RecordingSnapshotBundle const& bundle);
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
    void restorePassiveCaptureState();
    void updateCaptureForPause(bool paused);
    void applyPacketCaptureEnabled(bool enabled, bool force = false);

    game::Context&                     mContext;
    RecordingWorldCapture              mCapture;
    std::shared_ptr<std::atomic<bool>> mAlive;

    mutable std::mutex mOpMutex;
    mutable std::mutex mMutex;
    mutable std::mutex mCaptureStateMutex;

    // Serialize local-view/mod commits with session changes without taking mMutex in callbacks.
    std::mutex            mSessionCommitMutex;
    std::atomic<uint64_t> mSessionGeneration{0};

    std::filesystem::path mReplaysDirOverride;
    TargetUuidGeneratorFn mTargetUuidGenerator;

    // Only open/close take this lock; callbacks use their captured gate instead.
    std::mutex                          mIngressMutex;
    std::shared_ptr<CallbackGate> const mCallbackGate;

    std::atomic<uint64_t>    mNextSessionId{0};
    RecordingSessionIdentity mActiveSessionIdentity{};
    RecordingExportStatus    mExportStatus{};

    std::unique_ptr<core::format::AsyncArchiveWriter> mArchiveWriter;
    core::format::PlaybackMeta                        mMetadata;

    std::atomic<State>    mState{State::Idle};
    std::atomic<bool>     mHasPendingRecording{false};
    std::atomic<bool>     mSaving{false};
    std::atomic<bool>     mSuppressPassiveCapture{false};
    std::atomic<bool>     mPacketCaptureEnabled{false};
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
