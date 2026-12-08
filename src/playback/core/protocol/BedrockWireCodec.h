#pragma once

#include "playback/core/protocol/ReplayIdentityConstants.h"

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace playback::core::protocol {

struct StartGameIdentity {
    int64_t  entityUniqueId{0};
    uint64_t runtimeId{0};
    int32_t  gameType{0};
    float    x{0.0f};
    float    y{0.0f};
    float    z{0.0f};
    float    pitch{0.0f};
    float    yaw{0.0f};
};

struct AddPlayerHeader {
    std::array<uint8_t, 16> uuid{};
    std::string             name;
    uint64_t                runtimeId{0};
    float                   x{0.0f};
    float                   y{0.0f};
    float                   z{0.0f};
    float                   pitch{0.0f};
    float                   yaw{0.0f};
    float                   headYaw{0.0f};
};

struct AddActorHeader {
    int64_t     uniqueId{0};
    uint64_t    runtimeId{0};
    std::string actorType;
    float       x{0.0f};
    float       y{0.0f};
    float       z{0.0f};
    float       pitch{0.0f};
    float       yaw{0.0f};
    float       headYaw{0.0f};
    float       bodyYaw{0.0f};
};

struct MinimalAddPlayerSpec {
    std::array<uint8_t, 16> uuid{kSyntheticRecordedPlayerUuid};
    std::string             name{"Player"};
    uint64_t                runtimeId{kRecordedPlayerRuntimeId};
    int64_t                 uniqueId{kRecordedPlayerUniqueId};
    float                   x{0.0f};
    float                   y{0.0f};
    float                   z{0.0f};
    float                   pitch{0.0f};
    float                   yaw{0.0f};
    float                   headYaw{0.0f};
    int32_t                 gameType{0};
    bool                    includePassengerOfBlockOptional{true};
};

struct PlayerListEntrySummary {
    std::array<uint8_t, 16> uuid{};
    int64_t                 uniqueId{0};
    std::string             name;
    bool                    isRemove{false};
};

[[nodiscard]] std::optional<StartGameIdentity> parseStartGameIdentity(std::string_view payload) noexcept;
[[nodiscard]] std::optional<AddPlayerHeader>   parseAddPlayerHeader(std::string_view payload) noexcept;
[[nodiscard]] std::optional<AddActorHeader>    parseAddActorHeader(std::string_view payload) noexcept;
[[nodiscard]] std::optional<int64_t>           parseRemoveActorUniqueId(std::string_view payload) noexcept;

[[nodiscard]] std::string encodeMinimalAddPlayer(MinimalAddPlayerSpec const& spec);

[[nodiscard]] std::vector<PlayerListEntrySummary> parsePlayerListHeaderEntries(std::string_view payload) noexcept;

[[nodiscard]] std::optional<std::string> remapPlayerListFirstEntry(
    std::string_view                       payload,
    std::optional<int64_t>                 matchUniqueId,
    std::optional<std::array<uint8_t, 16>> matchUuid,
    int64_t                                targetUniqueId,
    std::array<uint8_t, 16> const&         targetUuid
);

[[nodiscard]] std::string encodeMovePlayer(
    uint64_t runtimeId,
    float    x,
    float    y,
    float    z,
    float    pitch,
    float    yaw,
    float    headYaw,
    bool     onGround,
    uint64_t tick                        = 0,
    bool     teleport                    = true,
    bool     includeTeleportDataOptional = true
);

[[nodiscard]] std::string encodeMoveAbsoluteActor(
    uint64_t runtimeId,
    float    x,
    float    y,
    float    z,
    float    pitch,
    float    yaw,
    float    headYaw,
    bool     onGround,
    bool     teleport = true
);

} // namespace playback::core::protocol
