#pragma once

#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/recording/DeferredSensitivePacketQueue.h"
#include "playback/core/recording/EntityMovementTracker.h"
#include "playback/core/recording/PassiveWorldCache.h"
#include "playback/core/recording/RecordingTypes.h"
#include "playback/core/recording/TerrainPacketFilter.h"
#include "playback/game/Client.h"
#include "playback/game/World.h"
#include "playback/ports/PacketCodec.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace playback::core::recording {

class RecordingWorldCapture final {
public:
    explicit RecordingWorldCapture(game::Context& context);
    void setReplayModeProvider(std::function<bool()> fn);

    [[nodiscard]] RecordingCapabilities        capabilities() const noexcept;
    [[nodiscard]] static RecordingCapabilities capabilitiesFrom(game::CapabilitySnapshot const& snapshot) noexcept;
    [[nodiscard]] bool                         isReplayMode() const noexcept;
    [[nodiscard]] bool                         isInWorld() const noexcept;
    [[nodiscard]] bool                         isInWorldForThumbnail() const noexcept;
    [[nodiscard]] std::string                  currentWorldName() const;
    [[nodiscard]] RecordingViewRotation        readLocalViewRotation() const;
    [[nodiscard]] int                          localViewSampleRate() const noexcept;
    [[nodiscard]] RecordingDimensionInfo       currentDimension() const;
    [[nodiscard]] int64_t                      currentLocalPlayerRuntimeId() const;
    [[nodiscard]] LivePoseSample               readLivePose() const;

    void onRecordingPaused(bool paused);
    void setPacketCaptureEnabled(bool enabled);

    void onWorldSessionChanged(uint64_t worldSessionId);
    void onIdleObservedPacket(
        uint16_t                packetId,
        std::string             payload,
        std::optional<uint32_t> serializationMode = std::nullopt
    );
    void onPausedObservedPacket(
        uint16_t                packetId,
        std::string             payload,
        std::optional<uint32_t> serializationMode = std::nullopt
    );
    [[nodiscard]] bool filterObservedPacket(
        uint16_t                packetId,
        std::string&            payload,
        std::optional<uint32_t> serializationMode = std::nullopt
    );
    [[nodiscard]] TerrainFilterStats   terrainStats() const noexcept;
    [[nodiscard]] SensitivePacketStats sensitivePacketStats() const noexcept;
    void                               clearPassiveCache();
    [[nodiscard]] bool                 hasPassiveCacheData() const noexcept;

    [[nodiscard]] bool hasThumbnailProvider() const noexcept;
    void               requestThumbnailCapture(uint64_t sessionId);
    void               cancelThumbnailCapture(uint64_t sessionId);
    [[nodiscard]] bool saveCapturedThumbnailPng(uint64_t sessionId, std::filesystem::path const& outPath);

    void onRecordingStarted(std::filesystem::path const& stagingDir, RecordingSessionIdentity const& session);
    void onRecordingStopped();
    void onRecordingAborted();
    void onRecordingFailed(std::string_view reason);
    void onPendingRecordingDiscarded();
    void onSnapshotConfigurationPackets(std::vector<core::format::SerializedPacket> const& packets);
    [[nodiscard]] RecordingPackExportJob takePackExportJob();
    void                                 releaseWorkerPool();
    void                                 discardRotationSnapshot();

    [[nodiscard]] RecordingSnapshotStatus stepInitialSnapshot(
        RecordingSnapshotBundle& out,
        bool                     finishNow,
        bool                     pendingDimensionSnapshot,
        std::string*             error
    );

    [[nodiscard]] bool beginRotationSnapshot(std::string* error);
    [[nodiscard]] RecordingSnapshotStatus
    stepRotationSnapshot(RecordingSnapshotBundle& out, bool finalPass, std::string* error);

    [[nodiscard]] std::optional<int32_t> extractPacketDimension(uint16_t packetId, std::string_view payload) const;
    void                                 beginDimensionTransitionStaging(int32_t targetDimensionId);
    void                                 abortDimensionTransitionStaging();
    void partitionDimensionTransition(int32_t oldDimensionId, int32_t newDimensionId, bool keepOldPackets);
    void commitDimensionTransition(int32_t newDimensionId);
    void onDimensionChanged(int32_t oldDimensionId, int32_t newDimensionId);

    void flushDeferredTerrainBeforeTick(
        std::vector<core::format::SerializedPacket>& packets,
        std::vector<std::string>&                    persistentChunks
    );
    void collectPendingPacketsDelta(RecordingTickDelta& out);
    void collectTickStateDelta(RecordingTickDelta& out, LivePoseSample const* pinnedPose);
    void onChunkSnapshotCommitted(RecordingSnapshotBundle const& bundle);

private:
    void finishRecording(bool aborted);
    void drainTerrain();
    game::WorldSnapshotStepRequest
    makeSnapshotRequest(game::WorldGuard guard, int32_t dimensionId, bool finishNow, bool pendingDimensionSnapshot);
    void                    acceptSnapshot(game::WorldSnapshotStepRequest& request, RecordingSnapshotBundle& out);
    RecordingSnapshotStatus finishSnapshot(
        game::WorldSnapshotStepRequest&             request,
        game::Result<game::WorldSnapshotStepResult> result,
        RecordingSnapshotBundle&                    out,
        std::string*                                error
    );
    void                         collectPassiveMovementLocked(RecordingTickDelta& out, LivePoseSample const& pose);
    static constexpr std::size_t kMaxStagedPassiveChunks = 4096u;

    struct BuiltSnapshotSeed {
        core::format::PlaybackSnapshotContext context{};
        ports::MinimalAddPlayerSpec           localPlayerSpec{};
        std::string                           localPlayerPayload;
        bool                                  pendingLocalPlayerPoseRefresh{false};
    };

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

    [[nodiscard]] std::array<uint8_t, 16> const& activeTargetUuidLocked() const noexcept {
        return mActiveSessionIdentity.localPlayerTargetUuid;
    }

    void                                      refreshPassiveCacheNonEmptyLocked();
    void                                      syncWorldSessionLocked(uint64_t sessionId);
    void                                      resetLocalSourceLocked();
    [[nodiscard]] ports::LocalPlayerRemapSpec buildLocalPlayerRemapSpecLocked();
    void                                      refreshLocalSourceLocked();
    [[nodiscard]] BuiltSnapshotSeed
         buildSnapshotSeedLocked(int32_t dimensionId, game::SessionState const* runtimeDim, LivePoseSample const& pose);
    void seedLocalPlayerLocked(LivePoseSample const& livePose, game::SessionState const* runtimeDim = nullptr);
    void fillSnapshotBundleLocked(
        RecordingSnapshotBundle&                     out,
        core::format::PlaybackSnapshotContext const& context,
        std::string const&                           localPlayerPayload,
        std::optional<LivePoseSample> const&         sampledPose
    );

    game::Context&           mContext;
    mutable std::mutex       mMutex;
    bool                     mRecordingFinished{false};
    RecordingSessionIdentity mActiveSessionIdentity{0, core::protocol::kSyntheticRecordedPlayerUuid};
    struct ThumbnailCapture;
    std::shared_ptr<ThumbnailCapture> mThumbnail;
    uint64_t                          mThumbnailSessionId{0};
    std::function<bool()>             mReplayModeFn;

    PassiveWorldCache            mPassiveCache;
    TerrainFilterStats           mTerrainStats{};
    DeferredSensitivePacketQueue mDeferredSensitivePackets;
    DeferredSensitivePacketQueue mStagedSensitivePackets;
    uint64_t                     mSnapshotDroppedUnresolved{0};
    uint64_t                     mSnapshotDroppedFailed{0};
    std::atomic<bool>            mPassiveCacheNonEmpty{false};

    std::optional<int32_t>                      mStagedDimensionId;
    std::vector<core::format::SerializedPacket> mStagedPassiveChunks;
    struct TerrainBatch {
        std::vector<format::SerializedPacket> packets;
        std::vector<std::string>              persistentChunks;
    };
    std::map<int32_t, TerrainBatch> mReconstructedTerrain;

    EntityMovementTracker                  mEntityMovements;
    uint64_t                               mLocalSourceWorldSessionId{0};
    std::string                            mLocalSourceName;
    bool                                   mHandshakeRejected{false};
    std::optional<int64_t>                 mLocalSourceUniqueId;
    std::optional<uint64_t>                mLocalSourceRuntimeId;
    std::optional<std::array<uint8_t, 16>> mLocalSourceUuid;
    ports::MinimalAddPlayerSpec            mLocalPlayerSpec{};
    std::string                            mLocalPlayerPayload;
    bool                                   mPendingLocalPlayerPoseRefresh{false};
    LivePoseSample                         mLastValidPose{};
    core::format::PlaybackSnapshotContext  mLatestSnapshotContext{};
    int                                    mTicksSinceLastRecordedMove{0};
    bool                                   mHasEmittedCameraInChunk{false};
    bool                                   mRejectedSeedPoseLogged{false};
    EmittedCameraState                     mLastEmittedCamera{};
    int32_t                                mCurrentDimensionId{0};
};

} // namespace playback::core::recording
