#pragma once

#include "playback/core/model/Vec3.h"
#include "playback/game/System.h"
#include <optional>

namespace playback::game {

struct LaunchWorldRequest {
    std::string  worldName;
    std::string  levelId;
    std::int32_t initialDimensionId{0};
    bool         usePersistentChunks{false};
    std::string  replayFilePath{};
    std::int32_t spawnX{0};
    std::int32_t spawnY{80};
    std::int32_t spawnZ{0};
    std::int32_t worldTime{1000};
    std::int64_t seed{0};
    bool         voidGenerator{true};
    std::int32_t networkVersion{0};
    bool         enableServerResourcePacks{false};
};

struct DimensionChangeRequest {
    std::int32_t      targetDimensionId{0};
    core::model::Vec3 spawnPos{};
};

struct SubChunkPayload {
    std::int32_t              dimensionId{0};
    std::int32_t              chunkX{0};
    std::int32_t              chunkZ{0};
    std::int8_t               subChunkY{0};
    std::vector<std::uint8_t> serializedBytes;
    std::vector<std::uint8_t> heightMapBytes;
};

struct LiveActorSnapshot {
    std::int64_t      uniqueId{0};
    std::uint64_t     runtimeId{0};
    std::int32_t      dimensionId{0};
    std::string       typeId;
    std::string       displayName;
    core::model::Vec3 position{};
    float             yaw{0.0f};
    float             pitch{0.0f};
    float             headYaw{0.0f};
    bool              isPlayer{false};
};

struct LiveWorldSnapshot {
    WorldGuard                     guard{};
    std::vector<std::uint8_t>      startGameBytes;
    std::vector<std::uint8_t>      blockRegistryBytes;
    std::vector<std::uint8_t>      itemRegistryBytes;
    std::vector<SubChunkPayload>   subChunks;
    std::vector<LiveActorSnapshot> actors;
};

struct BlockPickResult {
    bool              hit{false};
    std::int32_t      x{0};
    std::int32_t      y{0};
    std::int32_t      z{0};
    std::int32_t      face{0};
    core::model::Vec3 hitPos{};
};

struct ActorPoseSample {
    float x{};
    float y{70.0f};
    float z{};
    float yaw{};
    float pitch{};
    float fov{70.0f};
    bool  valid{};
    bool  hasPosition{};
    bool  hasRotation{};
    bool  hasFov{};
    bool  hasGrounded{};
    bool  onGround{true};
};

struct SerializedPacketData {
    std::uint16_t                packetId{};
    std::string                  payload;
    std::optional<std::uint32_t> serializationMode{};
};

struct LocalPlayerRemapData {
    std::optional<std::int64_t>  sourceUniqueId;
    std::optional<std::uint64_t> sourceRuntimeId;
    std::optional<UuidBytes>     sourceUuid;
    std::int64_t                 targetUniqueId{};
    std::uint64_t                targetRuntimeId{};
    UuidBytes                    targetUuid{};
};

struct RecordingSessionInfo {
    std::uint64_t sessionId{};
    UuidBytes     localPlayerTargetUuid{};
    bool          operator==(const RecordingSessionInfo&) const = default;
};

enum class RecordingStopKind : std::uint8_t { Stopped, Aborted, Discarded };
enum class WorldSnapshotStatus : std::uint8_t { Ready, Pending, NotReady, Failed };

struct SnapshotContextData {
    static constexpr std::int32_t FormatVersion = 1;
    std::int32_t                  dimensionId{};
    std::int32_t                  dimensionMinHeight{};
    std::int32_t                  dimensionMaxHeight{};
    float                         x{};
    float                         y{};
    float                         z{};
    float                         yaw{};
    float                         pitch{};
    float                         cameraOffsetX{};
    float                         cameraOffsetY{};
    float                         cameraOffsetZ{};
    float                         fov{};
    bool                          hasView{};
    float                         viewX{};
    float                         viewY{};
    float                         viewZ{};
    float                         viewYaw{};
    float                         viewPitch{};
    std::string                   dimensionName;
    bool                          degradedDimensionRange{};
};

struct WorldSnapshotStepRequest {
    bool                              finishNow{};
    bool                              pendingDimensionSnapshot{};
    std::int32_t                      dimensionId{};
    RecordingSessionInfo              session{};
    LocalPlayerRemapData              remapSpec{};
    std::vector<SerializedPacketData> configurationPackets;
};

struct WorldSnapshotStepResult {
    WorldSnapshotStatus               status{WorldSnapshotStatus::NotReady};
    std::string                       error;
    SnapshotContextData               context{};
    std::vector<SerializedPacketData> configurationPackets;
    std::vector<SerializedPacketData> levelChunkPackets;
    std::vector<SerializedPacketData> subChunkPackets;
    std::vector<std::string>          persistentChunks;
    std::vector<SerializedPacketData> entityPackets;
    std::optional<std::string>        localPlayerPayload;
    std::int32_t                      dimensionId{};
    bool                              degradedDimensionRange{};
    std::optional<ActorPoseSample>    sampledPose;
};

enum class TerrainCaptureDisposition : std::uint8_t {
    NotHandled,
    DeferredForReconstruction,
    ReconstructedImmediate,
    Failed
};
struct TerrainCaptureOutput {
    TerrainCaptureDisposition         disposition{TerrainCaptureDisposition::NotHandled};
    std::vector<SerializedPacketData> packets;
    std::vector<std::string>          persistentChunks;
};

struct EntityMoveSampleData {
    std::int64_t actorUniqueId{};
    float        x{};
    float        y{};
    float        z{};
    float        pitch{};
    float        yaw{};
    float        headYaw{};
    float        bodyYaw{};
    bool         onGround{};
    bool         isPlayer{};
};

struct PersistentBlockUpdateData {
    std::int32_t  x{};
    std::int32_t  y{};
    std::int32_t  z{};
    std::uint32_t layer{};
    std::string   blockNbt;
};

enum class PersistentItemSlotKind : std::uint8_t {
    MainHand,
    Offhand,
    ArmorHead,
    ArmorChest,
    ArmorLegs,
    ArmorFeet,
    ArmorBody
};
struct PersistentItemUpdateData {
    std::int64_t           actorUniqueId{};
    std::uint64_t          actorRuntimeId{};
    PersistentItemSlotKind slot{PersistentItemSlotKind::MainHand};
    bool                   wasNonEmpty{};
    std::string            itemNbt;
};

struct RecordingTickDeltaData {
    struct CameraSample {
        float offsetX{};
        float offsetY{};
        float offsetZ{};
        float fov{70.0f};
        bool  hasView{};
        float viewX{};
        float viewY{};
        float viewZ{};
        float viewYaw{};
        float viewPitch{};
    };
    std::string                            failure;
    std::vector<SerializedPacketData>      packets;
    std::vector<EntityMoveSampleData>      entityMoves;
    std::optional<CameraSample>            cameraSample;
    std::vector<std::string>               persistentChunks;
    std::vector<PersistentBlockUpdateData> persistentBlockUpdates;
    std::optional<std::int32_t>            persistentBlockDimension;
    std::vector<PersistentItemUpdateData>  persistentItemUpdates;
};

namespace world {

enum class LaunchWorldOutcome : std::uint8_t { Idle, Pending, Ready, Failed };
struct LaunchWorldStatus {
    LaunchWorldOutcome outcome{LaunchWorldOutcome::Idle};
    std::string        error;
    std::string        levelId;
};

struct DimensionChangeStatus {
    bool          pending{false};
    bool          completed{false};
    bool          failed{false};
    bool          waitingForAck{false};
    std::uint64_t generation{0};
    std::int32_t  targetDimensionId{0};
    std::string   error;
};

enum class ChunkDrainStatus : std::uint8_t {
    Idle,
    Completed,
    CompletedYieldOneTick,
    StreamingContinue,
    HoldsReplay,
    Failed
};

// Live reads validate the current guard. Cleanup and cache operations remain usable after world leave.
[[nodiscard]] Status beginRecordingSession(Context&, const RecordingSessionInfo& session);
[[nodiscard]] Status endRecordingSession(Context&, RecordingStopKind kind);
[[nodiscard]] Result<std::optional<SerializedPacketData>> synthesizeItemRegistryPacket(Context&, WorldGuard guard);
[[nodiscard]] Result<WorldSnapshotStepResult>
                     stepInitialWorldSnapshot(Context&, WorldGuard guard, const WorldSnapshotStepRequest& request);
[[nodiscard]] Status beginRotationWorldSnapshot(Context&, WorldGuard guard, const WorldSnapshotStepRequest& request);
[[nodiscard]] Result<WorldSnapshotStepResult>
stepRotationWorldSnapshot(Context&, WorldGuard guard, const WorldSnapshotStepRequest& request, bool finalPass);
[[nodiscard]] Status discardRotationWorldSnapshot(Context&);
[[nodiscard]] Status notifySnapshotCommitted(Context&, const WorldSnapshotStepResult& snapshot);
[[nodiscard]] Status releaseSnapshotWorkers(Context&);
[[nodiscard]] Status markSnapshotColumnsDirty(Context&, std::uint16_t packetId, std::string_view payload);
[[nodiscard]] Status invalidateSnapshotCache(Context&);
[[nodiscard]] Status notifyWorldSessionChanged(Context&, std::uint64_t worldSessionId);
[[nodiscard]] Status notifyDimensionChanged(Context&, std::int32_t oldDimensionId, std::int32_t newDimensionId);
[[nodiscard]] Result<TerrainCaptureOutput> handleTerrainCapturePacket(
    Context&,
    std::uint16_t               packetId,
    std::string_view            payload,
    std::optional<std::int32_t> stagedDimensionId
);
[[nodiscard]] Result<TerrainCaptureOutput> drainReconstructedTerrain(Context&);
[[nodiscard]] Status                       stageTerrainDimensionTransition(Context&, std::int32_t targetDimensionId);
[[nodiscard]] Status                       abortTerrainDimensionStaging(Context&);
[[nodiscard]] Status commitTerrainDimensionTransition(Context&, std::int32_t confirmedDimensionId);
[[nodiscard]] Status clearTerrainCapture(Context&);
[[nodiscard]] Status observePacketForEntityUpdates(
    Context&,
    std::uint16_t               packetId,
    std::string_view            payload,
    std::int32_t                dimensionId,
    const LocalPlayerRemapData& remapSpec,
    std::optional<std::int32_t> stagedDimensionId
);
[[nodiscard]] Status promoteStagedEntityUpdates(Context&, std::int32_t confirmedDimensionId);
[[nodiscard]] Status discardStagedEntityUpdates(Context&, std::optional<std::int32_t> onlyDimensionId);
[[nodiscard]] Status clearEntitySamplingCaches(Context&);
[[nodiscard]] Result<RecordingTickDeltaData> drainPersistentEntityUpdates(Context&);
[[nodiscard]] Result<RecordingTickDeltaData> collectLiveEntityDelta(
    Context&,
    WorldGuard                  guard,
    const ActorPoseSample*      pinnedPose,
    const LocalPlayerRemapData& remapSpec
);

// Game thread only. Requests borrow arguments for the call; snapshots own all data.
// Launch and dimension change acknowledge admission. Wait for the ready session and use its
// new guard before accessing the world. Guarded operations fail before touching a stale world.
[[nodiscard]] Status                launchReplayWorld(Context&, const LaunchWorldRequest& request);
[[nodiscard]] LaunchWorldStatus     launchWorldStatus(Context&);
[[nodiscard]] Status                cancelWorldLaunch(Context&);
[[nodiscard]] Status                deleteReplayWorld(Context&, std::string_view levelId);
[[nodiscard]] Status                leaveReplayWorld(Context&, WorldGuard guard);
[[nodiscard]] Status                changeDimension(Context&, WorldGuard guard, const DimensionChangeRequest& request);
[[nodiscard]] DimensionChangeStatus dimensionChangeStatus(Context&);
[[nodiscard]] Status                retryDimensionChangeAck(Context&, WorldGuard guard);
[[nodiscard]] Status                cancelDimensionChange(Context&);

[[nodiscard]] Status applyPersistentBlockUpdates(
    Context&,
    WorldGuard                                    guard,
    std::int32_t                                  dimensionId,
    const std::vector<PersistentBlockUpdateData>& updates
);
[[nodiscard]] Status
applyPersistentItemUpdate(Context&, WorldGuard guard, std::int32_t dimensionId, const PersistentItemUpdateData& update);
[[nodiscard]] Status applyEntityMoveSample(Context&, WorldGuard guard, const EntityMoveSampleData& sample);
[[nodiscard]] Status enqueueNativeSubChunkInjection(
    Context&,
    WorldGuard                        guard,
    std::int32_t                      dimensionId,
    std::vector<SerializedPacketData> packets,
    bool                              isSnapshot
);
[[nodiscard]] ChunkDrainStatus
                   drainNativeChunkInjection(Context&, std::optional<std::int64_t> deadlineSteadyNs, bool isExportSeek);
[[nodiscard]] bool chunkInjectionHoldsReplay(Context&);
[[nodiscard]] bool isChunkInjectionSettled(Context&);
[[nodiscard]] Status flushNativeLandingChunks(Context&, WorldGuard guard);
[[nodiscard]] Status cancelNativeChunkInjection(Context&);
[[nodiscard]] Status resetReplayWorldState(Context&);
[[nodiscard]] Status holdItemUseBetweenTicks(Context&, WorldGuard guard);
[[nodiscard]] Status setSeekBulkCatchUp(Context&, bool active);

[[nodiscard]] Status injectSubChunk(Context&, WorldGuard guard, const SubChunkPayload& payload);
[[nodiscard]] Status notifySubChunkRequestManager(
    Context&,
    WorldGuard   guard,
    std::int32_t chunkX,
    std::int32_t chunkZ,
    std::int8_t  subChunkY
);
[[nodiscard]] Status markChunkDirty(Context&, WorldGuard guard, std::int32_t chunkX, std::int32_t chunkZ);
[[nodiscard]] Result<LiveWorldSnapshot>              captureLiveWorldSnapshot(Context&, WorldGuard guard);
[[nodiscard]] Result<std::vector<LiveActorSnapshot>> enumerateLiveActors(Context&, WorldGuard guard);
[[nodiscard]] Status resetEntityInterpolation(Context&, WorldGuard guard, std::uint64_t runtimeId);

// Pick the segment in world coordinates. Busy means pending; a miss is a successful result.
// Poll consumes one terminal result. Completion, eviction or cancellation settles the ticket
// independently of polling; drainTasks cancels outstanding picks on shutdown.
[[nodiscard]] Result<Ticket>
requestBlockPick(Context&, WorldGuard guard, core::model::Vec3 start, core::model::Vec3 end);
[[nodiscard]] Result<BlockPickResult> pollBlockPickResult(Context&, Ticket ticket);

// The guard selects the dimension. An unavailable codec fails before any persistent write.
[[nodiscard]] Status writePersistentChunk(Context&, WorldGuard guard, const SubChunkPayload& payload);
[[nodiscard]] Result<SubChunkPayload>
readPersistentChunk(Context&, WorldGuard guard, std::int32_t chunkX, std::int32_t chunkZ, std::int8_t subChunkY);

} // namespace world
} // namespace playback::game
