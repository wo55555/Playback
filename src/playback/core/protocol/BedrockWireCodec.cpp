#include "playback/core/protocol/BedrockWireCodec.h"

#include "playback/core/format/ByteBuffer.h"
#include "playback/core/format/PersistentChunkCodec.h"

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

[[nodiscard]] uint8_t quantizeRotationByte(float degrees) noexcept {
    if (!std::isfinite(degrees)) {
        return 0u;
    }
    float const   wrapped = std::fmod(degrees, 360.0f);
    int32_t const scaled  = static_cast<int32_t>(std::floor(wrapped * 256.0f / 360.0f));
    return static_cast<uint8_t>(static_cast<int8_t>(scaled));
}

struct PlayerListFirstAddMeta {
    uint32_t               count{0};
    std::size_t            uuidOffset{0};
    std::size_t            uniqueIdOffset{0};
    std::size_t            uniqueIdEndOffset{0};
    PlayerListEntrySummary summary;
};

[[nodiscard]] std::optional<PlayerListFirstAddMeta>
parsePlayerListAddEntryFields(format::ByteBuffer& buf, uint32_t count) noexcept {
    PlayerListFirstAddMeta meta;
    meta.count            = count;
    meta.uuidOffset       = static_cast<std::size_t>(buf.mReadPointer);
    meta.summary.isRemove = false;
    if (!readUuidBytes(buf, meta.summary.uuid)) {
        return std::nullopt;
    }
    meta.uniqueIdOffset = static_cast<std::size_t>(buf.mReadPointer);
    auto uniqueIdRes    = buf.getVarInt64();
    if (!uniqueIdRes) {
        return std::nullopt;
    }
    meta.summary.uniqueId  = uniqueIdRes.value();
    meta.uniqueIdEndOffset = static_cast<std::size_t>(buf.mReadPointer);

    auto nameRes = buf.getString(kMaxWireStringLength);
    if (!nameRes) {
        return std::nullopt;
    }
    meta.summary.name = std::move(nameRes.value());
    return meta;
}

[[nodiscard]] std::optional<PlayerListFirstAddMeta> parsePlayerListFirstAddMeta(std::string_view payload) noexcept {
    if (payload.empty()) {
        return std::nullopt;
    }

    uint8_t const      b0 = static_cast<uint8_t>(payload[0]);
    format::ByteBuffer buf(payload);

    // Format B (<= 1.26.30): [action=0][count:varuint32][uuid16][uniqueId:zigzag64][name:string]...
    if (b0 == 0x00) {
        buf.mReadPointer = 1;
        auto countRes    = buf.getUnsignedVarInt();
        if (!countRes || countRes.value() == 0) {
            return std::nullopt;
        }
        return parsePlayerListAddEntryFields(buf, countRes.value());
    }

    // Disambiguate b0 == 0x01: Format A with count == 1 AddEntry starts with [0x01][0x01][0x00] and is > 19 bytes,
    // whereas Format B Remove with count == 1 has payload.size() == 18.
    if (b0 == 0x01) {
        if (payload.size() > 19 && static_cast<uint8_t>(payload[1]) == 0x01
            && static_cast<uint8_t>(payload[2]) == 0x00) {
            buf.mReadPointer = 3;
            return parsePlayerListAddEntryFields(buf, 1u);
        }
        return std::nullopt;
    }

    // Format A (>= 1.26.40): [count:varuint32 >= 2][variantIndex:u8][mAction:u8]...
    auto countRes = buf.getUnsignedVarInt();
    if (!countRes || countRes.value() < 2) {
        return std::nullopt;
    }
    auto variantRes = buf.getByte();
    auto actionRes  = buf.getByte();
    if (!variantRes || !actionRes || variantRes.value() != 1u || actionRes.value() != 0u) {
        return std::nullopt;
    }
    return parsePlayerListAddEntryFields(buf, countRes.value());
}

} // namespace

namespace {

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

std::optional<StartGameIdentity> parseStartGameIdentity(std::string_view payload) noexcept {
    format::ByteBuffer buf(payload);
    StartGameIdentity  out;

    auto uidRes = buf.getVarInt64();
    if (!uidRes) {
        return std::nullopt;
    }
    out.entityUniqueId = uidRes.value();

    auto ridRes = buf.getUnsignedVarInt64();
    if (!ridRes) {
        return std::nullopt;
    }
    out.runtimeId = ridRes.value();

    auto gameTypeRes = buf.getVarInt();
    if (!gameTypeRes) {
        return std::nullopt;
    }
    out.gameType = gameTypeRes.value();

    if (!readFiniteVec3(buf, out.x, out.y, out.z)) {
        return std::nullopt;
    }
    if (!readFiniteFloat(buf, out.pitch) || !readFiniteFloat(buf, out.yaw)) {
        return std::nullopt;
    }

    return out;
}

std::optional<AddPlayerHeader> parseAddPlayerHeader(std::string_view payload) noexcept {
    format::ByteBuffer buf(payload);
    AddPlayerHeader    out;

    if (!readUuidBytes(buf, out.uuid)) {
        return std::nullopt;
    }

    auto nameRes = buf.getString(kMaxWireStringLength);
    if (!nameRes) {
        return std::nullopt;
    }
    out.name = std::move(nameRes.value());

    auto ridRes = buf.getUnsignedVarInt64();
    if (!ridRes) {
        return std::nullopt;
    }
    out.runtimeId = ridRes.value();

    auto platformOnlineIdRes = buf.getString(kMaxWireStringLength);
    if (!platformOnlineIdRes) {
        return std::nullopt;
    }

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

    return out;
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

std::string encodeMinimalAddPlayer(MinimalAddPlayerSpec const& spec) {
    format::ByteBuffer buf;

    // 1. uuid (16 raw bytes)
    buf.write(spec.uuid.data(), spec.uuid.size());
    // 2. name
    buf.writeString(spec.name);
    // 3. runtimeId
    buf.writeUnsignedVarInt64(spec.runtimeId);
    // 4. platformOnlineId ("")
    buf.writeUnsignedVarInt(0);
    // 5. pos (x, y, z)
    buf.writeFloat(spec.x);
    buf.writeFloat(spec.y);
    buf.writeFloat(spec.z);
    // 6. vel (0, 0, 0)
    buf.writeFloat(0.0f);
    buf.writeFloat(0.0f);
    buf.writeFloat(0.0f);
    // 7. rot (pitch, yaw, headYaw)
    buf.writeFloat(spec.pitch);
    buf.writeFloat(spec.yaw);
    buf.writeFloat(spec.headYaw);
    // 8. heldItem (empty Cereal NetworkItemStackDescriptor: 8 zero bytes on 1.26.x)
    static constexpr uint8_t kEmptyHeldItem[8]{};
    buf.write(kEmptyHeldItem, sizeof(kEmptyHeldItem));
    // 9. gameType
    buf.writeVarInt(spec.gameType);
    // 10. entityData (empty SynchedActorData)
    buf.writeUnsignedVarInt(0);
    // 11. properties (empty PropertySyncData: 0 ints, 0 floats)
    buf.writeUnsignedVarInt(0);
    buf.writeUnsignedVarInt(0);
    // 12. abilitiesData
    buf.writeUnsignedInt64(static_cast<uint64_t>(spec.uniqueId));
    buf.writeByte(0);           // playerPermission
    buf.writeByte(0);           // commandPermission
    buf.writeUnsignedVarInt(1); // layerCount
    static constexpr uint8_t kBaseLayerType[2]{0x01, 0x00};
    buf.write(kBaseLayerType, sizeof(kBaseLayerType)); // uint16_t(1) LE
    buf.writeUnsignedInt(0x000fffffu);                 // abilitiesSet
    buf.writeUnsignedInt(0u);                          // abilityValues
    buf.writeFloat(0.05f);                             // flySpeed
    buf.writeFloat(1.0f);                              // verticalFlySpeed
    buf.writeFloat(0.1f);                              // walkSpeed
    // 13. links
    buf.writeUnsignedVarInt(0);
    // 14. optional PassengerOfBlockArguments (1.26.60+)
    if (spec.includePassengerOfBlockOptional) {
        buf.writeByte(0);
    }
    // 15. deviceId ("")
    buf.writeUnsignedVarInt(0);
    // 16. buildPlatform (-1 LE)
    buf.writeUnsignedInt(static_cast<uint32_t>(int32_t{-1}));

    return std::move(buf.mBuffer);
}

std::vector<PlayerListEntrySummary> parsePlayerListHeaderEntries(std::string_view payload) noexcept {
    if (payload.empty()) {
        return {};
    }

    if (auto addMeta = parsePlayerListFirstAddMeta(payload)) {
        std::vector<PlayerListEntrySummary> out;
        out.push_back(std::move(addMeta->summary));
        return out;
    }

    uint8_t const      b0 = static_cast<uint8_t>(payload[0]);
    format::ByteBuffer buf(payload);

    if (b0 == 0x01) {
        // Format A RemoveEntry with count == 1: [0x01][0x00][0x01][uuid16] (19 bytes)
        if (payload.size() == 19 && static_cast<uint8_t>(payload[1]) == 0x00
            && static_cast<uint8_t>(payload[2]) == 0x01) {
            buf.mReadPointer = 3;
            PlayerListEntrySummary entry;
            entry.isRemove = true;
            if (!readUuidBytes(buf, entry.uuid)) {
                return {};
            }
            return {entry};
        }

        // Format B Remove: [action=1][count:varuint32][count * uuid16]
        buf.mReadPointer = 1;
        auto countRes    = buf.getUnsignedVarInt();
        if (!countRes || countRes.value() == 0) {
            return {};
        }
        uint32_t const count     = countRes.value();
        uint64_t const remaining = payload.size() - buf.mReadPointer;
        if (remaining != static_cast<uint64_t>(count) * 16ull) {
            return {};
        }

        std::vector<PlayerListEntrySummary> out;
        out.reserve(count);
        for (uint32_t i = 0; i < count; ++i) {
            PlayerListEntrySummary entry;
            entry.isRemove = true;
            if (!readUuidBytes(buf, entry.uuid)) {
                return {};
            }
            out.push_back(std::move(entry));
        }
        return out;
    }

    if (b0 >= 0x02) {
        // Format A RemoveEntry with count >= 2: count * [variant=0][action=1][uuid16] (18 bytes each)
        auto countRes = buf.getUnsignedVarInt();
        if (!countRes || countRes.value() < 2) {
            return {};
        }
        uint32_t const count     = countRes.value();
        uint64_t const remaining = payload.size() - buf.mReadPointer;
        if (remaining < static_cast<uint64_t>(count) * 18ull) {
            return {};
        }

        std::vector<PlayerListEntrySummary> out;
        out.reserve(count);
        for (uint32_t i = 0; i < count; ++i) {
            auto variantRes = buf.getByte();
            auto actionRes  = buf.getByte();
            if (!variantRes || !actionRes || variantRes.value() != 0u || actionRes.value() != 1u) {
                return {};
            }
            PlayerListEntrySummary entry;
            entry.isRemove = true;
            if (!readUuidBytes(buf, entry.uuid)) {
                return {};
            }
            out.push_back(std::move(entry));
        }
        return out;
    }

    return {};
}

std::optional<std::string> remapPlayerListFirstEntry(
    std::string_view                       payload,
    std::optional<int64_t>                 matchUniqueId,
    std::optional<std::array<uint8_t, 16>> matchUuid,
    int64_t                                targetUniqueId,
    std::array<uint8_t, 16> const&         targetUuid
) {
    auto addMeta = parsePlayerListFirstAddMeta(payload);
    if (!addMeta) {
        return std::nullopt;
    }

    bool matched = false;
    if (matchUniqueId.has_value() && matchUuid.has_value()) {
        matched = (addMeta->summary.uniqueId == *matchUniqueId) && (addMeta->summary.uuid == *matchUuid);
    } else if (matchUniqueId.has_value()) {
        matched = (addMeta->summary.uniqueId == *matchUniqueId);
    } else if (matchUuid.has_value()) {
        matched = (addMeta->summary.uuid == *matchUuid);
    } else {
        matched = (addMeta->count == 1u);
    }

    if (!matched) {
        return std::nullopt;
    }

    format::ByteBuffer out;
    out.write(payload.data(), addMeta->uuidOffset);
    out.write(targetUuid.data(), targetUuid.size());
    out.writeVarInt64(targetUniqueId);
    out.write(payload.data() + addMeta->uniqueIdEndOffset, payload.size() - addMeta->uniqueIdEndOffset);
    return std::move(out.mBuffer);
}

std::string encodeMovePlayer(
    uint64_t runtimeId,
    float    x,
    float    y,
    float    z,
    float    pitch,
    float    yaw,
    float    headYaw,
    bool     onGround,
    uint64_t tick,
    bool     teleport,
    bool     includeTeleportDataOptional
) {
    format::ByteBuffer buf;
    buf.writeUnsignedVarInt64(runtimeId);
    buf.writeFloat(x);
    buf.writeFloat(y);
    buf.writeFloat(z);
    buf.writeFloat(pitch);
    buf.writeFloat(yaw);
    buf.writeFloat(headYaw);
    buf.writeByte(teleport ? uint8_t{2} : uint8_t{0});
    buf.writeBool(onGround);
    buf.writeUnsignedVarInt64(0); // ridingRuntimeId
    if (includeTeleportDataOptional) {
        buf.writeBool(teleport);
        if (teleport) {
            buf.writeUnsignedInt(0); // teleportCause
            buf.writeUnsignedInt(0); // sourceEntityType
        }
    } else if (teleport) {
        buf.writeUnsignedInt(0); // teleportCause
        buf.writeUnsignedInt(0); // sourceEntityType
    }
    buf.writeUnsignedVarInt64(tick);
    return std::move(buf.mBuffer);
}

std::string encodeMoveAbsoluteActor(
    uint64_t runtimeId,
    float    x,
    float    y,
    float    z,
    float    pitch,
    float    yaw,
    float    headYaw,
    bool     onGround,
    bool     teleport
) {
    format::ByteBuffer buf;
    buf.writeUnsignedVarInt64(runtimeId);
    buf.writeByte(static_cast<uint8_t>((onGround ? 1u : 0u) | (teleport ? 2u : 0u)));
    buf.writeFloat(x);
    buf.writeFloat(y);
    buf.writeFloat(z);
    buf.writeByte(quantizeRotationByte(pitch));
    buf.writeByte(quantizeRotationByte(yaw));
    buf.writeByte(quantizeRotationByte(headYaw));
    return std::move(buf.mBuffer);
}

std::size_t SubChunkCoordHash::operator()(SubChunkCoord const& c) const noexcept {
    uint64_t h   = static_cast<uint64_t>(static_cast<uint32_t>(c.dimension));
    auto     mix = [&h](int32_t v) noexcept {
        h ^= static_cast<uint64_t>(static_cast<uint32_t>(v)) + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    };
    mix(c.x);
    mix(c.y);
    mix(c.z);
    return static_cast<std::size_t>(h);
}

bool parseSubChunkPacketEntries(std::string_view payload, std::vector<IndexedSubChunkEntry>& out) {
    format::ByteBuffer buf(payload);

    if (!buf.getByte()) { // cacheEnabled
        return false;
    }
    auto const dimRes = buf.getVarInt();
    if (!dimRes) {
        return false;
    }
    auto const cxRes = buf.getUnsignedInt();
    auto const cyRes = buf.getUnsignedInt();
    auto const czRes = buf.getUnsignedInt();
    if (!cxRes || !cyRes || !czRes) {
        return false;
    }
    auto const countRes = buf.getUnsignedVarInt();
    if (!countRes || countRes.value() > 8192u) {
        return false;
    }

    int32_t const  dimension = dimRes.value();
    int32_t const  centerX   = static_cast<int32_t>(cxRes.value());
    int32_t const  centerY   = static_cast<int32_t>(cyRes.value());
    int32_t const  centerZ   = static_cast<int32_t>(czRes.value());
    uint32_t const count     = countRes.value();

    auto skipBytes = [&buf, payloadSize = payload.size()](uint64_t len) noexcept -> bool {
        if (buf.mReadPointer > payloadSize || len > payloadSize - buf.mReadPointer) {
            return false;
        }
        buf.mReadPointer += len;
        return true;
    };

    auto skipHeightMapRows = [&buf, &skipBytes]() noexcept -> bool {
        for (int row = 0; row < 16; ++row) {
            auto const rowLenRes = buf.getUnsignedVarInt();
            if (!rowLenRes || !skipBytes(rowLenRes.value())) {
                return false;
            }
        }
        return true;
    };

    std::vector<IndexedSubChunkEntry> parsed;
    parsed.reserve(count);

    for (uint32_t i = 0; i < count; ++i) {
        auto const dxRes = buf.getByte();
        auto const dyRes = buf.getByte();
        auto const dzRes = buf.getByte();
        if (!dxRes || !dyRes || !dzRes) {
            return false;
        }
        auto const dx = static_cast<int8_t>(dxRes.value());
        auto const dy = static_cast<int8_t>(dyRes.value());
        auto const dz = static_cast<int8_t>(dzRes.value());

        std::size_t const tailStart = static_cast<std::size_t>(buf.mReadPointer);

        // 1. mResult
        if (!buf.getByte()) {
            return false;
        }
        // 2. hasSerialized + optional serialized subchunk data
        auto const hasSerializedRes = buf.getByte();
        if (!hasSerializedRes) {
            return false;
        }
        if (hasSerializedRes.value() != 0u) {
            auto const dataLenRes = buf.getUnsignedVarInt();
            if (!dataLenRes || !skipBytes(dataLenRes.value())) {
                return false;
            }
        }
        // 3. heightMapType + hasHeightMap + optional 16 rows
        if (!buf.getByte()) {
            return false;
        }
        auto const hasHeightMapRes = buf.getByte();
        if (!hasHeightMapRes) {
            return false;
        }
        if (hasHeightMapRes.value() != 0u && !skipHeightMapRows()) {
            return false;
        }
        // 4. renderHeightMapType + hasRenderHeightMap + optional 16 rows
        if (!buf.getByte()) {
            return false;
        }
        auto const hasRenderHeightMapRes = buf.getByte();
        if (!hasRenderHeightMapRes) {
            return false;
        }
        if (hasRenderHeightMapRes.value() != 0u && !skipHeightMapRows()) {
            return false;
        }
        // 5. hasBlobId + optional uint64_t
        auto const hasBlobIdRes = buf.getByte();
        if (!hasBlobIdRes) {
            return false;
        }
        if (hasBlobIdRes.value() != 0u && !buf.getUnsignedInt64()) {
            return false;
        }

        std::size_t const tailEnd = static_cast<std::size_t>(buf.mReadPointer);
        if (tailEnd < tailStart || tailEnd > payload.size()) {
            return false;
        }

        parsed.push_back(
            IndexedSubChunkEntry{
                .coord =
                    SubChunkCoord{
                                  .dimension = dimension,
                                  .x         = static_cast<int32_t>(static_cast<int64_t>(centerX) + dx),
                                  .y         = static_cast<int32_t>(static_cast<int64_t>(centerY) + dy),
                                  .z         = static_cast<int32_t>(static_cast<int64_t>(centerZ) + dz),
                                  },
                .rawTailAfterOffset = std::string(payload.substr(tailStart, tailEnd - tailStart)),
        }
        );
    }

    if (buf.mReadPointer != payload.size()) {
        return false;
    }

    out.reserve(out.size() + parsed.size());
    for (auto& entry : parsed) {
        out.push_back(std::move(entry));
    }
    return true;
}

std::optional<DecodedSubChunkRequest> decodeSubChunkRequestPacket(std::string_view payload) noexcept {
    constexpr uint32_t    kMaxRequestOffsets = 4096u;
    constexpr std::size_t kFixedHeaderBytes  = 8u;
    constexpr std::size_t kCenterBytes       = 12u;

    auto readInt32 = [](std::string_view bytes, std::size_t at) noexcept -> int32_t {
        uint32_t const raw = static_cast<uint32_t>(static_cast<uint8_t>(bytes[at]))
                           | (static_cast<uint32_t>(static_cast<uint8_t>(bytes[at + 1])) << 8)
                           | (static_cast<uint32_t>(static_cast<uint8_t>(bytes[at + 2])) << 16)
                           | (static_cast<uint32_t>(static_cast<uint8_t>(bytes[at + 3])) << 24);
        return static_cast<int32_t>(raw);
    };

    auto parseBody = [&](int32_t dimension, uint32_t count, std::size_t cursor) noexcept
        -> std::optional<DecodedSubChunkRequest> {
        if (count > kMaxRequestOffsets || cursor > payload.size()) {
            return std::nullopt;
        }
        std::size_t const bodyBytes = static_cast<std::size_t>(count) * 3u + kCenterBytes;
        if (payload.size() - cursor != bodyBytes) {
            return std::nullopt;
        }

        DecodedSubChunkRequest out;
        out.dimension = dimension;
        out.offsets.reserve(count);
        for (uint32_t i = 0; i < count; ++i) {
            out.offsets.push_back(
                SubChunkRequestOffset{
                    .dx = static_cast<int8_t>(static_cast<uint8_t>(payload[cursor])),
                    .dy = static_cast<int8_t>(static_cast<uint8_t>(payload[cursor + 1])),
                    .dz = static_cast<int8_t>(static_cast<uint8_t>(payload[cursor + 2])),
                }
            );
            cursor += 3u;
        }
        out.centerX = readInt32(payload, cursor);
        out.centerY = readInt32(payload, cursor + 4u);
        out.centerZ = readInt32(payload, cursor + 8u);
        return out;
    };

    // Prefer Cereal v5 wire format: [dimension: ZigZag varint32][count: uvarint32][count * 3B][3x int32 LE]
    {
        format::ByteBuffer buf(payload);
        auto               dimRes   = buf.getVarInt();
        auto               countRes = buf.getUnsignedVarInt();
        if (dimRes && countRes) {
            if (auto decoded = parseBody(dimRes.value(), countRes.value(), static_cast<std::size_t>(buf.mReadPointer))) {
                return decoded;
            }
        }
    }

    // Fallback to legacy fixed-width format: [dimension: int32 LE][count: uint32 LE][count * 3B][3x int32 LE]
    if (payload.size() < kFixedHeaderBytes + kCenterBytes) {
        return std::nullopt;
    }
    int32_t const  dimension = readInt32(payload, 0);
    uint32_t const count     = static_cast<uint32_t>(readInt32(payload, 4));
    return parseBody(dimension, count, kFixedHeaderBytes);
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

EncodedPersistentChunkPackets
encodePersistentChunkPackets(format::PersistentChunkColumn const& col, bool includeClientBiomeUpdate) {
    EncodedPersistentChunkPackets packets;
    format::ByteBuffer            level;
    level.writeVarInt(col.chunkX);
    level.writeVarInt(col.chunkZ);
    level.writeVarInt(col.dimensionId);
    level.writeUnsignedVarInt(0u); // Subchunks are sent separately.
    level.writeByte(1u);           // ClientRequestSubChunkLimit is present.
    level.writeVarInt(-1);
    level.writeByte(0u);           // CacheEnabled
    level.writeUnsignedVarInt(0u); // CacheMetadata
    level.writeString(col.biomesAndBorders);
    if (includeClientBiomeUpdate) level.writeByte(0u);
    packets.levelChunkPayload = level.view();
    if (col.subChunks.empty()) return packets;

    format::ByteBuffer buf;
    buf.writeByte(0u); // CacheEnabled
    buf.writeVarInt(col.dimensionId);
    buf.writeUnsignedInt(static_cast<uint32_t>(col.chunkX));
    buf.writeUnsignedInt(static_cast<uint32_t>(col.minimumSubChunkY));
    buf.writeUnsignedInt(static_cast<uint32_t>(col.chunkZ));
    buf.writeUnsignedVarInt(static_cast<uint32_t>(col.subChunks.size()));
    for (auto const& sub : col.subChunks) {
        buf.writeByte(static_cast<uint8_t>(sub.offsetX));
        buf.writeByte(static_cast<uint8_t>(sub.offsetY));
        buf.writeByte(static_cast<uint8_t>(sub.offsetZ));
        buf.writeByte(sub.allAir ? 6u : 1u); // SuccessAllAir or Success

        bool const hasSerialized = !sub.allAir || !sub.serializedSubChunk.empty();
        buf.writeBool(hasSerialized);
        if (hasSerialized) buf.writeString(sub.serializedSubChunk);

        bool const hasHeightMap = sub.heightMapType == 1 && sub.heightMapBytes.size() == 256u;
        buf.writeByte(static_cast<uint8_t>(sub.heightMapType));
        buf.writeBool(hasHeightMap);
        if (hasHeightMap) {
            for (int row = 0; row < 16; ++row) {
                buf.writeUnsignedVarInt(16u);
                buf.write(sub.heightMapBytes.data() + row * 16, 16u);
            }
        }
        buf.writeByte(0u); // renderHeightMapType
        buf.writeByte(0u); // hasRenderHeightMap
        buf.writeByte(0u); // hasBlobId
    }
    packets.subChunkPayload = buf.view();
    return packets;
}

std::string encodeSubChunkResponsePacket(
    int32_t                                                                  dimension,
    int32_t                                                                  centerX,
    int32_t                                                                  centerY,
    int32_t                                                                  centerZ,
    std::span<SubChunkRequestOffset const>                                   offsets,
    std::unordered_map<SubChunkCoord, std::string, SubChunkCoordHash> const& index,
    std::size_t*                                                             outMatchedCount,
    std::size_t*                                                             outAllAirCount
) {
    static constexpr uint8_t kSuccessAllAirTail[7]{0x06, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};

    format::ByteBuffer buf;
    buf.writeByte(0u); // cacheEnabled = false
    buf.writeVarInt(dimension);
    buf.writeUnsignedInt(static_cast<uint32_t>(centerX));
    buf.writeUnsignedInt(static_cast<uint32_t>(centerY));
    buf.writeUnsignedInt(static_cast<uint32_t>(centerZ));
    buf.writeUnsignedVarInt(static_cast<uint32_t>(offsets.size()));

    std::size_t matched = 0;
    std::size_t allAir  = 0;

    for (auto const& off : offsets) {
        buf.writeByte(static_cast<uint8_t>(off.dx));
        buf.writeByte(static_cast<uint8_t>(off.dy));
        buf.writeByte(static_cast<uint8_t>(off.dz));

        SubChunkCoord const coord{
            .dimension = dimension,
            .x         = static_cast<int32_t>(static_cast<int64_t>(centerX) + off.dx),
            .y         = static_cast<int32_t>(static_cast<int64_t>(centerY) + off.dy),
            .z         = static_cast<int32_t>(static_cast<int64_t>(centerZ) + off.dz),
        };
        if (auto const it = index.find(coord); it != index.end() && !it->second.empty()) {
            buf.write(it->second.data(), it->second.size());
            ++matched;
        } else {
            buf.write(kSuccessAllAirTail, sizeof(kSuccessAllAirTail));
            ++allAir;
        }
    }

    if (outMatchedCount != nullptr) {
        *outMatchedCount = matched;
    }
    if (outAllAirCount != nullptr) {
        *outAllAirCount = allAir;
    }
    return std::move(buf.mBuffer);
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
