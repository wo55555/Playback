#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace playback::core::protocol {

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
[[nodiscard]] std::string                   encodeGameRulesChanged(std::span<GameRuleEntry const> rules);
[[nodiscard]] std::optional<AddActorHeader> parseAddActorHeader(std::string_view payload) noexcept;
[[nodiscard]] std::optional<int64_t>        parseRemoveActorUniqueId(std::string_view payload) noexcept;

// A matching or unrecognized layout returns nullopt so callers can forward the original payload.
[[nodiscard]] std::optional<std::string>
adaptLevelChunkClientBiomeUpdate(std::string_view payload, bool targetIncludesClientBiomeUpdate);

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
