#pragma once

#include "playback/ports/PacketCodec.h"

namespace playback::platform::android {

class AndroidNativePacketCodec final : public ports::IPacketCodec {
    using Uuid = std::array<uint8_t, 16>;
    using Index = std::unordered_map<ports::SubChunkCoord, ports::SubChunkEntryData, ports::SubChunkCoordHash>;

public:
    [[nodiscard]] std::optional<ports::StartGameIdentity> parseStartGameIdentity(std::string_view) const noexcept override;
    [[nodiscard]] bool parseStartGameEnvironment(std::string_view, ports::StartGameEnvironmentValues&) const noexcept override;
    [[nodiscard]] std::optional<ports::AddPlayerHeader> parseAddPlayerHeader(std::string_view) const noexcept override;
    [[nodiscard]] std::string encodeMinimalAddPlayer(ports::MinimalAddPlayerSpec const&) const override;
    [[nodiscard]] std::vector<ports::PlayerListEntrySummary> parsePlayerListEntries(std::string_view) const noexcept override;
    [[nodiscard]] std::optional<std::string> remapPlayerListFirstEntry(
        std::string_view, std::optional<int64_t>, std::optional<Uuid>, int64_t, Uuid const&
    ) const override;
    [[nodiscard]] std::string encodeMovePlayer(ports::MovePlayerSpec const&) const override;
    [[nodiscard]] std::string encodeMoveAbsoluteActor(ports::MoveAbsoluteActorSpec const&) const override;
    [[nodiscard]] bool parseSubChunkPacketEntries(std::string_view, std::vector<ports::SubChunkEntryData>&) const override;
    [[nodiscard]] std::optional<ports::DecodedSubChunkRequest> decodeSubChunkRequestPacket(std::string_view) const noexcept override;
    [[nodiscard]] std::string encodeSubChunkResponsePacket(
        int32_t dimension, int32_t centerX, int32_t centerY, int32_t centerZ,
        std::span<ports::SubChunkRequestOffset const>, Index const&,
        std::size_t* outMatchedCount = nullptr, std::size_t* outAllAirCount = nullptr
    ) const override;
    [[nodiscard]] ports::EncodedPersistentChunkPackets
    encodePersistentChunkPackets(core::format::PersistentChunkColumn const&) const override;
    [[nodiscard]] std::optional<int32_t> extractPacketDimension(uint16_t, std::string_view) const noexcept override;
};

} // namespace playback::platform::android
