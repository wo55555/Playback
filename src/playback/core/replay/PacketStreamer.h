#pragma once

#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/model/BlockOverride.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/protocol/PacketModels.h"
#include "playback/core/replay/ReplayConfigPacketFilter.h"
#include "playback/core/replay/ReplayEntityRoster.h"
#include "playback/core/replay/WorldDriverTypes.h"
#include "playback/game/PlatformHost.h"
#include "playback/game/caps/TerrainAccessCap.h"
#include "playback/keyframe/CameraRenderState.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace playback::core::replay {
class ChunkInjectionQueue;

// Streams externally supplied replay packets and paces two-phase Void terrain injection.
class PacketStreamer {
public:
    static constexpr std::size_t kDefaultMaxNormalBatch   = 96u;
    static constexpr std::size_t kDefaultMaxSubChunkBatch = 32u;
    static constexpr int         kMaxInjectInFlight       = 2;
    static constexpr int         kMaxSubChunkWaves        = 12;

    struct DrainState {
        bool phase1Pending{false};
        bool queuedSubChunkRequestsPending{false};
        bool injectionQueuePending{false};

        [[nodiscard]] bool anyPending() const noexcept {
            return phase1Pending || queuedSubChunkRequestsPending || injectionQueuePending;
        }
    };

    struct SpawnAndCameraSeed {
        int32_t spawnX{0};
        int32_t spawnY{72};
        int32_t spawnZ{0};
        float   camX{0.0f};
        float   camY{73.62f};
        float   camZ{0.0f};
        float   camYaw{0.0f};
        float   camPitch{0.0f};
        float   camFov{70.0f};
    };

    // Indexed is terminal for cached snapshot originals; only client delivery produces Completed.
    enum class PacketTicketState : uint8_t { Pending, Completed, Rejected, Stale, Indexed };
    using PacketOutcome = std::shared_ptr<std::atomic<PacketTicketState>>;

    struct PacketTicket {
        uint64_t      generation{0};
        uint64_t      seq{0}; // Zero when returned before snapshot ordering.
        PacketOutcome outcome;

        [[nodiscard]] bool valid() const noexcept { return generation != 0 && outcome != nullptr; }
    };

    struct QueuedPacket {
        uint16_t                          packetId{0};
        std::string                       payload{};
        uint64_t                          postOrderSeq{0};
        PacketOutcome                     outcome{};
        uint64_t                          rosterTicket{0};
        bool                              isLocalPlayer{false};
        bool                              isConfiguration{false};
        std::vector<protocol::SubChunkCoord> subChunkCoords{};
    };

    using PresenceProbe = std::function<game::SubChunkPresence(game::WorldGuard, game::ColumnKey, int8_t)>;
    explicit PacketStreamer(game::IPlatformHost& host, PresenceProbe probe = {});
    explicit PacketStreamer(game::Context& context);
    ~PacketStreamer();

    PacketStreamer(PacketStreamer const&)            = delete;
    PacketStreamer& operator=(PacketStreamer const&) = delete;
    PacketStreamer(PacketStreamer&&)                 = delete;
    PacketStreamer& operator=(PacketStreamer&&)      = delete;

    // Static pure helpers
    [[nodiscard]] static bool shouldInjectReplayPacket(uint16_t packetId) noexcept;
    [[nodiscard]] static bool shouldInjectReplayPacket(uint16_t packetId, bool isSnapshot) noexcept;
    [[nodiscard]] static bool isChunkPacketId(uint16_t packetId) noexcept;
    [[nodiscard]] static bool isEntitySpawnPacketId(uint16_t packetId) noexcept;
    [[nodiscard]] static SpawnAndCameraSeed
    computeSafeSpawnAndInitialCamera(std::optional<format::PlaybackSnapshotContext> const& pose) noexcept;

    // Serialize producer operations from the driver. Receipts may arrive independently.
    void                             reset() noexcept;
    void                             configureArchive(ReplayArchiveContext const& archive);
    void                             invalidateGeneration() noexcept;
    void                             discardQueuedDispatches() noexcept;
    void                             setBlockOverrides(model::BlockOverrideSet overrides);
    void                             mergeCompatibilityStats(format::ReplayCompatibilityReport& report) const noexcept;
    [[nodiscard]] bool               hasInFlight() const noexcept;
    [[nodiscard]] ReplayEntityRoster roster() const;
    [[nodiscard]] std::optional<int> recordedHotbarSlot() const noexcept;
    [[nodiscard]] std::optional<uint8_t> hotbarSlotForRuntimeId(uint64_t runtimeId) const noexcept;
    // Native decoders report synchronously during applyPacket. Commit only after acceptance.
    static void observeEntityHotbarSlot(uint64_t runtimeId, uint8_t slot) noexcept;
    [[nodiscard]] uint64_t           entityBindingRevision() const noexcept;
    void                             injectConfigurationPackets(std::span<format::SerializedPacket const> packets);
    // Starts a fresh generation. Pass snapshot configuration here to order it with the snapshot.
    void injectSnapshotPackets(
        format::PlaybackSnapshotContext const&    context,
        std::span<format::SerializedPacket const> packets,
        std::span<format::SerializedPacket const> configuration = {}
    );
    std::optional<PacketTicket> injectGamePacket(
        uint16_t         packetId,
        std::string_view payload,
        bool             isLocalPlayer      = false,
        bool             bulkSeek           = false,
        bool             allowSeekParticles = false
    );
    std::optional<PacketTicket> enqueueTrackedPacket(
        uint16_t         packetId,
        std::string_view payload,
        bool             isConfiguration    = false,
        bool             isLocalPlayer      = false,
        bool             bulkSeek           = false,
        bool             allowSeekParticles = false
    );
    void supplyTerrainChunks(std::span<format::SerializedPacket const> packets);
    // Reports queue admission. Delivery is accounted per packet at dispatch time.
    bool supplyTerrainChunks(format::PersistentChunkColumn const& column);
    void bindNativeTerrain(ChunkInjectionQueue* queue, game::WorldGuard guard) noexcept;
    // Game-thread send hook only. Never probe native terrain here; unresolved requests need the normal tick.
    [[nodiscard]] bool tryQueueIndexedSubChunkRequest(std::string_view payload, int32_t dimension);
    // Poll requests and pump directly only from the game thread. drain advances one bounded batch.
    void tickSubChunkWaves(float dtSeconds);
    void pumpOnGameThread(
        game::WorldGuard                                     guard,
        bool                                                 canInject = true,
        std::optional<std::chrono::steady_clock::time_point> deadline  = std::nullopt
    );
    void pumpOnGameThread(
        bool                                                 canInject = true,
        std::optional<std::chrono::steady_clock::time_point> deadline  = std::nullopt
    );
    void dispatchInjectBatch(game::WorldGuard guard, bool canInject = true);
    void dispatchInjectBatch(bool canInject = true);
    bool drain(float dtSeconds = 0.05f, bool canInject = true);
    // External push-mode lifecycle (used when an external dispatcher feeds snapshots, packets, and entity moves)
    void               beginExternalStream() noexcept;
    void               endExternalStream() noexcept;
    [[nodiscard]] bool hasActiveStream() const noexcept;
    void beginExternalSnapshot(uint64_t currentSubChunkReqCount, format::PlaybackSnapshotContext const& ctx);
    [[nodiscard]] PacketTicketState packetTicketState(PacketTicket const& ticket) const noexcept;
    [[nodiscard]] bool              isPacketTicketCompleted(PacketTicket const& ticket) const noexcept;
    [[nodiscard]] bool              isPacketTicketStale(PacketTicket const& ticket) const noexcept;
    void                            endExternalSnapshot();
    void pushExternalEntityMoves(std::span<format::EntityMoveSample const> moves, int tick, bool snapTeleport);
    void setExternalAppliedTick(int tick) noexcept;

    void tickSubChunkWaves(
        float                        dtSeconds,
        uint64_t                     currentSubChunkReqCount,
        std::span<std::string const> pendingSubChunkRequests = {}
    );
    void clearAcceptedNativeEntities() noexcept;
    void resetDimensionScopedState(uint64_t currentSubChunkReqCount) noexcept;

    // Telemetry and state queries
    [[nodiscard]] std::size_t            pendingNormalCount() const noexcept;
    [[nodiscard]] std::size_t            pendingSubChunkCount() const noexcept;
    [[nodiscard]] DrainState             drainState() const noexcept;
    [[nodiscard]] bool                   hasPendingWork() const noexcept;
    [[nodiscard]] bool                   isSettled() const noexcept;
    [[nodiscard]] uint64_t               discardedSubChunkRequestCount() const noexcept;
    [[nodiscard]] std::size_t            deferredSnapshotSubChunkCount() const noexcept;
    [[nodiscard]] std::size_t            indexedSubChunkCount() const noexcept;
    [[nodiscard]] int                    subChunkWaveCount() const noexcept;
    [[nodiscard]] bool                   isInitialSnapshotDrained() const noexcept;
    [[nodiscard]] int                    appliedTick() const noexcept;
    [[nodiscard]] uint64_t               injectedOkCount() const noexcept;
    [[nodiscard]] uint64_t               injectedFailCount() const noexcept;
    void                                 resetInjectCounts() noexcept;
    [[nodiscard]] std::optional<int64_t> resolveSubjectRawId(std::string_view choice) const;

private:
    struct PacketEvent {
        uint16_t      packetId{};
        std::string   payload;
        bool          isSnapshot{};
        bool          isLocalPlayer{};
        bool          isConfiguration{};
        uint64_t      postOrderSeq{0};
        PacketOutcome outcome{};
    };

    struct InternalQueuedPacket {
        uint16_t      packetId{0};
        std::string   payload;
        bool          isInitialSnapshot{false};
        uint64_t      rosterTicket{0};
        uint64_t      postOrderSeq{0};
        PacketOutcome outcome{};
        bool          isLocalPlayer{false};
        bool          isConfiguration{false};
    };

    bool dispatchBatch(game::WorldGuard guard, bool canInject, bool direct);
    void resetStreamState(bool streamActive) noexcept;
    void resetSubChunkWaveState(uint64_t currentSubChunkReqCount) noexcept;
    void queueSubChunkRequest(std::string const& rawReq);
    void refreshMissingSections(protocol::DecodedSubChunkRequest const& request);
    void finishSubChunkResponse(QueuedPacket const& packet, bool accepted);
    bool discardUnserviceableRequest(protocol::DecodedSubChunkRequest const& request);
    void logUnmatchedSubChunkRequest(
        protocol::DecodedSubChunkRequest const&             decoded,
        std::vector<protocol::SubChunkRequestOffset> const& offsets
    );
    void                   applySnapshotContext(format::PlaybackSnapshotContext const& ctx) noexcept;
    [[nodiscard]] uint64_t currentStreamGeneration() const noexcept;
    void enqueueFilteredPackets(std::span<PacketEvent> events, bool isInitialSnapshot, bool deferSubChunks);
    void enqueueEntityMoves(
        std::span<format::EntityMoveSample const> moves,
        int                                       tick,
        bool                                      isInitialSnapshot,
        bool                                      snapTeleport
    );

    game::IPlatformHost&                   mHost;
    PresenceProbe                          mPresenceProbe;
    ChunkInjectionQueue*                   mNativeTerrain{}; // Driver-owned, game thread only.
    game::WorldGuard                       mNativeTerrainGuard{};
    ReplayConfigPacketFilter               mConfigFilter;
    bool                                   mCrossVersionMode{false};
    bool                                   mIncludeClientBiomeUpdate{false};
    uint8_t                                mStorageVersion{0};
    uint32_t                               mDroppedFrames{0};
    std::shared_ptr<std::atomic<bool>>     mAlive;
    std::shared_ptr<std::atomic<bool>>     mStreamActive;
    std::shared_ptr<std::atomic<uint64_t>> mStreamGeneration;
    uint64_t                               mNextPostOrderSeq{0};
    std::shared_ptr<std::atomic<int>>      mInjectInFlight;
    std::atomic<uint64_t>                  mInjectedOkCount{0};
    std::atomic<uint64_t>                  mInjectedFailCount{0};

    std::deque<InternalQueuedPacket>                                                             mPendingInjectQueue;
    std::vector<QueuedPacket>                                                                    mFallbackSubChunks;
    std::unordered_map<protocol::SubChunkCoord, protocol::SubChunkEntryData, protocol::SubChunkCoordHash> mSubChunkIndex;
    // Guard both sets with streamerLifetimeMutex across game-thread completion and stream resets.
    std::unordered_set<protocol::SubChunkCoord, protocol::SubChunkCoordHash> mAnsweredSubChunks;
    game::WorldGuard                                                   mAnsweredGuard{};
    decltype(mAnsweredSubChunks)                                       mPendingSubChunks;
    std::deque<protocol::DecodedSubChunkRequest>                          mQueuedSubChunkRequests;
    uint64_t                                                           mDiscardedSubChunkRequests{0};
    std::deque<QueuedPacket>                                           mPendingSubChunkQueue;
    uint64_t                                                           mSubChunkLastReqCount{0};
    int                                                                mSubChunkWaveCount{0};
    float                                                              mFallbackSubChunkTimerSec{0.0f};
    float                                                              mFallbackSubChunkWaitSec{0.0f};
    std::size_t                                                        mDeferredSnapshotSubChunkCount{0};
    bool                                                               mSnapshotLevelChunksDone{false};
    bool                                                               mPlayerSkinBatchPending{false};
    bool                                                               mSnapshotOrSeekPrimed{false};
    bool                                                               mInitialSnapshotQueued{false};
    bool                                                               mPhase1DoneLogged{false};
    bool                                                               mSubChunkDecodeFailedLogged{false};
    int                                                                mSubChunkUnmatchedDiagCount{0};
    std::size_t                                                        mInitialSnapshotRemaining{0};
    int                                                                mAppliedTick{0};
    bool                                                               mHasLatestPose{false};
    keyframe::CameraRenderState                                        mLatestPose{};
    mutable std::mutex                                                 mRosterMutex;
    // Guarded by mRosterMutex; callers must also synchronize stream state externally via the driver.
    ReplayEntityRoster                       mEntityRoster;
    std::unordered_map<std::string, int64_t> mPlayerUuidChoices;
    ReplayEntityRoster                       mAcceptedRoster;
    decltype(mPlayerUuidChoices)             mAcceptedPlayerUuidChoices;
    std::optional<int>                       mRecordedHotbarSlot;
    std::unordered_map<uint64_t, uint8_t>    mEntityHotbarSlots;
    protocol::ArmorWireMode                  mRecordedArmorMode{protocol::ArmorWireMode::Unknown};
    std::array<std::string, 5>               mRecordedArmorSlots{};
    bool                                     mHasRecordedArmor{false};
    uint64_t                                 mNativeWorldGeneration{1};
    std::atomic<bool>                        mHasBlockOverrides{false};
    model::BlockOverrideSet                  mBlockOverrides;

    // Seek and movement encoding need the speculative roster before injection completes.
    struct RosterChange {
        uint64_t                              ticket{};
        PacketEvent                           event{};
        std::vector<format::EntityMoveSample> moves;
    };
    struct RosterCheckpoint {
        ReplayEntityRoster           roster;
        decltype(mPlayerUuidChoices) choices;
        std::vector<RosterChange>    changes;
        std::size_t                  pending{};
    };
    std::optional<RosterCheckpoint> mRosterCheckpoint;
    uint64_t                        mNextRosterTicket{};
    void                      observeRosterMoves(std::span<format::EntityMoveSample const> moves, uint64_t ticket = 0);
    void                      finishRosterTicket(uint64_t ticket, bool accepted);
    void                      clearPendingQueuesLocked() noexcept;
    std::vector<QueuedPacket> takeInjectBatch(std::size_t maxNormal, std::size_t maxSubChunk);
    bool                      mExternalStreamActive{false};
    bool                      mInExternalSnapshot{false};
    bool                      mFirstExternalSnapshotDone{false};
    std::vector<PacketEvent>  mExternalSnapshotBuffer;
};

} // namespace playback::core::replay
