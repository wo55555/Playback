#include "playback/core/protocol/BedrockWireCodec.h"

#include "playback/core/format/ByteBuffer.h"

#include <cmath>
#include <cstddef>
#include <cstring>
#include <limits>
#include <utility>

namespace playback::core::protocol {

namespace {

constexpr uint64_t kMaxWireStringLength = 256;

[[nodiscard]] bool readUuidBytes(format::ByteBuffer& buf, std::array<uint8_t, 16>& outUuid) noexcept {
    auto const data = buf.view();
    if (buf.mReadPointer > data.size() || outUuid.size() > data.size() - buf.mReadPointer) {
        return false;
    }
    std::memcpy(outUuid.data(), data.data() + buf.mReadPointer, outUuid.size());
    buf.mReadPointer += outUuid.size();
    return true;
}

[[nodiscard]] bool readFiniteFloat(format::ByteBuffer& buf, float& outValue) noexcept {
    auto res = buf.getFloat();
    if (!res || !std::isfinite(res.value())) {
        return false;
    }
    outValue = res.value();
    return true;
}

[[nodiscard]] bool readFiniteVec3(format::ByteBuffer& buf, float& x, float& y, float& z) noexcept {
    return readFiniteFloat(buf, x) && readFiniteFloat(buf, y) && readFiniteFloat(buf, z);
}

constexpr uint32_t kMaxDimensionDefinitionCount = 256;

[[nodiscard]] std::optional<DimensionDataPacketView> parseDimensionDataV2660(std::string_view payload) noexcept {
    format::ByteBuffer      buf(payload);
    DimensionDataPacketView out;

    auto const countRes = buf.getUnsignedVarInt();
    if (!countRes || countRes.value() > kMaxDimensionDefinitionCount) {
        return std::nullopt;
    }

    out.definitions.reserve(countRes.value());
    for (uint32_t index = 0; index < countRes.value(); ++index) {
        DimensionDefinitionView entry;

        auto nameRes = buf.getString(kMaxWireStringLength);
        if (!nameRes) {
            return std::nullopt;
        }
        entry.name = std::move(nameRes.value());

        auto const minHeightRes   = buf.getVarInt();
        auto const heightRangeRes = buf.getVarInt();
        if (!minHeightRes || !heightRangeRes || heightRangeRes.value() <= 0) {
            return std::nullopt;
        }
        int64_t const maxHeight64 =
            static_cast<int64_t>(minHeightRes.value()) + static_cast<int64_t>(heightRangeRes.value());
        if (maxHeight64 < std::numeric_limits<int32_t>::min() || maxHeight64 > std::numeric_limits<int32_t>::max()) {
            return std::nullopt;
        }
        entry.minHeight = minHeightRes.value();
        entry.maxHeight = static_cast<int32_t>(maxHeight64);

        auto const generatorTypeRes = buf.getVarInt();
        if (!generatorTypeRes) {
            return std::nullopt;
        }
        entry.generatorType = generatorTypeRes.value();

        auto const dimensionTypeRes = buf.getVarInt();
        if (!dimensionTypeRes) {
            return std::nullopt;
        }
        entry.dimensionType = dimensionTypeRes.value();

        std::array<uint8_t, 16> packId{};
        if (!readUuidBytes(buf, packId)) {
            return std::nullopt;
        }
        entry.packId = packId;

        auto defaultBiomeRes = buf.getString(kMaxWireStringLength);
        if (!defaultBiomeRes) {
            return std::nullopt;
        }
        entry.defaultBiome = std::move(defaultBiomeRes.value());

        auto const cloudHeightRes = buf.getVarInt();
        if (!cloudHeightRes) {
            return std::nullopt;
        }
        entry.cloudHeight = cloudHeightRes.value();

        auto const renderCloudsRes = buf.getByte();
        if (!renderCloudsRes || renderCloudsRes.value() > 1u) {
            return std::nullopt;
        }
        entry.renderClouds = renderCloudsRes.value() != 0u;

        out.definitions.push_back(std::move(entry));
    }

    if (buf.mReadPointer != payload.size()) {
        return std::nullopt;
    }
    return out;
}

[[nodiscard]] std::optional<DimensionDataPacketView> parseDimensionDataLegacy(std::string_view payload) noexcept {
    format::ByteBuffer      buf(payload);
    DimensionDataPacketView out;

    auto const countRes = buf.getUnsignedVarInt();
    if (!countRes || countRes.value() > kMaxDimensionDefinitionCount) {
        return std::nullopt;
    }

    out.definitions.reserve(countRes.value());
    for (uint32_t index = 0; index < countRes.value(); ++index) {
        DimensionDefinitionView entry;

        auto nameRes = buf.getString(kMaxWireStringLength);
        if (!nameRes) {
            return std::nullopt;
        }
        entry.name = std::move(nameRes.value());

        auto const maxHeightRes     = buf.getVarInt();
        auto const minHeightRes     = buf.getVarInt();
        auto const generatorTypeRes = buf.getVarInt();
        if (!maxHeightRes || !minHeightRes || !generatorTypeRes || maxHeightRes.value() <= minHeightRes.value()) {
            return std::nullopt;
        }
        entry.minHeight     = minHeightRes.value();
        entry.maxHeight     = maxHeightRes.value();
        entry.generatorType = generatorTypeRes.value();

        out.definitions.push_back(std::move(entry));
    }

    if (buf.mReadPointer != payload.size()) {
        return std::nullopt;
    }
    return out;
}

} // namespace

std::optional<DimensionDataPacketView> parseDimensionData(std::string_view payload) noexcept {
    if (auto modern = parseDimensionDataV2660(payload)) {
        return modern;
    }
    return parseDimensionDataLegacy(payload);
}

std::optional<SetTimePacketView> parseSetTime(std::string_view payload) noexcept {
    format::ByteBuffer buf(payload);
    auto const         timeRes = buf.getVarInt();
    if (!timeRes) {
        return std::nullopt;
    }
    return SetTimePacketView{.time = timeRes.value()};
}

std::optional<LevelEventPacketView> parseLevelEvent(std::string_view payload) noexcept {
    format::ByteBuffer   buf(payload);
    LevelEventPacketView out;

    auto const eventIdRes = buf.getVarInt();
    if (!eventIdRes) {
        return std::nullopt;
    }
    out.eventId = eventIdRes.value();

    if (!readFiniteVec3(buf, out.x, out.y, out.z)) {
        return std::nullopt;
    }

    auto const dataRes = buf.getVarInt();
    if (!dataRes) {
        return std::nullopt;
    }
    out.data = dataRes.value();
    return out;
}

namespace {

constexpr uint64_t kMaxGameRuleNameLength = 64;
constexpr uint32_t kMaxGameRuleCount      = 256;

[[nodiscard]] bool isKnownGameRuleType(uint32_t type) noexcept {
    return type == static_cast<uint32_t>(GameRuleType::Invalid) || type == static_cast<uint32_t>(GameRuleType::Bool)
        || type == static_cast<uint32_t>(GameRuleType::Int) || type == static_cast<uint32_t>(GameRuleType::Float);
}

[[nodiscard]] bool readGameRuleValue(format::ByteBuffer& buf, GameRuleEntry& entry) noexcept {
    switch (entry.type) {
    case GameRuleType::Invalid:
        return true;
    case GameRuleType::Bool: {
        auto const value = buf.getByte();
        if (!value || value.value() > 1u) {
            return false;
        }
        entry.boolValue = value.value() != 0u;
        return true;
    }
    case GameRuleType::Int: {
        // GameRulesChanged writes a fixed little-endian uint32, not a zigzag varint.
        auto const value = buf.getUnsignedInt();
        if (!value) {
            return false;
        }
        entry.intBits = value.value();
        return true;
    }
    case GameRuleType::Float: {
        auto const value = buf.getFloat();
        if (!value || !std::isfinite(value.value())) {
            return false;
        }
        entry.floatValue = value.value();
        return true;
    }
    }
    return false;
}

} // namespace

std::optional<GameRulesChangedPacketView> parseGameRulesChanged(std::string_view payload) noexcept {
    format::ByteBuffer         buf(payload);
    GameRulesChangedPacketView out;

    auto const countRes = buf.getUnsignedVarInt();
    if (!countRes || countRes.value() > kMaxGameRuleCount) {
        return std::nullopt;
    }

    out.rules.reserve(countRes.value());
    for (uint32_t index = 0; index < countRes.value(); ++index) {
        GameRuleEntry entry;
        auto const    nameRes = buf.getString(kMaxGameRuleNameLength);
        if (!nameRes) {
            return std::nullopt;
        }
        entry.name = std::move(nameRes.value());

        auto const editableRes = buf.getByte();
        if (!editableRes || editableRes.value() > 1u) {
            return std::nullopt;
        }
        entry.editable = editableRes.value() != 0u;

        auto const typeRes = buf.getUnsignedVarInt();
        if (!typeRes || !isKnownGameRuleType(typeRes.value())) {
            return std::nullopt;
        }
        entry.type = static_cast<GameRuleType>(typeRes.value());
        if (!readGameRuleValue(buf, entry)) {
            return std::nullopt;
        }
        out.rules.push_back(std::move(entry));
    }
    return out;
}

std::string encodeGameRulesChanged(std::span<GameRuleEntry const> rules) {
    format::ByteBuffer buf;
    uint32_t           validCount = 0;
    for (auto const& rule : rules) {
        if (isKnownGameRuleType(static_cast<uint32_t>(rule.type))) {
            ++validCount;
        }
    }
    buf.writeUnsignedVarInt(validCount);
    for (auto const& rule : rules) {
        if (!isKnownGameRuleType(static_cast<uint32_t>(rule.type))) {
            continue;
        }
        buf.writeString(rule.name);
        buf.writeBool(rule.editable);
        buf.writeUnsignedVarInt(static_cast<uint32_t>(rule.type));
        switch (rule.type) {
        case GameRuleType::Invalid:
            break;
        case GameRuleType::Bool:
            buf.writeBool(rule.boolValue);
            break;
        case GameRuleType::Int:
            buf.writeUnsignedInt(rule.intBits);
            break;
        case GameRuleType::Float:
            buf.writeFloat(rule.floatValue);
            break;
        }
    }
    return std::string(buf.view());
}

std::optional<AddActorHeader> parseAddActorHeader(std::string_view payload) noexcept {
    format::ByteBuffer buf(payload);
    AddActorHeader     out;

    auto uidRes = buf.getVarInt64();
    if (!uidRes) {
        return std::nullopt;
    }
    out.uniqueId = uidRes.value();

    auto ridRes = buf.getUnsignedVarInt64();
    if (!ridRes) {
        return std::nullopt;
    }
    out.runtimeId = ridRes.value();

    auto actorTypeRes = buf.getString(kMaxWireStringLength);
    if (!actorTypeRes) {
        return std::nullopt;
    }
    out.actorType = std::move(actorTypeRes.value());

    if (!readFiniteVec3(buf, out.x, out.y, out.z)) {
        return std::nullopt;
    }

    float vx = 0.0f;
    float vy = 0.0f;
    float vz = 0.0f;
    if (!readFiniteVec3(buf, vx, vy, vz)) {
        return std::nullopt;
    }

    if (!readFiniteFloat(buf, out.pitch) || !readFiniteFloat(buf, out.yaw) || !readFiniteFloat(buf, out.headYaw)) {
        return std::nullopt;
    }

    auto const remaining = payload.size() - static_cast<std::size_t>(buf.mReadPointer);
    if (remaining >= sizeof(float)) {
        if (!readFiniteFloat(buf, out.bodyYaw)) {
            return std::nullopt;
        }
    } else {
        out.bodyYaw = out.yaw;
    }

    return out;
}

std::optional<int64_t> parseRemoveActorUniqueId(std::string_view payload) noexcept {
    format::ByteBuffer buf(payload);
    auto               uidRes = buf.getVarInt64();
    if (!uidRes) {
        return std::nullopt;
    }
    return uidRes.value();
}

std::optional<std::string>
adaptLevelChunkClientBiomeUpdate(std::string_view payload, bool targetIncludesClientBiomeUpdate) {
    format::ByteBuffer buf(payload);
    if (!buf.getVarInt() || !buf.getVarInt() || !buf.getVarInt() || !buf.getUnsignedVarInt()) return std::nullopt;

    auto const hasLimit = buf.getByte();
    if (!hasLimit || (hasLimit.value() != 0u && !buf.getVarInt())) return std::nullopt;
    if (!buf.getByte()) return std::nullopt; // CacheEnabled
    auto const cacheMetaCount = buf.getUnsignedVarInt();
    if (!cacheMetaCount) return std::nullopt;
    for (uint32_t i = 0; i < cacheMetaCount.value(); ++i) {
        if (!buf.getUnsignedInt64()) return std::nullopt;
    }

    auto const dataLen = buf.getUnsignedVarInt();
    if (!dataLen || dataLen.value() > payload.size() - buf.mReadPointer) return std::nullopt;
    buf.mReadPointer += dataLen.value();

    auto const remaining = payload.size() - static_cast<std::size_t>(buf.mReadPointer);
    if (remaining == 1u && !targetIncludesClientBiomeUpdate) {
        return std::string(payload.substr(0, payload.size() - 1u));
    }
    if (remaining == 0u && targetIncludesClientBiomeUpdate) return std::string(payload) + '\0';
    return std::nullopt;
}

std::optional<int32_t> parseRequestNetworkSettingsProtocolVersion(std::string_view payload) noexcept {
    if (payload.size() < 4) {
        return std::nullopt;
    }
    uint32_t const raw = (static_cast<uint32_t>(static_cast<uint8_t>(payload[0])) << 24)
                       | (static_cast<uint32_t>(static_cast<uint8_t>(payload[1])) << 16)
                       | (static_cast<uint32_t>(static_cast<uint8_t>(payload[2])) << 8)
                       | static_cast<uint32_t>(static_cast<uint8_t>(payload[3]));
    int32_t const value = static_cast<int32_t>(raw);
    if (value <= 0) {
        return std::nullopt;
    }
    return value;
}

std::string encodeRequestNetworkSettingsPayload(int32_t protocolVersion) {
    uint32_t const raw = static_cast<uint32_t>(protocolVersion);
    std::string    out(4, '\0');
    out[0] = static_cast<char>((raw >> 24) & 0xFFu);
    out[1] = static_cast<char>((raw >> 16) & 0xFFu);
    out[2] = static_cast<char>((raw >> 8) & 0xFFu);
    out[3] = static_cast<char>(raw & 0xFFu);
    return out;
}

std::optional<SetDisplayObjectiveHeader> parseSetDisplayObjectiveHeader(std::string_view payload) noexcept {
    constexpr uint64_t kMaxObjectiveStringLength = 4096;

    format::ByteBuffer buf(payload);
    auto               displaySlotRes = buf.getString(kMaxObjectiveStringLength);
    if (!displaySlotRes) {
        return std::nullopt;
    }
    auto objectiveNameRes = buf.getString(kMaxObjectiveStringLength);
    if (!objectiveNameRes) {
        return std::nullopt;
    }
    return SetDisplayObjectiveHeader{
        .displaySlot   = std::move(displaySlotRes.value()),
        .objectiveName = std::move(objectiveNameRes.value()),
    };
}

std::optional<std::string> parseRemoveObjectiveName(std::string_view payload) noexcept {
    constexpr uint64_t kMaxObjectiveStringLength = 4096;

    format::ByteBuffer buf(payload);
    auto               nameRes = buf.getString(kMaxObjectiveStringLength);
    if (!nameRes || buf.mReadPointer != payload.size()) {
        return std::nullopt;
    }
    return std::move(nameRes.value());
}

std::string encodeRemoveObjective(std::string_view objectiveName) {
    format::ByteBuffer buf;
    buf.writeString(objectiveName);
    return std::move(buf.mBuffer);
}

std::optional<ContainerOpenHeader> parseContainerOpenHeader(std::string_view payload) noexcept {
    format::ByteBuffer buf(payload);
    auto const         containerIdRes   = buf.getByte();
    auto const         containerTypeRes = buf.getByte();
    if (!containerIdRes || !containerTypeRes) {
        return std::nullopt;
    }
    auto const blockXRes = buf.getVarInt();
    auto const blockYRes = buf.getVarInt();
    auto const blockZRes = buf.getVarInt();
    auto const entityRes = buf.getVarInt64();
    if (!blockXRes || !blockYRes || !blockZRes || !entityRes || buf.mReadPointer != payload.size()) {
        return std::nullopt;
    }
    return ContainerOpenHeader{
        .containerId    = static_cast<int8_t>(containerIdRes.value()),
        .containerType  = static_cast<int8_t>(containerTypeRes.value()),
        .blockX         = blockXRes.value(),
        .blockY         = blockYRes.value(),
        .blockZ         = blockZRes.value(),
        .entityUniqueId = entityRes.value(),
    };
}

std::optional<ContainerCloseHeader> parseContainerCloseHeader(std::string_view payload) noexcept {
    format::ByteBuffer buf(payload);
    auto const         containerIdRes     = buf.getByte();
    auto const         containerTypeRes   = buf.getByte();
    auto const         serverInitiatedRes = buf.getByte();
    if (!containerIdRes || !containerTypeRes || !serverInitiatedRes || serverInitiatedRes.value() > 1u
        || buf.mReadPointer != payload.size()) {
        return std::nullopt;
    }
    return ContainerCloseHeader{
        .containerId          = static_cast<int8_t>(containerIdRes.value()),
        .containerType        = static_cast<int8_t>(containerTypeRes.value()),
        .serverInitiatedClose = serverInitiatedRes.value() != 0u,
    };
}

std::string encodeContainerClose(int8_t containerId, int8_t containerType, bool serverInitiatedClose) {
    format::ByteBuffer buf;
    buf.writeByte(static_cast<uint8_t>(containerId));
    buf.writeByte(static_cast<uint8_t>(containerType));
    buf.writeBool(serverInitiatedClose);
    return std::move(buf.mBuffer);
}

std::optional<UpdateTradeHeader> parseUpdateTradeHeader(std::string_view payload) noexcept {
    format::ByteBuffer buf(payload);
    auto const         containerIdRes   = buf.getByte();
    auto const         containerTypeRes = buf.getByte();
    if (!containerIdRes || !containerTypeRes) {
        return std::nullopt;
    }
    auto const sizeRes              = buf.getVarInt();
    auto const traderTierRes        = buf.getVarInt();
    auto const entityRes            = buf.getVarInt64();
    auto const lastTradingPlayerRes = buf.getVarInt64();
    if (!sizeRes || !traderTierRes || !entityRes || !lastTradingPlayerRes) {
        return std::nullopt;
    }
    return UpdateTradeHeader{
        .containerId       = static_cast<int8_t>(containerIdRes.value()),
        .containerType     = static_cast<int8_t>(containerTypeRes.value()),
        .size              = sizeRes.value(),
        .traderTier        = traderTierRes.value(),
        .entityUniqueId    = entityRes.value(),
        .lastTradingPlayer = lastTradingPlayerRes.value(),
    };
}

std::optional<UpdateEquipHeader> parseUpdateEquipHeader(std::string_view payload) noexcept {
    format::ByteBuffer buf(payload);
    auto const         containerIdRes   = buf.getByte();
    auto const         containerTypeRes = buf.getByte();
    if (!containerIdRes || !containerTypeRes) {
        return std::nullopt;
    }
    auto const sizeRes   = buf.getVarInt();
    auto const entityRes = buf.getVarInt64();
    if (!sizeRes || !entityRes) {
        return std::nullopt;
    }
    return UpdateEquipHeader{
        .containerId    = static_cast<int8_t>(containerIdRes.value()),
        .containerType  = static_cast<int8_t>(containerTypeRes.value()),
        .size           = sizeRes.value(),
        .entityUniqueId = entityRes.value(),
    };
}

} // namespace playback::core::protocol
