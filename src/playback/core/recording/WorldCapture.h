#pragma once

#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/recording/DeferredSensitivePacketQueue.h"
#include "playback/core/recording/PassiveWorldCache.h"
#include "playback/core/recording/RecordingTypes.h"
#include "playback/core/recording/TerrainPacketFilter.h"
#include "playback/game/PlatformHost.h"
#include "playback/game/caps/ActorAccessCap.h"
#include "playback/game/caps/SessionCap.h"
#include "playback/game/caps/WorldTypes.h"

#include "playback/core/recording/EntityDeltaTracker.h"
#include "playback/core/recording/RecordingCameraSampler.h"
#include "playback/core/recording/SnapshotStepper.h"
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
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace playback::core::recording {

class WorldCapture final {
public:
    using CapabilityReader = std::function<game::CapabilitySnapshot(game::Context&)>;
    explicit WorldCapture(game::IPlatformHost& host, CapabilityReader readCapabilities = {});
    explicit WorldCapture(game::Context& context, CapabilityReader readCapabilities = {});

    [[nodiscard]] game::IPlatformHost& host() noexcept { return mHost; }
    [[nodiscard]] game::Context& context() noexcept { return mHost.context(); }

    [[nodiscard]] RecordingCapabilities        capabilities() const noexcept;
    [[nodiscard]] static RecordingCapabilities capabilitiesFrom(game::CapabilitySnapshot const& snapshot) noexcept;
    [[nodiscard]] RecordingViewRotation        readLocalViewRotation() const;
    [[nodiscard]] RecordingDimensionInfo       currentDimension() const;
    [[nodiscard]] int64_t                      currentLocalPlayerRuntimeId() const;
    [[nodiscard]] LivePoseSample               readLivePose() const;


    void onWorldSessionChanged(game::WorldGuard guard);
    void onPassiveObservedPacket(
        uint16_t                packetId,
        std::string             payload,
        std::optional<uint32_t> serializationMode = std::nullopt
    );
    void onPassiveObservedPacket(
        uint16_t                  packetId,
        std::string               payload,
        std::optional<uint32_t>   serializationMode,
        game::SessionState const& state
    );
    [[nodiscard]] bool filterObservedPacket(
        uint16_t                packetId,
        std::string&            payload,
        std::optional<uint32_t> serializationMode = std::nullopt
    );
    [[nodiscard]] bool filterObservedPacket(
        uint16_t                  packetId,
        std::string&              payload,
        std::optional<uint32_t>   serializationMode,
        game::SessionState const& state
    );
    [[nodiscard]] TerrainFilterStats   terrainStats() const noexcept;
    [[nodiscard]] SensitivePacketStats sensitivePacketStats() const noexcept;
    void                               clearPassiveCache();
    [[nodiscard]] bool                 hasPassiveCacheData() const noexcept;

    [[nodiscard]] bool hasThumbnailProvider(bool refreshIfMissing = true) const noexcept;
    bool               requestThumbnailCapture(uint64_t sessionId);
    void               cancelThumbnailCapture(uint64_t sessionId);
    [[nodiscard]] bool saveCapturedThumbnailPng(uint64_t sessionId, std::filesystem::path const& outPath);

    void onRecordingStarted(game::SessionState const& state, RecordingSessionIdentity const& session);
    void onRecordingStopped();
    void onRecordingAborted();
    void onRecordingFailed(std::string_view reason);
    void onPendingRecordingDiscarded();
    [[nodiscard]] RecordingPackExportJob takePackExportJob();
    void                                 discardRotationSnapshot();

    [[nodiscard]] WorldSnapshotStepResult stepInitialSnapshot(bool finishNow, bool pendingDimensionSnapshot);
    [[nodiscard]] bool                    beginRotationSnapshot(std::string* error);
    [[nodiscard]] WorldSnapshotStepResult stepRotationSnapshot(bool finalPass);
    void                                  drainTerrain(bool finish = false);
    [[nodiscard]] std::optional<int32_t>  extractPacketDimension(uint16_t packetId, std::string_view payload) const;
    void                                  beginDimensionTransitionStaging(int32_t targetDimensionId);
    void                                  abortDimensionTransitionStaging();
    void partitionDimensionTransition(int32_t oldDimensionId, int32_t newDimensionId, bool keepOldPackets);
    void commitDimensionTransition(int32_t newDimensionId);
    void onDimensionChanged(int32_t oldDimensionId, int32_t newDimensionId);

    void flushDeferredTerrainBeforeTick(
        std::vector<core::format::SerializedPacket>& packets,
        std::vector<std::string>&                    persistentChunks
    );
    void collectPendingPacketsDelta(RecordingTickDelta& out);
    void collectTickStateDelta(RecordingTickDelta& out, LivePoseSample const* pinnedPose);
    void discardTickActorBatch() noexcept;
    void onChunkSnapshotCommitted(WorldSnapshotStepResult const& bundle);

private:
    game::CapabilityBits     refreshCapabilities() const;
    void                     finishRecording(bool aborted);
    WorldSnapshotStepRequest makeSnapshotRequest(
        game::SessionState const&,
        bool finishNow,
        bool pendingDimensionSnapshot
    );
    WorldSnapshotStepResult              stepSnapshot(bool rotation, bool finishNow, bool pendingDimensionSnapshot);
    std::optional<RecordingCameraSample> sampleCamera(game::WorldGuard, LivePoseSample const*, bool snapshot);
    void                                 observeConfiguration(uint16_t, std::string_view);
    void                                 observeColumns(uint16_t, std::string_view);
    static constexpr std::size_t         kMaxStagedPassiveChunks = 4096u;

    [[nodiscard]] std::array<uint8_t, 16> const& activeTargetUuidLocked() const noexcept {
        return mActiveSessionIdentity.localPlayerTargetUuid;
    }

    void                                         refreshPassiveCacheNonEmptyLocked();
    void                                         syncWorldSessionLocked(game::WorldGuard guard);
    void                                         resetCaptureCachesLocked();
    void                                         resetLocalSourceLocked();
    [[nodiscard]] protocol::LocalPlayerRemapSpec buildLocalPlayerRemapSpecLocked(game::SessionState const& state);
    protocol::LocalPlayerRemapSpec collectPendingPacketsDelta(RecordingTickDelta&, game::SessionState const&);
    protocol::LocalPlayerRemapSpec flushDeferredTerrainBeforeTick(
        std::vector<format::SerializedPacket>&,
        std::vector<std::string>&,
        game::SessionState const&
    );
    game::IPlatformHost&                         mHost;
    CapabilityReader                             mReadCapabilities;
    SnapshotStepper                              mSnapshots;
    TerrainReconstruction                        mTerrain;
    EntityDeltaTracker                           mEntities;
    RecordingCameraSampler                       mCamera;
    protocol::WorldConfigurationStore            mConfig;
    std::vector<game::ResourcePackEntry>         mPacks;
    std::set<std::string>                        mAnnouncedPacks;
    std::map<int32_t, std::set<game::ColumnKey>> mObservedColumns;
    std::vector<game::ActorKey>                  mKnownActorKeys;
    struct LocalSelection {
        game::WorldGuard guard{};
        game::ActorKey   actor{};
        int              slot{-1};

        int previous(game::WorldGuard world, game::ActorKey key) const noexcept {
            return guard == world && actor == key ? slot : -1;
        }
    } mLocalSelection;
    struct LocalHudState {
        static constexpr std::size_t kInventorySlots = 36;
        static constexpr std::size_t kArmorSlots     = 4;
        static constexpr std::size_t kOffhandSlots   = 1;
        static constexpr std::size_t kSlotCount      = kInventorySlots + kArmorSlots + kOffhandSlots;

        game::WorldGuard                                    guard{};
        game::ActorKey                                      actor{};
        std::array<std::optional<std::string>, kSlotCount>  slots{};
        std::array<std::optional<std::string>, 3>           rawContent{}; // fallback for unparsed InventoryContent(49): 0, 119, 120
        std::optional<std::string>                          mainHandEquipment;
        std::optional<std::string>                          offhandEquipment;
        std::optional<std::string>                          armorEquipment;

        void reset() noexcept {
            guard = {};
            actor = {};
            slots.fill(std::nullopt);
            rawContent.fill(std::nullopt);
            mainHandEquipment.reset();
            offhandEquipment.reset();
            armorEquipment.reset();
        }
        [[nodiscard]] bool matches(game::WorldGuard world, game::ActorKey key) const noexcept {
            return guard == world && actor == key;
        }
    } mLocalHud;
    void seedLocalHudLocked(
        game::WorldGuard                             guard,
        game::ActorKey                               actor,
        std::vector<format::SerializedPacket> const& packets,
        uint64_t                                     targetRuntimeId
    );
    std::optional<int> mLastLocalPlayerSwingTime;
    struct TickActorBatch {
        game::WorldGuard               guard;
        game::world::ActorCaptureBatch batch;
    };
    std::optional<TickActorBatch> mTickActorBatchCache;
    std::string                                  mFailure;
    bool                                         mPersistent{};
    struct CaptureFlags {
        bool mCachedPersistentBlocks{}, mCachedPersistentItems{}, mCachedFrameCapture{}, mCachedWorldSnapshot{};
    };
    mutable std::atomic<CaptureFlags>            mCaptureFlags{};
    std::atomic_bool                             mRecordingActive{};
    mutable std::mutex                           mMutex;
    bool                                         mRecordingFinished{false};
    RecordingSessionIdentity mActiveSessionIdentity{0, core::protocol::kSyntheticRecordedPlayerUuid};
    struct ThumbnailCapture;
    std::shared_ptr<ThumbnailCapture> mThumbnail;
    uint64_t                          mThumbnailSessionId{0};

    PassiveWorldCache            mPassiveCache;
    TerrainFilterStats           mTerrainStats{};
    DeferredSensitivePacketQueue mDeferredSensitivePackets;
    DeferredSensitivePacketQueue mStagedSensitivePackets;
    uint64_t                     mSnapshotDroppedUnresolved{0};
    uint64_t                     mSnapshotDroppedFailed{0};
    std::atomic<bool>            mPassiveCacheNonEmpty{false};

    std::optional<int32_t>    mStagedDimensionId;
    std::set<game::ColumnKey> mStagedColumns;
    struct TerrainBatch {
        std::vector<format::SerializedPacket> packets;
        std::vector<std::string>              persistentChunks;
    };
    std::map<int32_t, TerrainBatch> mReconstructedTerrain;

    uint64_t                               mLocalSourceWorldSessionId{0};
    std::string                            mLocalSourceName;
    bool                                   mHandshakeRejected{false};
    std::optional<int64_t>                 mLocalSourceUniqueId;
    std::optional<uint64_t>                mLocalSourceRuntimeId;
    std::optional<std::array<uint8_t, 16>> mLocalSourceUuid;
    int32_t                                mCurrentDimensionId{0};
};

} // namespace playback::core::recording
