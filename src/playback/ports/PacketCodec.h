#pragma once

#include "playback/ports/PacketModels.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace playback::ports {

struct ActorSpawnIds {
    int64_t  uniqueId{0};
    uint64_t runtimeId{0};
};

class IPacketCodec {
public:
    virtual ~IPacketCodec() = default;

    [[nodiscard]] virtual std::optional<StartGameIdentity>
    parseStartGameIdentity(std::string_view payload) const noexcept = 0;

    [[nodiscard]] virtual bool
    parseStartGameEnvironment(std::string_view payload, StartGameEnvironmentValues& out) const noexcept = 0;

    [[nodiscard]] virtual std::optional<AddPlayerHeader>
    parseAddPlayerHeader(std::string_view payload) const noexcept = 0;

    [[nodiscard]] virtual std::string encodeMinimalAddPlayer(MinimalAddPlayerSpec const& spec) const = 0;

    [[nodiscard]] virtual bool
    parsePlayerListEntries(std::string_view payload, std::vector<PlayerListEntrySummary>& out) const noexcept = 0;

    [[nodiscard]] virtual LocalPlayerRemapResult remapLocalPlayerPacket(
        uint16_t                    packetId,
        std::string_view            payload,
        LocalPlayerRemapSpec const& spec,
        std::optional<uint32_t>     serializationMode = std::nullopt
    ) const = 0;

    [[nodiscard]] virtual PacketTransformResult setPlayerSkinTrusted(
        std::string_view        payload,
        bool                    trusted,
        std::optional<uint32_t> serializationMode = std::nullopt
    ) const = 0;

    [[nodiscard]] virtual PacketTransformResult setPlayerListSkinsTrusted(
        std::string_view        payload,
        bool                    trusted,
        std::optional<uint32_t> serializationMode = std::nullopt
    ) const = 0;

    [[nodiscard]] virtual std::string encodeMovePlayer(MovePlayerSpec const& spec) const = 0;

    [[nodiscard]] virtual std::string encodeMoveAbsoluteActor(MoveAbsoluteActorSpec const& spec) const = 0;

    [[nodiscard]] virtual std::optional<LevelChunkHeader>
    parseLevelChunkHeader(std::string_view payload) const noexcept = 0;

    [[nodiscard]] virtual bool parseSubChunkPacket(std::string_view payload, DecodedSubChunkPacket& out) const = 0;

    [[nodiscard]] virtual std::string encodeSubChunkPacket(
        int32_t                            dimension,
        int32_t                            centerX,
        int32_t                            centerY,
        int32_t                            centerZ,
        std::span<SubChunkEntryData const> entries
    ) const = 0;

    [[nodiscard]] virtual bool
    parseSubChunkPacketEntries(std::string_view payload, std::vector<SubChunkEntryData>& out) const = 0;

    [[nodiscard]] virtual std::optional<DecodedSubChunkRequest>
    decodeSubChunkRequestPacket(std::string_view payload) const noexcept = 0;

    [[nodiscard]] virtual std::string encodeSubChunkResponsePacket(
        int32_t                                                                        dimension,
        int32_t                                                                        centerX,
        int32_t                                                                        centerY,
        int32_t                                                                        centerZ,
        std::span<SubChunkRequestOffset const>                                         offsets,
        std::unordered_map<SubChunkCoord, SubChunkEntryData, SubChunkCoordHash> const& index,
        std::size_t*                                                                   outMatchedCount = nullptr,
        std::size_t*                                                                   outAllAirCount  = nullptr
    ) const = 0;

    [[nodiscard]] virtual EncodedPersistentChunkPackets
    encodePersistentChunkPackets(core::format::PersistentChunkColumn const& col) const = 0;

    [[nodiscard]] virtual std::optional<int32_t>
    extractPacketDimension(uint16_t packetId, std::string_view payload) const noexcept = 0;

    [[nodiscard]] virtual std::optional<SetTimePacketView> parseSetTime(std::string_view payload) const noexcept = 0;

    [[nodiscard]] virtual std::optional<LevelEventPacketView>
    parseLevelEvent(std::string_view payload) const noexcept = 0;

    [[nodiscard]] virtual std::optional<GameRulesChangedPacketView>
    parseGameRulesChanged(std::string_view payload) const noexcept = 0;

    [[nodiscard]] virtual std::string encodeGameRulesChanged(std::span<GameRuleEntry const> rules) const = 0;

    [[nodiscard]] virtual std::optional<AddActorHeader>
    parseAddActorHeader(std::string_view payload) const noexcept = 0;

    [[nodiscard]] virtual std::optional<ActorSpawnIds> parseAddItemActor(std::string_view payload) const noexcept {
        return parseActorSpawnIds(payload);
    }

    [[nodiscard]] virtual std::optional<ActorSpawnIds> parseAddPainting(std::string_view payload) const noexcept {
        return parseActorSpawnIds(payload);
    }

    [[nodiscard]] virtual std::optional<int64_t> parseRemoveActorUniqueId(std::string_view payload) const noexcept = 0;
    [[nodiscard]] virtual std::string            encodeRemoveActor(int64_t uniqueId) const                         = 0;

    [[nodiscard]] virtual std::optional<SetDisplayObjectiveHeader>
    parseSetDisplayObjectiveHeader(std::string_view payload) const noexcept = 0;

    [[nodiscard]] virtual std::optional<std::string>
    parseRemoveObjectiveName(std::string_view payload) const noexcept = 0;

    [[nodiscard]] virtual std::string encodeRemoveObjective(std::string_view objectiveName) const = 0;

    [[nodiscard]] virtual std::optional<ContainerOpenHeader>
    parseContainerOpenHeader(std::string_view payload) const noexcept = 0;

    [[nodiscard]] virtual std::optional<ContainerCloseHeader>
    parseContainerCloseHeader(std::string_view payload) const noexcept = 0;

    [[nodiscard]] virtual std::string
    encodeContainerClose(int8_t containerId, int8_t containerType, bool serverInitiatedClose) const = 0;

    [[nodiscard]] virtual std::optional<UpdateTradeHeader>
    parseUpdateTradeHeader(std::string_view payload) const noexcept = 0;

    [[nodiscard]] virtual std::optional<UpdateEquipHeader>
    parseUpdateEquipHeader(std::string_view payload) const noexcept = 0;

    [[nodiscard]] virtual std::optional<ChangeDimensionTarget>
    parseChangeDimension(std::string_view payload) const noexcept = 0;

private:
    // AddItemActor and AddPainting share a ZigZag unique ID and an unsigned runtime ID prefix.
    static std::optional<ActorSpawnIds> parseActorSpawnIds(std::string_view payload) noexcept {
        auto const readVarUInt64 = [&payload]() noexcept -> std::optional<uint64_t> {
            uint64_t value = 0;
            for (unsigned shift = 0; shift < 64 && !payload.empty(); shift += 7) {
                auto const byte = static_cast<uint8_t>(payload.front());
                payload.remove_prefix(1);
                if (shift == 63 && byte > 1) return std::nullopt;
                value |= static_cast<uint64_t>(byte & 0x7f) << shift;
                if ((byte & 0x80) == 0) return value;
            }
            return std::nullopt;
        };
        auto const encoded = readVarUInt64();
        if (!encoded) return std::nullopt;
        auto const runtimeId = readVarUInt64();
        if (!runtimeId) return std::nullopt;
        auto const magnitude = static_cast<int64_t>(*encoded >> 1);
        return ActorSpawnIds{(*encoded & 1) ? ~magnitude : magnitude, *runtimeId};
    }
};

void setPacketCodec(IPacketCodec* codec) noexcept;

[[nodiscard]] IPacketCodec* tryPacketCodec() noexcept;

// Returns the active codec, or a process-local fallback stub in standalone tests.
[[nodiscard]] IPacketCodec& packetCodec();

} // namespace playback::ports
