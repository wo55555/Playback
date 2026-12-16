#pragma once

#include "playback/ports/PacketCodec.h"

namespace playback::platform::android {

class AndroidNativePacketCodec final : public ports::IPacketCodec {
    using Uuid  = std::array<uint8_t, 16>;
    using Index = std::unordered_map<ports::SubChunkCoord, ports::SubChunkEntryData, ports::SubChunkCoordHash>;

public:
    [[nodiscard]] std::optional<ports::StartGameIdentity>
        parseStartGameIdentity(std::string_view) const noexcept override;
    [[nodiscard]] bool
    parseStartGameEnvironment(std::string_view, ports::StartGameEnvironmentValues&) const noexcept override;
    [[nodiscard]] std::optional<ports::AddPlayerHeader> parseAddPlayerHeader(std::string_view) const noexcept override;
    [[nodiscard]] std::string encodeMinimalAddPlayer(ports::MinimalAddPlayerSpec const&) const override;
    [[nodiscard]] bool
    parsePlayerListEntries(std::string_view, std::vector<ports::PlayerListEntrySummary>&) const noexcept override;
    [[nodiscard]] ports::LocalPlayerRemapResult remapLocalPlayerPacket(
        uint16_t,
        std::string_view,
        ports::LocalPlayerRemapSpec const&,
        std::optional<uint32_t> = std::nullopt
    ) const override;
    [[nodiscard]] ports::PacketTransformResult
    setPlayerSkinTrusted(std::string_view, bool, std::optional<uint32_t> = std::nullopt) const override;
    [[nodiscard]] ports::PacketTransformResult
    setPlayerListSkinsTrusted(std::string_view, bool, std::optional<uint32_t> = std::nullopt) const override;
    [[nodiscard]] std::string encodeMovePlayer(ports::MovePlayerSpec const&) const override;
    [[nodiscard]] std::string encodeMoveAbsoluteActor(ports::MoveAbsoluteActorSpec const&) const override;
    [[nodiscard]] std::optional<ports::LevelChunkHeader>
                              parseLevelChunkHeader(std::string_view) const noexcept override;
    [[nodiscard]] bool        parseSubChunkPacket(std::string_view, ports::DecodedSubChunkPacket&) const override;
    [[nodiscard]] std::string encodeSubChunkPacket(
        int32_t                                   dimension,
        int32_t                                   centerX,
        int32_t                                   centerY,
        int32_t                                   centerZ,
        std::span<ports::SubChunkEntryData const> entries
    ) const override;
    [[nodiscard]] bool
    parseSubChunkPacketEntries(std::string_view, std::vector<ports::SubChunkEntryData>&) const override;
    [[nodiscard]] std::optional<ports::DecodedSubChunkRequest>
                              decodeSubChunkRequestPacket(std::string_view) const noexcept override;
    [[nodiscard]] std::string encodeSubChunkResponsePacket(
        int32_t dimension,
        int32_t centerX,
        int32_t centerY,
        int32_t centerZ,
        std::span<ports::SubChunkRequestOffset const>,
        Index const&,
        std::size_t* outMatchedCount = nullptr,
        std::size_t* outAllAirCount  = nullptr
    ) const override;
    [[nodiscard]] ports::EncodedPersistentChunkPackets
    encodePersistentChunkPackets(core::format::PersistentChunkColumn const&) const override;
    [[nodiscard]] std::optional<int32_t> extractPacketDimension(uint16_t, std::string_view) const noexcept override;
    [[nodiscard]] std::optional<ports::ChangeDimensionTarget>
    parseChangeDimension(std::string_view payload) const noexcept override;
    [[nodiscard]] std::optional<ports::SetTimePacketView>    parseSetTime(std::string_view) const noexcept override;
    [[nodiscard]] std::optional<ports::LevelEventPacketView> parseLevelEvent(std::string_view) const noexcept override;
    [[nodiscard]] std::optional<ports::GameRulesChangedPacketView>
                              parseGameRulesChanged(std::string_view) const noexcept override;
    [[nodiscard]] std::string encodeGameRulesChanged(std::span<ports::GameRuleEntry const>) const override;
    [[nodiscard]] std::optional<ports::AddActorHeader> parseAddActorHeader(std::string_view) const noexcept override;
    [[nodiscard]] std::optional<ports::ActorSpawnIds>
                                         parseActorSpawnIds(std::string_view payload) const noexcept override;
    [[nodiscard]] std::optional<int64_t> parseRemoveActorUniqueId(std::string_view) const noexcept override;
    [[nodiscard]] std::string            encodeRemoveActor(int64_t uniqueId) const override;
    [[nodiscard]] std::optional<ports::SetDisplayObjectiveHeader>
                                             parseSetDisplayObjectiveHeader(std::string_view) const noexcept override;
    [[nodiscard]] std::optional<std::string> parseRemoveObjectiveName(std::string_view) const noexcept override;
    [[nodiscard]] std::string                encodeRemoveObjective(std::string_view) const override;
    [[nodiscard]] std::optional<ports::ContainerOpenHeader>
        parseContainerOpenHeader(std::string_view) const noexcept override;
    [[nodiscard]] std::optional<ports::ContainerCloseHeader>
                              parseContainerCloseHeader(std::string_view) const noexcept override;
    [[nodiscard]] std::string encodeContainerClose(int8_t, int8_t, bool) const override;
    [[nodiscard]] std::optional<ports::UpdateTradeHeader>
        parseUpdateTradeHeader(std::string_view) const noexcept override;
    [[nodiscard]] std::optional<ports::UpdateEquipHeader>
        parseUpdateEquipHeader(std::string_view) const noexcept override;
};

} // namespace playback::platform::android
