#pragma once

#include "playback/core/protocol/PacketCodec.h"

namespace playback::platform::android {

class AndroidNativePacketCodec final {
    using Uuid  = std::array<uint8_t, 16>;
    using Index = std::unordered_map<
        core::protocol::SubChunkCoord,
        core::protocol::SubChunkEntryData,
        core::protocol::SubChunkCoordHash>;

public:
    [[nodiscard]] std::optional<core::protocol::StartGameIdentity>
        parseStartGameIdentity(std::string_view) const noexcept;
    [[nodiscard]] bool
    parseStartGameEnvironment(std::string_view, core::protocol::StartGameEnvironmentValues&) const noexcept;
    [[nodiscard]] std::optional<core::protocol::AddPlayerHeader> parseAddPlayerHeader(std::string_view) const noexcept;
    [[nodiscard]] std::string encodeMinimalAddPlayer(core::protocol::MinimalAddPlayerSpec const&) const;
    [[nodiscard]] bool
    parsePlayerListEntries(std::string_view, std::vector<core::protocol::PlayerListEntrySummary>&) const noexcept;
    [[nodiscard]] core::protocol::LocalPlayerRemapResult remapLocalPlayerPacket(
        uint16_t,
        std::string_view,
        core::protocol::LocalPlayerRemapSpec const&,
        std::optional<uint32_t> = std::nullopt
    ) const;
    [[nodiscard]] core::protocol::PacketTransformResult
    setPlayerSkinTrusted(std::string_view, bool, std::optional<uint32_t> = std::nullopt) const;
    [[nodiscard]] core::protocol::PacketTransformResult
    setPlayerListSkinsTrusted(std::string_view, bool, std::optional<uint32_t> = std::nullopt) const;
    [[nodiscard]] std::string encodeMovePlayer(core::protocol::MovePlayerSpec const&) const;
    [[nodiscard]] std::string encodeMoveAbsoluteActor(core::protocol::MoveAbsoluteActorSpec const&) const;
    [[nodiscard]] std::optional<core::protocol::LevelChunkHeader>
                              parseLevelChunkHeader(std::string_view) const noexcept;
    [[nodiscard]] bool        parseSubChunkPacket(std::string_view, core::protocol::DecodedSubChunkPacket&) const;
    [[nodiscard]] std::string encodeSubChunkPacket(
        int32_t                                            dimension,
        int32_t                                            centerX,
        int32_t                                            centerY,
        int32_t                                            centerZ,
        std::span<core::protocol::SubChunkEntryData const> entries
    ) const;
    [[nodiscard]] bool
    parseSubChunkPacketEntries(std::string_view, std::vector<core::protocol::SubChunkEntryData>&) const;
    [[nodiscard]] std::optional<core::protocol::DecodedSubChunkRequest>
                              decodeSubChunkRequestPacket(std::string_view) const noexcept;
    [[nodiscard]] std::string encodeSubChunkResponsePacket(
        int32_t dimension,
        int32_t centerX,
        int32_t centerY,
        int32_t centerZ,
        std::span<core::protocol::SubChunkRequestOffset const>,
        Index const&,
        std::size_t* outMatchedCount = nullptr,
        std::size_t* outAllAirCount  = nullptr
    ) const;
    [[nodiscard]] core::protocol::EncodedPersistentChunkPackets
                                         encodePersistentChunkPackets(core::format::PersistentChunkColumn const&) const;
    [[nodiscard]] std::optional<int32_t> extractPacketDimension(uint16_t, std::string_view) const noexcept;
    [[nodiscard]] std::optional<core::protocol::ChangeDimensionTarget>
    parseChangeDimension(std::string_view payload) const noexcept;
    [[nodiscard]] std::optional<core::protocol::SetTimePacketView>    parseSetTime(std::string_view) const noexcept;
    [[nodiscard]] std::optional<core::protocol::LevelEventPacketView> parseLevelEvent(std::string_view) const noexcept;
    [[nodiscard]] std::optional<core::protocol::GameRulesChangedPacketView>
                              parseGameRulesChanged(std::string_view) const noexcept;
    [[nodiscard]] std::string encodeGameRulesChanged(std::span<core::protocol::GameRuleEntry const>) const;
    [[nodiscard]] std::optional<core::protocol::AddActorHeader> parseAddActorHeader(std::string_view) const noexcept;
    [[nodiscard]] std::optional<core::protocol::ActorSpawnIds>
                                         parseActorSpawnIds(std::string_view payload) const noexcept;
    [[nodiscard]] std::optional<int64_t> parseRemoveActorUniqueId(std::string_view) const noexcept;
    [[nodiscard]] std::string            encodeRemoveActor(int64_t uniqueId) const;
    [[nodiscard]] std::optional<core::protocol::SetDisplayObjectiveHeader>
                                             parseSetDisplayObjectiveHeader(std::string_view) const noexcept;
    [[nodiscard]] std::optional<std::string> parseRemoveObjectiveName(std::string_view) const noexcept;
    [[nodiscard]] std::string                encodeRemoveObjective(std::string_view) const;
    [[nodiscard]] std::optional<core::protocol::ContainerOpenHeader>
        parseContainerOpenHeader(std::string_view) const noexcept;
    [[nodiscard]] std::optional<core::protocol::ContainerCloseHeader>
                              parseContainerCloseHeader(std::string_view) const noexcept;
    [[nodiscard]] std::string encodeContainerClose(int8_t, int8_t, bool) const;
    [[nodiscard]] std::optional<core::protocol::UpdateTradeHeader>
        parseUpdateTradeHeader(std::string_view) const noexcept;
    [[nodiscard]] std::optional<core::protocol::UpdateEquipHeader>
        parseUpdateEquipHeader(std::string_view) const noexcept;
};

} // namespace playback::platform::android
