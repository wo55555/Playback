#pragma once

#include "playback/core/format/AsyncArchiveWriter.h"
#include "playback/core/format/ModDataCodec.h"
#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/format/PlaybackMeta.h"
#include "playback/core/protocol/BedrockWireCodec.h"
#include "playback/core/recording/EntityMovementTracker.h"
#include "playback/core/recording/LocalViewTracker.h"
#include "playback/core/recording/MemorySoundRecorder.h"
#include "playback/core/recording/ModDataRecorder.h"
#include "playback/core/recording/PassiveWorldCache.h"
#include "playback/ports/IGameRuntime.h"
#include "playback/ports/IRecordingBackend.h"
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

class GameRuntimeRecordingBackend;

// Unified SDK-agnostic recording engine backed by AsyncArchiveWriter, ReplayArchiveExporter,
// PassiveWorldCache, and ports::IRecordingBackend.
class RecordingEngine final : public ports::IRecordingSession {
public:
    using ThumbnailPngCaptureFn = std::function<std::vector<uint8_t>()>;

    static constexpr int RECORD_CHUNK_TICKS      = 20 * 60 * 5;
    static constexpr int THUMBNAIL_CAPTURE_TICKS = 20;
    static constexpr int THUMBNAIL_SETTLE_TICKS  = 10;

    explicit RecordingEngine(ports::IRecordingBackend& backend, std::filesystem::path replaysDirOverride = {});
    explicit RecordingEngine(ports::IGameRuntime& runtime, std::filesystem::path replaysDirOverride = {});
    ~RecordingEngine() override;

    RecordingEngine(RecordingEngine const&)            = delete;
    RecordingEngine& operator=(RecordingEngine const&) = delete;
    RecordingEngine(RecordingEngine&&)                 = delete;
    RecordingEngine& operator=(RecordingEngine&&)      = delete;

    void setThumbnailCaptureCallback(ThumbnailPngCaptureFn fn);
    void setReplaysDirectory(std::filesystem::path dir);
    void setChunkDurationTicks(int ticks) noexcept;

    void attachPacketObserver();
    void detachPacketObserver();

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

    void onObservedPacket(uint16_t packetId, std::string payload);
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

    [[nodiscard]] bool                  isReplayMode() const override;
    [[nodiscard]] bool                  isActive() const noexcept override;
    [[nodiscard]] bool                  isRecording() const noexcept;
    [[nodiscard]] bool                  isPaused() const noexcept;
    [[nodiscard]] bool                  isThumbnailPending() const noexcept;
    [[nodiscard]] bool                  hasPendingRecording() const noexcept override;
    [[nodiscard]] std::string           pendingRecordingName() const override;
    [[nodiscard]] int                   recordedTicks() const noexcept;
    [[nodiscard]] int64_t               getCurrentTick() const noexcept;
    [[nodiscard]] uint64_t              recordedPacketCount() const noexcept;
    [[nodiscard]] std::filesystem::path lastSavedPath() const;

private:
    enum class State : uint8_t { Idle, Recording, Paused, Closing };

    struct EmittedCameraState {
        float offsetX{};
        float offsetY{};
        float offsetZ{};
        float fov{};
        float viewX{};
        float viewY{};
        float viewZ{};
        float viewYaw{};
        float viewPitch{};

        bool operator==(EmittedCameraState const&) const = default;
    };

    bool                  closeRecording(std::string* error);
    std::filesystem::path finishSaver(std::string* error);
    bool                  exportRecording(
                         std::filesystem::path const& stagingDir,
                         std::string const&           fileBaseName,
                         std::string_view             metaName,
                         std::filesystem::path*       outSavedPath,
                         std::string*                 error
                     );
    bool savePendingRecordingImpl(std::string_view customName, std::filesystem::path* outSavedPath, std::string* error);

    void endTickLocked(bool close);
    void onPassiveTickLocked(int tickDelta);
    bool writeInitialSnapshotIfNeededLocked();
    bool writeSnapshotBundleLocked(ports::RecordingSnapshotBundle& bundle);
    void commitChunkSnapshotLocked(int32_t dimensionId);
    bool writePassiveSnapshotLocked();
    bool flushBackendDeltaLocked(bool packetsOnly);
    bool flushMemorySoundsLocked();
    void clearMemorySounds();
    bool flushModDataLocked();
    void clearModData();
    bool writeLocalViewSamplesLocked();
    void discardLocalViewFrames();
    bool writeTickBoundaryLocked();
    bool finishCurrentChunkLocked(bool close);

    void failRecordingLocked(std::string_view reason);
    void abortRecordingLocked();
    void clearPendingStateLocked();
    void resetActiveRecordingStateLocked();
    void logRecordedGamePacketSummaryLocked() const;
    void restorePassiveCaptureState();
    void applyPacketCaptureEnabled(bool enabled, bool force = false);

    std::unique_ptr<GameRuntimeRecordingBackend> mOwnedRuntimeBackend;
    ports::IRecordingBackend&                    mBackend;
    std::shared_ptr<std::atomic<bool>>           mAlive;

    mutable std::mutex mOpMutex;
    mutable std::mutex mMutex;
    mutable std::mutex mCaptureStateMutex;

    std::filesystem::path mReplaysDirOverride;
    ThumbnailPngCaptureFn mThumbnailCaptureFn;
    std::atomic<bool>     mHasThumbnailCallback{false};
    std::atomic<bool>     mObserverAttached{false};

    PassiveWorldCache                                 mPassiveCache;
    std::unique_ptr<core::format::AsyncArchiveWriter> mArchiveWriter;
    core::format::PlaybackMeta                        mMetadata;

    std::atomic<State>    mState{State::Idle};
    std::atomic<bool>     mHasPendingRecording{false};
    std::atomic<bool>     mSaving{false};
    std::atomic<bool>     mSuppressPassiveCapture{false};
    std::atomic<bool>     mPacketCaptureEnabled{false};
    std::atomic<bool>     mPassiveCacheNonEmpty{false};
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
    bool                   mOpenChunkHasData{false};
    bool                   mCurrentChunkForcePlaySnapshot{false};
    bool                   mPendingDimensionSnapshot{false};
    bool                   mRotationInProgress{false};
    std::optional<int32_t> mRecordingDimension;

    std::optional<int64_t>                 mLocalSourceUniqueId;
    std::optional<std::array<uint8_t, 16>> mLocalSourceUuid;
    core::protocol::MinimalAddPlayerSpec   mLocalPlayerSpec{};
    std::string                            mLocalPlayerPayload;
    bool                                   mPendingLocalPlayerPoseRefresh{false};
    ports::LivePose                        mLastValidPose{};
    core::format::PlaybackSnapshotContext  mLatestSnapshotContext{};
    int                                    mTicksSinceLastRecordedMove{0};
    bool                                   mHasEmittedCameraInChunk{false};
    EmittedCameraState                     mLastEmittedCamera{};

    std::vector<core::format::SerializedPacket> mPendingObservedPackets;
    std::unordered_map<int32_t, uint64_t>       mRecordedGamePacketCounts;

    MemorySoundRecorder   mMemorySounds;
    ModDataRecorder       mModData;
    LocalViewTracker      mLocalView;
    EntityMovementTracker mEntityMovements;

    // Declared last so any async export finishes before other members are destroyed.
    std::thread mExportThread;
};

} // namespace playback::core::recording
