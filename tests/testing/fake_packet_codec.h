#pragma once

#include "playback/ports/PacketCodec.h"

namespace playback::testing {

class FakePacketCodec final : public ports::IPacketCodec {
public:
    [[nodiscard]] std::optional<ports::StartGameIdentity>
    parseStartGameIdentity(std::string_view payload) const noexcept override;
    [[nodiscard]] bool
    parseStartGameEnvironment(std::string_view payload, ports::StartGameEnvironmentValues& out) const noexcept override;
    [[nodiscard]] std::optional<ports::AddPlayerHeader>
                              parseAddPlayerHeader(std::string_view payload) const noexcept override;
    [[nodiscard]] std::string encodeMinimalAddPlayer(ports::MinimalAddPlayerSpec const& spec) const override;
    [[nodiscard]] bool        parsePlayerListEntries(
               std::string_view                            payload,
               std::vector<ports::PlayerListEntrySummary>& out
           ) const noexcept override;
    [[nodiscard]] ports::LocalPlayerRemapResult remapLocalPlayerPacket(
        uint16_t                           packetId,
        std::string_view                   payload,
        ports::LocalPlayerRemapSpec const& spec,
        std::optional<uint32_t>            serializationMode = std::nullopt
    ) const override;
    [[nodiscard]] ports::PacketTransformResult setPlayerSkinTrusted(
        std::string_view        payload,
        bool                    trusted,
        std::optional<uint32_t> serializationMode = std::nullopt
    ) const override;
    [[nodiscard]] ports::PacketTransformResult setPlayerListSkinsTrusted(
        std::string_view        payload,
        bool                    trusted,
        std::optional<uint32_t> serializationMode = std::nullopt
    ) const override;
    [[nodiscard]] std::string encodeMovePlayer(ports::MovePlayerSpec const& spec) const override;
    [[nodiscard]] std::string encodeMoveAbsoluteActor(ports::MoveAbsoluteActorSpec const& spec) const override;
    [[nodiscard]] std::optional<ports::LevelChunkHeader>
                       parseLevelChunkHeader(std::string_view payload) const noexcept override;
    [[nodiscard]] bool parseSubChunkPacket(std::string_view payload, ports::DecodedSubChunkPacket& out) const override;
    [[nodiscard]] std::string encodeSubChunkPacket(
        int32_t                                   dimension,
        int32_t                                   centerX,
        int32_t                                   centerY,
        int32_t                                   centerZ,
        std::span<ports::SubChunkEntryData const> entries
    ) const override;
    [[nodiscard]] bool
    parseSubChunkPacketEntries(std::string_view payload, std::vector<ports::SubChunkEntryData>& out) const override;
    [[nodiscard]] std::optional<ports::DecodedSubChunkRequest>
                              decodeSubChunkRequestPacket(std::string_view payload) const noexcept override;
    [[nodiscard]] std::string encodeSubChunkResponsePacket(
        int32_t                                                                                             dimension,
        int32_t                                                                                             centerX,
        int32_t                                                                                             centerY,
        int32_t                                                                                             centerZ,
        std::span<ports::SubChunkRequestOffset const>                                                       offsets,
        std::unordered_map<ports::SubChunkCoord, ports::SubChunkEntryData, ports::SubChunkCoordHash> const& index,
        std::size_t* outMatchedCount = nullptr,
        std::size_t* outAllAirCount  = nullptr
    ) const override;
    [[nodiscard]] ports::EncodedPersistentChunkPackets
    encodePersistentChunkPackets(core::format::PersistentChunkColumn const& col) const override;
    [[nodiscard]] std::optional<int32_t>
    extractPacketDimension(uint16_t packetId, std::string_view payload) const noexcept override;
    [[nodiscard]] std::optional<ports::SetTimePacketView>
    parseSetTime(std::string_view payload) const noexcept override;
    [[nodiscard]] std::optional<ports::LevelEventPacketView>
    parseLevelEvent(std::string_view payload) const noexcept override;
    [[nodiscard]] std::optional<ports::GameRulesChangedPacketView>
                              parseGameRulesChanged(std::string_view payload) const noexcept override;
    [[nodiscard]] std::string encodeGameRulesChanged(std::span<ports::GameRuleEntry const> rules) const override;
    [[nodiscard]] std::optional<ports::AddActorHeader>
    parseAddActorHeader(std::string_view payload) const noexcept override;
    [[nodiscard]] std::optional<ports::ActorSpawnIds>
    parseActorSpawnIds(std::string_view payload) const noexcept override {
        return ports::IPacketCodec::parseActorSpawnIds(payload);
    }
    [[nodiscard]] std::optional<int64_t> parseRemoveActorUniqueId(std::string_view payload) const noexcept override;
    [[nodiscard]] std::string            encodeRemoveActor(int64_t uniqueId) const override;
    [[nodiscard]] std::optional<ports::SetDisplayObjectiveHeader>
    parseSetDisplayObjectiveHeader(std::string_view payload) const noexcept override;
    [[nodiscard]] std::optional<std::string> parseRemoveObjectiveName(std::string_view payload) const noexcept override;
    [[nodiscard]] std::string                encodeRemoveObjective(std::string_view objectiveName) const override;
    [[nodiscard]] std::optional<ports::ContainerOpenHeader>
    parseContainerOpenHeader(std::string_view payload) const noexcept override;
    [[nodiscard]] std::optional<ports::ContainerCloseHeader>
    parseContainerCloseHeader(std::string_view payload) const noexcept override;
    [[nodiscard]] std::string
    encodeContainerClose(int8_t containerId, int8_t containerType, bool serverInitiatedClose) const override;
    [[nodiscard]] std::optional<ports::UpdateTradeHeader>
    parseUpdateTradeHeader(std::string_view payload) const noexcept override;
    [[nodiscard]] std::optional<ports::UpdateEquipHeader>
    parseUpdateEquipHeader(std::string_view payload) const noexcept override;
    [[nodiscard]] std::optional<ports::ChangeDimensionTarget>
    parseChangeDimension(std::string_view payload) const noexcept override;
};

} // namespace playback::testing
