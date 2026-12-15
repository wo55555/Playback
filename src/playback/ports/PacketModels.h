#pragma once

#include "playback/core/protocol/ReplayIdentityConstants.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace playback::core::format {
struct PersistentChunkColumn;
}

namespace playback::ports {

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

struct StartGameEnvironmentValues {
    bool  daylightLocked{false};
    bool  gameRuleDoDaylightCycle{true};
    bool  gameRuleDoWeatherCycle{true};
    float rainLevel{0.0f};
    float lightningLevel{0.0f};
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

struct MinimalAddPlayerSpec {
    std::array<uint8_t, 16> uuid{core::protocol::kSyntheticRecordedPlayerUuid};
    std::string             name{"Player"};
    uint64_t                runtimeId{core::protocol::kRecordedPlayerRuntimeId};
    int64_t                 uniqueId{core::protocol::kRecordedPlayerUniqueId};
    float                   x{0.0f};
    float                   y{0.0f};
    float                   z{0.0f};
    float                   pitch{0.0f};
    float                   yaw{0.0f};
    float                   headYaw{0.0f};
    int32_t                 gameType{0};
};

struct PlayerListEntrySummary {
    std::array<uint8_t, 16> uuid{};
    int64_t                 uniqueId{0};
    std::string             name;
    bool                    isRemove{false};
};

struct MovePlayerSpec {
    uint64_t runtimeId{0};
    float    x{0.0f};
    float    y{0.0f};
    float    z{0.0f};
    float    pitch{0.0f};
    float    yaw{0.0f};
    float    headYaw{0.0f};
    bool     onGround{false};
    uint64_t tick{0};
    bool     teleport{true};
};

struct MoveAbsoluteActorSpec {
    uint64_t runtimeId{0};
    float    x{0.0f};
    float    y{0.0f};
    float    z{0.0f};
    float    pitch{0.0f};
    float    yaw{0.0f};
    float    headYaw{0.0f};
    bool     onGround{false};
    bool     teleport{true};
};

struct SubChunkCoord {
    int32_t dimension{0};
    int32_t x{0};
    int32_t y{0};
    int32_t z{0};

    [[nodiscard]] constexpr bool operator==(SubChunkCoord const&) const noexcept = default;
};

struct SubChunkCoordHash {
    [[nodiscard]] std::size_t operator()(SubChunkCoord const& c) const noexcept {
        uint64_t h   = static_cast<uint32_t>(c.dimension);
        auto     mix = [&h](int32_t v) noexcept {
            h ^= static_cast<uint32_t>(v) + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
        };
        mix(c.x);
        mix(c.y);
        mix(c.z);
        return static_cast<std::size_t>(h);
    }
};

struct SubChunkRequestOffset {
    int8_t dx{0};
    int8_t dy{0};
    int8_t dz{0};
};

struct DecodedSubChunkRequest {
    int32_t                            dimension{0};
    int32_t                            centerX{0};
    int32_t                            centerY{0};
    int32_t                            centerZ{0};
    std::vector<SubChunkRequestOffset> offsets;
};

struct SubChunkEntryData {
    SubChunkCoord                          coord;
    uint8_t                                result{0};
    std::optional<std::string>             serializedSubChunk;
    uint8_t                                heightMapType{0};
    std::optional<std::array<int8_t, 256>> heightMapData;
    uint8_t                                renderHeightMapType{0};
    std::optional<std::array<int8_t, 256>> renderHeightMapData;
    std::optional<uint64_t>                blobId;
};

struct EncodedPersistentChunkPackets {
    std::string levelChunkPayload;
    std::string subChunkPayload; // Empty when the column has no subchunks.
};

} // namespace playback::ports
