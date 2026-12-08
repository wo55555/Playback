#pragma once

#include "playback/core/format/PlaybackArchiveWriter.h"
#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/recording/PassiveWorldCache.h"
#include "playback/ports/IGameRuntime.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace playback::core::recording {

// Shared packet recording engine driven strictly through ports::IGameRuntime and platform ports.
class RecordingEngine {
public:
    using ThumbnailPngCaptureFn = std::function<std::vector<uint8_t>()>;

    explicit RecordingEngine(ports::IGameRuntime& runtime, std::filesystem::path replaysDirOverride = {});
    ~RecordingEngine();

    RecordingEngine(RecordingEngine const&)            = delete;
    RecordingEngine& operator=(RecordingEngine const&) = delete;
    RecordingEngine(RecordingEngine&&)                 = delete;
    RecordingEngine& operator=(RecordingEngine&&)      = delete;

    void setThumbnailCaptureCallback(ThumbnailPngCaptureFn fn);
    void setReplaysDirectory(std::filesystem::path dir);

    void attachPacketObserver();
    void detachPacketObserver();

    [[nodiscard]] bool startRecording(std::string* error = nullptr);
    [[nodiscard]] bool togglePause();
    [[nodiscard]] bool stopAndSave(std::filesystem::path* outSavedPath = nullptr, std::string* error = nullptr);
    [[nodiscard]] bool finishToPending(std::string* error = nullptr);
    [[nodiscard]] bool discard();
    bool               savePendingRecording(
                      std::string_view       customName,
                      std::filesystem::path* outSavedPath = nullptr,
                      std::string*           error        = nullptr
                  );
    bool discardPendingRecording();
    void onWorldExited();

    void onObservedPacket(uint16_t packetId, std::string payload);
    void onGameTick(int tickDelta, uint32_t packetsThisTick);
    void syncPassiveCapture(bool inWorld, bool replayActive);

    [[nodiscard]] bool                  isRecording() const noexcept;
    [[nodiscard]] bool                  isPaused() const noexcept;
    [[nodiscard]] bool                  hasPendingRecording() const noexcept;
    [[nodiscard]] std::string           pendingRecordingName() const;
    [[nodiscard]] int                   recordedTicks() const noexcept;
    [[nodiscard]] uint64_t              recordedPacketCount() const noexcept;
    [[nodiscard]] std::filesystem::path lastSavedPath() const;

private:
    bool stopAndFinalizeArchive(bool asPending, std::filesystem::path* outPath, std::string* error);
    bool savePendingRecordingImpl(std::string_view customName, std::filesystem::path* outSavedPath, std::string* error);
    void restorePassiveCaptureState();
    void applyPacketCaptureEnabled(bool enabled, bool force = false);
    void clearPendingStateLocked();
    void resetActiveRecordingStateLocked();

    ports::IGameRuntime&                   mRuntime;
    std::shared_ptr<std::atomic<bool>>     mAlive;
    mutable std::mutex                     mOpMutex;
    mutable std::mutex                     mMutex;
    mutable std::mutex                     mCaptureStateMutex;
    std::filesystem::path                  mReplaysDirOverride;
    ThumbnailPngCaptureFn                  mThumbnailCaptureFn;
    PassiveWorldCache                      mPassiveCache;
    core::format::PlaybackArchiveWriter    mArchiveWriter;
    std::string                            mCurrentDisplayName;
    std::filesystem::path                  mLastSavedPath;
    std::filesystem::path                  mPendingRecordPath;
    std::string                            mPendingRecordingName;
    std::atomic<bool>                      mHasPendingRecording{false};
    std::atomic<bool>                      mRecording{false};
    std::atomic<bool>                      mPaused{false};
    std::atomic<bool>                      mSaving{false};
    std::atomic<bool>                      mSuppressPassiveCapture{false};
    std::atomic<bool>                      mPacketCaptureEnabled{false};
    std::atomic<bool>                      mPassiveCacheNonEmpty{false};
    std::atomic<int>                       mRecordedTicks{0};
    std::atomic<uint64_t>                  mRecordedPacketCount{0};
    std::optional<int64_t>                 mLocalSourceUniqueId;
    std::optional<std::array<uint8_t, 16>> mLocalSourceUuid;
    bool                                   mHasLastRecordedMove{false};
    core::format::EntityMoveSample         mLastRecordedMove{};
    int                                    mTicksSinceLastRecordedMove{0};
    ports::LivePose                        mLastValidPose{};
    bool                                   mPendingLocalPlayerPoseRefresh{false};
    core::protocol::MinimalAddPlayerSpec   mLocalPlayerSpec{};
};

} // namespace playback::core::recording
