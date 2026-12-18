#pragma once

#include "playback/core/model/Vec3.h"
#include "playback/game/System.h"

namespace playback::game {

struct LaunchWorldRequest {
    std::string  worldName;
    std::string  levelId;
    std::int32_t initialDimensionId{0};
    bool         usePersistentChunks{false};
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

namespace world {

// Game thread only. Requests borrow arguments for the call; snapshots own all data.
// Launch and dimension change acknowledge admission. Wait for the ready session and use its
// new guard before accessing the world. Guarded operations fail before touching a stale world.
[[nodiscard]] Status launchReplayWorld(Context&, const LaunchWorldRequest& request);
[[nodiscard]] Status leaveReplayWorld(Context&, WorldGuard guard);
[[nodiscard]] Status changeDimension(Context&, WorldGuard guard, const DimensionChangeRequest& request);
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
