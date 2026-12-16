#include "playback/ports/PacketCodec.h"

#include "playback/core/recording/LocalPlayerRemap.h"

#include <atomic>

namespace playback::ports {

// Codecs sharing this wire prefix can explicitly opt into the pure virtual's implementation.
std::optional<ActorSpawnIds> IPacketCodec::parseActorSpawnIds(std::string_view payload) const noexcept {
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

namespace {

class DefaultFallbackPacketCodec final : public IPacketCodec {
public:
    [[nodiscard]] std::optional<StartGameIdentity> parseStartGameIdentity(std::string_view) const noexcept override {
        return std::nullopt;
    }

    [[nodiscard]] bool
    parseStartGameEnvironment(std::string_view, StartGameEnvironmentValues&) const noexcept override {
        return false;
    }

    [[nodiscard]] std::optional<AddPlayerHeader> parseAddPlayerHeader(std::string_view) const noexcept override {
        return std::nullopt;
    }

    [[nodiscard]] std::string encodeMinimalAddPlayer(MinimalAddPlayerSpec const&) const override { return {}; }

    [[nodiscard]] bool
    parsePlayerListEntries(std::string_view, std::vector<PlayerListEntrySummary>&) const noexcept override {
        return false;
    }

    [[nodiscard]] LocalPlayerRemapResult remapLocalPlayerPacket(
        uint16_t packetId,
        std::string_view,
        LocalPlayerRemapSpec const& spec,
        std::optional<uint32_t>     serializationMode
    ) const override {
        auto const precondition = core::recording::classifyLocalPlayerRemapPrecondition(packetId, spec);
        if (precondition == LocalPlayerRemapStatus::NotApplicable
            || precondition == LocalPlayerRemapStatus::SourceUnresolved) {
            return {precondition, {}};
        }
        if (serializationMode && *serializationMode != 0) {
            return {LocalPlayerRemapStatus::Unsupported, {}};
        }
        return {LocalPlayerRemapStatus::Failed, {}};
    }

    [[nodiscard]] PacketTransformResult
    setPlayerSkinTrusted(std::string_view, bool, std::optional<uint32_t> serializationMode) const override {
        if (serializationMode && *serializationMode != 0) {
            return {PacketTransformStatus::Unsupported, {}};
        }
        return {PacketTransformStatus::Invalid, {}};
    }

    [[nodiscard]] PacketTransformResult
    setPlayerListSkinsTrusted(std::string_view, bool, std::optional<uint32_t> serializationMode) const override {
        if (serializationMode && *serializationMode != 0) {
            return {PacketTransformStatus::Unsupported, {}};
        }
        return {PacketTransformStatus::Invalid, {}};
    }

    [[nodiscard]] std::string encodeMovePlayer(MovePlayerSpec const&) const override { return {}; }

    [[nodiscard]] std::string encodeMoveAbsoluteActor(MoveAbsoluteActorSpec const&) const override { return {}; }

    [[nodiscard]] std::optional<LevelChunkHeader> parseLevelChunkHeader(std::string_view) const noexcept override {
        return std::nullopt;
    }

    [[nodiscard]] bool parseSubChunkPacket(std::string_view, DecodedSubChunkPacket&) const override { return false; }

    [[nodiscard]] std::string
    encodeSubChunkPacket(int32_t, int32_t, int32_t, int32_t, std::span<SubChunkEntryData const>) const override {
        return {};
    }

    [[nodiscard]] bool parseSubChunkPacketEntries(std::string_view, std::vector<SubChunkEntryData>&) const override {
        return false;
    }

    [[nodiscard]] std::optional<DecodedSubChunkRequest>
    decodeSubChunkRequestPacket(std::string_view) const noexcept override {
        return std::nullopt;
    }

    [[nodiscard]] std::string encodeSubChunkResponsePacket(
        int32_t,
        int32_t,
        int32_t,
        int32_t,
        std::span<SubChunkRequestOffset const>,
        std::unordered_map<SubChunkCoord, SubChunkEntryData, SubChunkCoordHash> const&,
        std::size_t* outMatchedCount,
        std::size_t* outAllAirCount
    ) const override {
        if (outMatchedCount) *outMatchedCount = 0;
        if (outAllAirCount) *outAllAirCount = 0;
        return {};
    }

    [[nodiscard]] EncodedPersistentChunkPackets
    encodePersistentChunkPackets(core::format::PersistentChunkColumn const&) const override {
        return {};
    }

    [[nodiscard]] std::optional<int32_t> extractPacketDimension(uint16_t, std::string_view) const noexcept override {
        return std::nullopt;
    }

    [[nodiscard]] std::optional<SetTimePacketView> parseSetTime(std::string_view) const noexcept override {
        return std::nullopt;
    }

    [[nodiscard]] std::optional<LevelEventPacketView> parseLevelEvent(std::string_view) const noexcept override {
        return std::nullopt;
    }

    [[nodiscard]] std::optional<GameRulesChangedPacketView>
    parseGameRulesChanged(std::string_view) const noexcept override {
        return std::nullopt;
    }

    [[nodiscard]] std::string encodeGameRulesChanged(std::span<GameRuleEntry const>) const override { return {}; }

    [[nodiscard]] std::optional<AddActorHeader> parseAddActorHeader(std::string_view) const noexcept override {
        return std::nullopt;
    }

    [[nodiscard]] std::optional<ActorSpawnIds> parseActorSpawnIds(std::string_view payload) const noexcept override {
        return IPacketCodec::parseActorSpawnIds(payload);
    }

    [[nodiscard]] std::optional<int64_t> parseRemoveActorUniqueId(std::string_view) const noexcept override {
        return std::nullopt;
    }

    [[nodiscard]] std::string encodeRemoveActor(int64_t) const override { return {}; }

    [[nodiscard]] std::optional<SetDisplayObjectiveHeader>
    parseSetDisplayObjectiveHeader(std::string_view) const noexcept override {
        return std::nullopt;
    }

    [[nodiscard]] std::optional<std::string> parseRemoveObjectiveName(std::string_view) const noexcept override {
        return std::nullopt;
    }

    [[nodiscard]] std::string encodeRemoveObjective(std::string_view) const override { return {}; }

    [[nodiscard]] std::optional<ContainerOpenHeader>
    parseContainerOpenHeader(std::string_view) const noexcept override {
        return std::nullopt;
    }

    [[nodiscard]] std::optional<ContainerCloseHeader>
    parseContainerCloseHeader(std::string_view) const noexcept override {
        return std::nullopt;
    }

    [[nodiscard]] std::string encodeContainerClose(int8_t, int8_t, bool) const override { return {}; }

    [[nodiscard]] std::optional<UpdateTradeHeader> parseUpdateTradeHeader(std::string_view) const noexcept override {
        return std::nullopt;
    }

    [[nodiscard]] std::optional<UpdateEquipHeader> parseUpdateEquipHeader(std::string_view) const noexcept override {
        return std::nullopt;
    }

    [[nodiscard]] std::optional<ChangeDimensionTarget> parseChangeDimension(std::string_view) const noexcept override {
        return std::nullopt;
    }
};

std::atomic<IPacketCodec*> gPacketCodec{nullptr};

} // namespace

void setPacketCodec(IPacketCodec* codec) noexcept { gPacketCodec.store(codec, std::memory_order_release); }

IPacketCodec* tryPacketCodec() noexcept { return gPacketCodec.load(std::memory_order_acquire); }

IPacketCodec& packetCodec() {
    if (auto* codec = tryPacketCodec()) {
        return *codec;
    }
    static DefaultFallbackPacketCodec fallback;
    return fallback;
}

} // namespace playback::ports
