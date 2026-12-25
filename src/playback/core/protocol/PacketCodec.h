#pragma once

#include "playback/core/protocol/PacketModels.h"

#include "playback/core/protocol/BedrockWireCodec.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace playback::core::protocol {

// Bedrock SerializationMode: 0=ManualOnly, 1..4=SideBySide*, 5=CerealOnly.
// All 0..5 serialize to the standard Bedrock BinaryStream wire format; values > 5 fail closed.
constexpr uint32_t kMaxSupportedSerializationMode = 5u;

[[nodiscard]] constexpr bool isSupportedSerializationMode(std::optional<uint32_t> mode) noexcept {
    return !mode.has_value() || *mode <= kMaxSupportedSerializationMode;
}

struct ActorSpawnIds {
    int64_t  uniqueId{0};
    uint64_t runtimeId{0};
};

[[nodiscard]] std::optional<StartGameIdentity> parseStartGameIdentity(std::string_view payload) noexcept;

[[nodiscard]] bool parseStartGameEnvironment(std::string_view payload, StartGameEnvironmentValues& out) noexcept;

[[nodiscard]] std::optional<AddPlayerHeader> parseAddPlayerHeader(std::string_view payload) noexcept;

[[nodiscard]] bool    isExplicitPlayerGameType(int32_t gameType) noexcept;
[[nodiscard]] int32_t resolvePlayerGameType(int32_t rawGameType, int32_t worldDefaultGameType = 0) noexcept;
[[nodiscard]] int32_t inferGameTypeFromAbilityFlags(uint32_t abilitiesSet, uint32_t abilityValues) noexcept;

[[nodiscard]] std::string encodeUpdatePlayerGameType(int32_t gameType, int64_t targetPlayerUniqueId, uint64_t tick = 0);
[[nodiscard]] std::optional<int32_t> extractUpdatePlayerGameType(
    std::string_view payload, int64_t* targetUniqueIdOut = nullptr, uint64_t* tickOut = nullptr
) noexcept;

[[nodiscard]] std::optional<std::string>
rewriteHudUpdateAttributesPacket(std::string_view payload, uint64_t targetRuntimeId, bool clampHealthMinOne = true);

[[nodiscard]] std::string encodeDefaultHudUpdateAttributesPacket(uint64_t targetRuntimeId);

// All packets address the observer. Commit the result only after the mirrored write succeeds.
[[nodiscard]] std::optional<std::string>
extendHudRestorePacket(std::string_view previousRestore, std::string_view observerBaseline, std::string_view mirrored);

using ActorEquipmentCache = std::map<std::pair<uint16_t, uint64_t>, format::SerializedPacket>;

// Parses Bedrock PlayerEquipment wire payload (NetworkItemStackDescriptor)
// and returns the NBT Int64 "map_uuid" tag value when present.
[[nodiscard]] std::optional<std::int64_t> readEquipmentMapId(std::string_view payload) noexcept;

[[nodiscard]] bool isActorEquipmentEvent(uint16_t id) noexcept;
// Resolve RemoveActor's unique ID before native dispatch; all other events carry a runtime ID.
void observeActorEquipment(
    ActorEquipmentCache& cache,
    uint16_t             id,
    std::string_view     payload,
    ActorSpawnIds        removed = {}
);

[[nodiscard]] std::string encodeMinimalAddPlayer(MinimalAddPlayerSpec const& spec);

[[nodiscard]] bool parsePlayerListEntries(std::string_view payload, std::vector<PlayerListEntrySummary>& out) noexcept;

using NativeLocalPlayerRemapFn = std::function<LocalPlayerRemapResult(
    uint16_t, std::string_view, LocalPlayerRemapSpec const&, std::optional<uint32_t>
)>;

[[nodiscard]] LocalPlayerRemapResult remapLocalPlayerPacket(
    uint16_t                        packetId,
    std::string_view                payload,
    LocalPlayerRemapSpec const&     spec,
    std::optional<uint32_t>         serializationMode = std::nullopt,
    NativeLocalPlayerRemapFn const& nativeRemap = {}
);

[[nodiscard]] std::string encodeMovePlayer(MovePlayerSpec const& spec);

[[nodiscard]] std::string encodeMoveAbsoluteActor(MoveAbsoluteActorSpec const& spec);

[[nodiscard]] std::optional<LevelChunkHeader> parseLevelChunkHeader(std::string_view payload) noexcept;

[[nodiscard]] bool parseSubChunkPacket(std::string_view payload, DecodedSubChunkPacket& out);

[[nodiscard]] std::string encodeSubChunkPacket(
    int32_t                            dimension,
    int32_t                            centerX,
    int32_t                            centerY,
    int32_t                            centerZ,
    std::span<SubChunkEntryData const> entries
);

[[nodiscard]] bool parseSubChunkPacketEntries(std::string_view payload, std::vector<SubChunkEntryData>& out);

[[nodiscard]] std::optional<DecodedSubChunkRequest> decodeSubChunkRequestPacket(std::string_view payload) noexcept;

[[nodiscard]] std::string encodeSubChunkResponsePacket(
    int32_t                                                                        dimension,
    int32_t                                                                        centerX,
    int32_t                                                                        centerY,
    int32_t                                                                        centerZ,
    std::span<SubChunkRequestOffset const>                                         offsets,
    std::unordered_map<SubChunkCoord, SubChunkEntryData, SubChunkCoordHash> const& index,
    std::size_t*                                                                   outMatchedCount = nullptr,
    std::size_t*                                                                   outAllAirCount  = nullptr
);

[[nodiscard]] EncodedPersistentChunkPackets
encodePersistentChunkPackets(core::format::PersistentChunkColumn const& col);

[[nodiscard]] std::optional<int32_t> extractPacketDimension(uint16_t packetId, std::string_view payload) noexcept;

[[nodiscard]] std::string encodeSetTime(int32_t time);
[[nodiscard]] std::optional<SetTimePacketView> parseSetTime(std::string_view payload) noexcept;

[[nodiscard]] std::string encodeLevelEvent(int32_t eventId, float x, float y, float z, int32_t data);
[[nodiscard]] std::optional<LevelEventPacketView> parseLevelEvent(std::string_view payload) noexcept;

[[nodiscard]] std::optional<GameRulesChangedPacketView> parseGameRulesChanged(std::string_view payload) noexcept;

[[nodiscard]] std::string encodeGameRulesChanged(std::span<GameRuleEntry const> rules);

[[nodiscard]] std::optional<AddActorHeader> parseAddActorHeader(std::string_view payload) noexcept;

// AddItemActor and AddPainting share a ZigZag unique ID and an unsigned runtime ID prefix.
[[nodiscard]] std::optional<ActorSpawnIds> parseActorSpawnIds(std::string_view payload) noexcept;

[[nodiscard]] inline std::optional<ActorSpawnIds> parseAddItemActor(std::string_view payload) noexcept {
    return parseActorSpawnIds(payload);
}

[[nodiscard]] inline std::optional<ActorSpawnIds> parseAddPainting(std::string_view payload) noexcept {
    return parseActorSpawnIds(payload);
}

[[nodiscard]] std::optional<int64_t> parseRemoveActorUniqueId(std::string_view payload) noexcept;
[[nodiscard]] std::string            encodeRemoveActor(int64_t uniqueId);

[[nodiscard]] std::optional<SetDisplayObjectiveHeader>
parseSetDisplayObjectiveHeader(std::string_view payload) noexcept;

[[nodiscard]] std::optional<std::string> parseRemoveObjectiveName(std::string_view payload) noexcept;

[[nodiscard]] std::string encodeRemoveObjective(std::string_view objectiveName);

[[nodiscard]] std::optional<ContainerOpenHeader> parseContainerOpenHeader(std::string_view payload) noexcept;

[[nodiscard]] std::optional<ContainerCloseHeader> parseContainerCloseHeader(std::string_view payload) noexcept;

[[nodiscard]] std::string encodeContainerClose(int8_t containerId, int8_t containerType, bool serverInitiatedClose);

[[nodiscard]] std::optional<UpdateTradeHeader> parseUpdateTradeHeader(std::string_view payload) noexcept;

[[nodiscard]] std::optional<UpdateEquipHeader> parseUpdateEquipHeader(std::string_view payload) noexcept;

enum class ArmorWireMode : uint8_t {
    Unknown,
    ManualOnly,
    CerealOnly,
};

struct ParsedMobArmorEquipment {
    uint64_t                   runtimeId{0};
    ArmorWireMode              mode{ArmorWireMode::Unknown};
    std::array<std::string, 5> slots; // head, torso, legs, feet, body (raw wire descriptors)
};

struct ParsedArmorSlotUpdate {
    uint32_t    slot{0}; // 0..4
    std::string descriptor;
};

[[nodiscard]] constexpr ArmorWireMode inferArmorWireModeForProtocol(int32_t protocolVersion) noexcept {
    if (protocolVersion >= 2168) return ArmorWireMode::CerealOnly;
    if (protocolVersion == 944) return ArmorWireMode::ManualOnly;
    return ArmorWireMode::Unknown;
}

[[nodiscard]] inline std::string_view emptyItemStackDescriptor(ArmorWireMode mode) noexcept {
    static constexpr char kZeroes[8]{};
    switch (mode) {
    case ArmorWireMode::ManualOnly:
        return std::string_view(kZeroes, 1);
    case ArmorWireMode::CerealOnly:
        return std::string_view(kZeroes, 8);
    case ArmorWireMode::Unknown:
        return {};
    }
    return {};
}

[[nodiscard]] ArmorWireMode detectMobArmorEquipmentMode(std::string_view payload) noexcept;
[[nodiscard]] std::optional<ParsedMobArmorEquipment>
parseMobArmorEquipment(std::string_view payload, ArmorWireMode expectedMode = ArmorWireMode::Unknown);
[[nodiscard]] std::optional<ParsedArmorSlotUpdate>
parseInventorySlotArmor(std::string_view payload, ArmorWireMode mode);
[[nodiscard]] std::optional<std::array<std::string, 5>>
parseInventoryContentArmor(std::string_view payload, ArmorWireMode mode);
[[nodiscard]] std::optional<std::string>
encodeMobArmorEquipment(uint64_t runtimeId, std::array<std::string, 5> const& slots);

[[nodiscard]] std::optional<ChangeDimensionTarget> parseChangeDimension(std::string_view payload) noexcept;
} // namespace playback::core::protocol
