#pragma once
#include "playback/game/System.h"
#include "playback/core/protocol/WorldConfiguration.h"
#include "playback/core/recording/CaptureValues.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>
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
}
