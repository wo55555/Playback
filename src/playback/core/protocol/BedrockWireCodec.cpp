#include "playback/core/protocol/BedrockWireCodec.h"

#include "playback/core/format/ByteBuffer.h"

#include <cmath>
#include <cstddef>
#include <cstring>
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
    // 8. heldItem (empty NetworkItemStackDescriptor)
    buf.writeVarInt(0);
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

} // namespace playback::core::protocol
