#pragma once
#include "playback/game/System.h"
#include "playback/core/protocol/WorldConfiguration.h"
#include "playback/core/recording/CaptureValues.h"
#include "playback/core/replay/EntityRenderPoseStore.h"

#include <optional>
#include <span>
#include <vector>

namespace playback::game {
using Vec3 = core::model::Vec3;
using DimensionProfile = core::protocol::DimensionProfile;
using LaunchWorldRequest = core::protocol::LaunchWorldRequest;
using ColumnKey = std::pair<std::int32_t, std::int32_t>;
using ColumnState = core::recording::ColumnState;
using SerializedColumn = core::recording::SerializedColumn;
using ActorState = core::recording::LiveActorSnapshot;
using Packet = core::format::SerializedPacket;
struct ActorKey {
    std::int64_t uniqueId{};
    std::uint64_t runtimeId{};
    bool operator==(ActorKey const&) const = default;
};
enum class ActorDetail : std::uint8_t { Pose, WithSpawn };
struct WorldSample {
    std::int64_t timeOfDay{};
    float rainLevel{}, lightningLevel{};
    bool daylightCycle{true}, weatherCycle{true};
    std::optional<Vec3> observerFeet;
};
struct BlockPickResult {
    bool hit{};
    std::int32_t x{}, y{}, z{}, face{};
    Vec3 hitPos{};
};
struct DimensionChangeRequest { std::int32_t targetDimensionId{}; Vec3 spawnPos{}; };
enum class NativeProgress : std::uint8_t { Idle, Pending, Ready, Failed };
struct LaunchStatus { NativeProgress progress{}; std::string levelId, error; };
struct DimensionStatus {
    NativeProgress progress{};
    std::uint64_t sessionId{};
    std::int32_t targetDimensionId{};
    bool waitingForAck{};
    std::string error;
};
struct ColumnLease { Ticket id{}; WorldGuard guard{}; ColumnKey key{}; };
struct PersistentUpdates {
    std::vector<core::format::PersistentBlockUpdateEntry> blocks;
    std::vector<core::format::PersistentItemUpdateEntry> items;
};
namespace world {
// The sampler borrows the driver's store. Synchronize the entire call with replacement and removal.
void setEntityPoseSampler(Context&, core::replay::EntityPoseSampler) noexcept;
[[nodiscard]] Result<bool> isWorldReady(Context&, WorldGuard);
[[nodiscard]] Result<DimensionProfile> readDimensionProfile(Context&, WorldGuard);
[[nodiscard]] Result<std::optional<std::string>> readDimensionDefinitions(Context&, WorldGuard);
[[nodiscard]] Status installDimensionDefinition(Context&, WorldGuard, DimensionProfile const&);
[[nodiscard]] Status registerDimension(Context&, WorldGuard, DimensionProfile const&);
[[nodiscard]] Status launchReplayWorld(Context&, LaunchWorldRequest const&);
[[nodiscard]] Result<LaunchStatus> launchStatus(Context&);
[[nodiscard]] Status leaveReplayWorld(Context&, WorldGuard);
[[nodiscard]] Status changeDimension(Context&, WorldGuard, DimensionChangeRequest const&);
[[nodiscard]] Result<DimensionStatus> dimensionStatus(Context&);
void setReplayDefaultGameType(Context&, std::int32_t gameType) noexcept;
[[nodiscard]] Status applyPacket(Context&, WorldGuard, std::uint16_t id, std::string_view payload);
[[nodiscard]] Result<WorldSample> sampleWorld(Context&, WorldGuard);
[[nodiscard]] Result<BlockPickResult> pickBlock(Context&, WorldGuard, Vec3 start, Vec3 end);

[[nodiscard]] Result<std::vector<ColumnKey>> enumerateLoadedColumns(Context&, WorldGuard, ColumnKey center,
                                                                   std::int32_t radius);
[[nodiscard]] Result<ColumnState> readColumnState(Context&, WorldGuard, ColumnKey);
[[nodiscard]] Result<SerializedColumn> serializeColumn(Context&, WorldGuard, ColumnKey, bool persistent);
struct ActorCaptureOptions {
    std::span<ActorKey const> knownActors{};
    ActorKey                  excludeActor{};      // when non-zero (uniqueId != 0 || runtimeId != 0), omit matching actor from `actors`
    bool                      includeLocalActor{false};
    ActorDetail               localDetail{ActorDetail::Pose};
    ActorDetail               unknownDetail{ActorDetail::WithSpawn};
};

struct ActorCaptureBatch {
    std::vector<ActorState>   actors;
    std::optional<ActorState> localActor;
};

[[nodiscard]] Result<ActorCaptureBatch> captureActorStates(
    Context&,
    WorldGuard,
    ActorCaptureOptions const&
);
[[nodiscard]] Result<std::optional<ActorState>> readLocalActor(Context&, WorldGuard, ActorDetail);
[[nodiscard]] Result<std::vector<ActorKey>> enumerateActors(Context&, WorldGuard);
[[nodiscard]] Result<std::optional<ActorState>> readActorState(Context&, WorldGuard, ActorKey, ActorDetail);
[[nodiscard]] Result<std::vector<Packet>> readInventoryAndHud(Context&, WorldGuard, ActorKey);
[[nodiscard]] Result<std::string> serializeItemRegistry(Context&, WorldGuard);

[[nodiscard]] Status applyLevelChunk(Context&, WorldGuard, std::string_view payload);
[[nodiscard]] Status applySubChunk(Context&, WorldGuard, std::string_view payload);
[[nodiscard]] Status notifySubChunkLoaded(Context&, WorldGuard, ColumnKey, std::int8_t absoluteY);
[[nodiscard]] Status markChunkDirty(Context&, WorldGuard, ColumnKey);
[[nodiscard]] Result<ColumnLease> retainColumn(Context&, WorldGuard, ColumnKey);
[[nodiscard]] Status releaseColumn(Context&, ColumnLease const&);

[[nodiscard]] Status deleteReplayWorld(Context&, std::string_view levelId);
[[nodiscard]] Status retryDimensionChangeAck(Context&, WorldGuard);
[[nodiscard]] Result<PersistentUpdates> readPersistentUpdates(Context&, WorldGuard, std::uint16_t id,
                                                             std::string_view payload);
[[nodiscard]] Status applyPersistentBlockUpdates(Context&, WorldGuard,
                                                std::span<core::format::PersistentBlockUpdateEntry const>);
[[nodiscard]] Status applyPersistentItemUpdate(Context&, WorldGuard, core::format::PersistentItemUpdateEntry const&);
[[nodiscard]] Status applyEntityMoveSample(Context&, WorldGuard, core::format::EntityMoveSample const&);
[[nodiscard]] Status resetEntityInterpolation(Context&, WorldGuard, std::uint64_t runtimeId);
[[nodiscard]] Status holdItemUseBetweenTicks(Context&, WorldGuard);
}
}
