#pragma once

#include "playback/core/protocol/ReplayIdentityConstants.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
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

struct DimensionDefinitionView {
    std::string                            name;
    int32_t                                minHeight{0};
    int32_t                                maxHeight{0};
    int32_t                                generatorType{0};
    std::optional<int32_t>                 dimensionType;
    std::optional<std::array<uint8_t, 16>> packId;
    std::optional<std::string>             defaultBiome;
    std::optional<int32_t>                 cloudHeight;
    std::optional<bool>                    renderClouds;
};

struct DimensionDataPacketView {
    std::vector<DimensionDefinitionView> definitions;
};

struct SetDisplayObjectiveHeader {
    std::string displaySlot;
    std::string objectiveName;
};

[[nodiscard]] std::optional<StartGameIdentity> parseStartGameIdentity(std::string_view payload) noexcept;

// Manual-mode DimensionData payload. Tries the 1.26.60+ layout first, then falls
// back to the legacy pre-26.60 4-field layout. Requires exact full consumption.
[[nodiscard]] std::optional<DimensionDataPacketView> parseDimensionData(std::string_view payload) noexcept;

// Manual-mode wire only. 26.60 SetTimePacket::_read stores one zigzag varint.
[[nodiscard]] std::optional<SetTimePacketView> parseSetTime(std::string_view payload) noexcept;

// Manual-mode wire only. 26.60 LevelEventPacket::_read stores zigzag, three
// little-endian floats, then zigzag. Weather ids are StartRaining=3001,
// StartThunderstorm=3002, StopRaining=3003, StopThunderstorm=3004.
[[nodiscard]] std::optional<LevelEventPacketView> parseLevelEvent(std::string_view payload) noexcept;

// Manual-mode GameRulesChanged payload: unsigned-varint count, then name string,
// editable byte, type unsigned-varint, then Bool byte / Int little-endian uint32 /
// Float little-endian float32. Does not consume trailing bytes.
[[nodiscard]] std::optional<GameRulesChangedPacketView> parseGameRulesChanged(std::string_view payload) noexcept;

// Inverse of parseGameRulesChanged. Unknown types are omitted rather than guessed.
[[nodiscard]] std::string                    encodeGameRulesChanged(std::span<GameRuleEntry const> rules);
[[nodiscard]] std::optional<AddPlayerHeader> parseAddPlayerHeader(std::string_view payload) noexcept;
[[nodiscard]] std::optional<AddActorHeader>  parseAddActorHeader(std::string_view payload) noexcept;
[[nodiscard]] std::optional<int64_t>         parseRemoveActorUniqueId(std::string_view payload) noexcept;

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

struct SubChunkCoord {
    int32_t dimension{0};
    int32_t x{0};
    int32_t y{0};
    int32_t z{0};
    bool    operator==(SubChunkCoord const&) const noexcept = default;
};

struct SubChunkCoordHash {
    std::size_t operator()(SubChunkCoord const& c) const noexcept;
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

struct IndexedSubChunkEntry {
    SubChunkCoord coord;
    std::string   rawTailAfterOffset; // exact Cereal entry bytes starting at mResult
};

[[nodiscard]] bool parseSubChunkPacketEntries(std::string_view payload, std::vector<IndexedSubChunkEntry>& out);

[[nodiscard]] std::optional<DecodedSubChunkRequest> decodeSubChunkRequestPacket(std::string_view payload) noexcept;

struct EncodedPersistentChunkPackets {
    std::string levelChunkPayload;
    std::string subChunkPayload; // Empty when the column has no subchunks.
};

[[nodiscard]] EncodedPersistentChunkPackets
encodePersistentChunkPackets(format::PersistentChunkColumn const& col, bool includeClientBiomeUpdate);

// A matching or unrecognized layout returns nullopt so callers can forward the original payload.
[[nodiscard]] std::optional<std::string>
adaptLevelChunkClientBiomeUpdate(std::string_view payload, bool targetIncludesClientBiomeUpdate);

[[nodiscard]] std::string encodeSubChunkResponsePacket(
    int32_t                                                                  dimension,
    int32_t                                                                  centerX,
    int32_t                                                                  centerY,
    int32_t                                                                  centerZ,
    std::span<SubChunkRequestOffset const>                                   offsets,
    std::unordered_map<SubChunkCoord, std::string, SubChunkCoordHash> const& index,
    std::size_t*                                                             outMatchedCount = nullptr,
    std::size_t*                                                             outAllAirCount  = nullptr
);

[[nodiscard]] std::optional<int32_t> parseRequestNetworkSettingsProtocolVersion(std::string_view payload) noexcept;
[[nodiscard]] std::string            encodeRequestNetworkSettingsPayload(int32_t protocolVersion);

// Manual-mode SetDisplayObjective payload header: displaySlot and objectiveName
// (followed on the wire by displayName, criteriaName, and ZigZag varint32 sortOrder).
[[nodiscard]] std::optional<SetDisplayObjectiveHeader>
parseSetDisplayObjectiveHeader(std::string_view payload) noexcept;

// Manual-mode RemoveObjective payload: single objectiveName string with exact consumption.
[[nodiscard]] std::optional<std::string> parseRemoveObjectiveName(std::string_view payload) noexcept;

// Inverse of parseRemoveObjectiveName.
[[nodiscard]] std::string encodeRemoveObjective(std::string_view objectiveName);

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

// Manual-mode ContainerOpen payload (1.26.66.1). Requires exact full consumption.
[[nodiscard]] std::optional<ContainerOpenHeader> parseContainerOpenHeader(std::string_view payload) noexcept;

// Manual-mode ContainerClose payload (1.26.66.1). Requires exact full consumption and bool <= 1.
[[nodiscard]] std::optional<ContainerCloseHeader> parseContainerCloseHeader(std::string_view payload) noexcept;

// Inverse of parseContainerCloseHeader.
[[nodiscard]] std::string encodeContainerClose(int8_t containerId, int8_t containerType, bool serverInitiatedClose);

// Manual-mode UpdateTrade payload header prefix (1.26.66.1).
[[nodiscard]] std::optional<UpdateTradeHeader> parseUpdateTradeHeader(std::string_view payload) noexcept;

// Manual-mode UpdateEquip payload header prefix (1.26.66.1).
[[nodiscard]] std::optional<UpdateEquipHeader> parseUpdateEquipHeader(std::string_view payload) noexcept;

} // namespace playback::core::protocol
