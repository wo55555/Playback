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

struct StartGameEnvironmentValues {
    bool    daylightLocked{false};
    bool    gameRuleDoDaylightCycle{true};
    bool    gameRuleDoWeatherCycle{true};
    float   rainLevel{0.0f};
    float   lightningLevel{0.0f};
    int64_t randomSeed{0};
    int32_t worldDefaultGameType{-1};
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

struct LocalPlayerRemapSpec {
    std::optional<int64_t>                 sourceUniqueId;
    std::optional<uint64_t>                sourceRuntimeId;
    std::optional<std::array<uint8_t, 16>> sourceUuid;
    int64_t                                targetUniqueId{0};
    uint64_t                               targetRuntimeId{0};
    std::array<uint8_t, 16>                targetUuid{};

    [[nodiscard]] bool hasAnySource() const noexcept {
        return sourceUniqueId.has_value() || sourceRuntimeId.has_value() || sourceUuid.has_value();
    }
};

enum class LocalPlayerRemapStatus : uint8_t {
    NotApplicable,
    SourceUnresolved,
    NotMatched,
    Remapped,
    Unsupported,
    Failed,
};

struct LocalPlayerRemapResult {
    LocalPlayerRemapStatus status{LocalPlayerRemapStatus::NotMatched};
    std::string            payload;

    [[nodiscard]] bool remapped() const noexcept { return status == LocalPlayerRemapStatus::Remapped; }
    [[nodiscard]] bool notApplicable() const noexcept { return status == LocalPlayerRemapStatus::NotApplicable; }
    [[nodiscard]] bool sourceUnresolved() const noexcept { return status == LocalPlayerRemapStatus::SourceUnresolved; }
    [[nodiscard]] bool unsupported() const noexcept { return status == LocalPlayerRemapStatus::Unsupported; }
    [[nodiscard]] bool failed() const noexcept {
        return status == LocalPlayerRemapStatus::Failed || status == LocalPlayerRemapStatus::Unsupported;
    }
};

enum class PacketTransformStatus : uint8_t {
    Unchanged,
    Changed,
    Invalid,
    Unsupported,
};

struct PacketTransformResult {
    PacketTransformStatus status{PacketTransformStatus::Unchanged};
    std::string           payload;

    [[nodiscard]] bool changed() const noexcept { return status == PacketTransformStatus::Changed; }
    [[nodiscard]] bool unchanged() const noexcept { return status == PacketTransformStatus::Unchanged; }
    [[nodiscard]] bool unsupported() const noexcept { return status == PacketTransformStatus::Unsupported; }
    [[nodiscard]] bool failed() const noexcept {
        return status == PacketTransformStatus::Invalid || status == PacketTransformStatus::Unsupported;
    }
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

inline constexpr uint8_t kSubChunkResultSuccess       = 1;
inline constexpr uint8_t kSubChunkResultSuccessAllAir = 6;

struct LevelChunkHeader {
    int32_t dimension{0};
    int32_t chunkX{0};
    int32_t chunkZ{0};
    bool    cacheEnabled{false};
    bool    requestMode{false};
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

struct DecodedSubChunkPacket {
    int32_t                        dimension{0};
    int32_t                        centerX{0};
    int32_t                        centerY{0};
    int32_t                        centerZ{0};
    bool                           cacheEnabled{false};
    std::vector<SubChunkEntryData> entries;
};

struct EncodedPersistentChunkPackets {
    std::string levelChunkPayload;
    std::string subChunkPayload; // Empty when the column has no subchunks.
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

struct SetTimePacketView {
    int32_t time{0};
};

struct LevelEventPacketView {
    int32_t eventId{0};
    float   x{0.0f};
    float   y{0.0f};
    float   z{0.0f};
    int32_t data{0};
};

// GameRule::Type. Invalid is accepted on the wire but has no value bytes.
enum class GameRuleType : uint32_t {
    Invalid = 0,
    Bool    = 1,
    Int     = 2,
    Float   = 3,
};

// One GameRulesChanged entry. Int is the raw little-endian uint32 bit pattern.
// StartGame's zigzag varint encoding is a different packet and is not used here.
struct GameRuleEntry {
    std::string  name;
    bool         editable{false};
    GameRuleType type{GameRuleType::Invalid};
    bool         boolValue{false};
    uint32_t     intBits{0};
    float        floatValue{0.0f};
};

struct GameRulesChangedPacketView {
    std::vector<GameRuleEntry> rules;
};

struct SetDisplayObjectiveHeader {
    std::string displaySlot;
    std::string objectiveName;
};

struct ContainerOpenHeader {
    int8_t  containerId{0};
    int8_t  containerType{0};
    int32_t blockX{0};
    int32_t blockY{0};
    int32_t blockZ{0};
    int64_t entityUniqueId{-1};
};

struct ContainerCloseHeader {
    int8_t containerId{0};
    int8_t containerType{0};
    bool   serverInitiatedClose{false};
};

struct UpdateTradeHeader {
    int8_t  containerId{0};
    int8_t  containerType{0};
    int32_t size{0};
    int32_t traderTier{0};
    int64_t entityUniqueId{-1};
    int64_t lastTradingPlayer{-1};
};

struct UpdateEquipHeader {
    int8_t  containerId{0};
    int8_t  containerType{0};
    int32_t size{0};
    int64_t entityUniqueId{-1};
};

struct ChangeDimensionTarget {
    int32_t dimensionId{0};
    float   x{0.0f};
    float   y{0.0f};
    float   z{0.0f};
    bool    hasPosition{false};
};

} // namespace playback::core::protocol
