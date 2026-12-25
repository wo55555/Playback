#pragma once

#include "playback/core/model/BlockOverride.h"
#include "playback/core/protocol/PacketIds.h"

#include <cstdint>
#include <optional>
#include <string_view>

namespace playback::core::replay {

inline constexpr int32_t kSignedUpdateBlockYProtocolVersion = 944;

struct UpdateBlockCoords {
    int32_t  x{0};
    int32_t  y{0};
    int32_t  z{0};
    uint32_t runtimeId{0};
    uint32_t layer{0};
};

namespace detail {

template <typename UInt>
[[nodiscard]] inline bool readVarUint(std::string_view& bytes, UInt& value) noexcept {
    value = 0;
    for (unsigned shift = 0; shift < sizeof(UInt) * 8; shift += 7) {
        if (bytes.empty()) return false;
        auto const b = static_cast<uint8_t>(bytes.front());
        bytes.remove_prefix(1);
        if ((b & 127u) > (~UInt{0} >> shift)) return false;
        value |= static_cast<UInt>(b & 127u) << shift;
        if ((b & 128u) == 0) return shift == 0 || b != 0;
    }
    return false;
}

[[nodiscard]] inline bool readVarInt(std::string_view& bytes, int32_t& value) noexcept {
    uint32_t raw = 0;
    if (!readVarUint(bytes, raw)) return false;
    value = static_cast<int32_t>(raw >> 1) ^ -static_cast<int32_t>(raw & 1u);
    return true;
}

} // namespace detail

[[nodiscard]] inline std::optional<UpdateBlockCoords>
parseUpdateBlockCoords(uint16_t packetId, std::string_view payload, int32_t protocolVersion) noexcept {
    using namespace protocol::PacketIds;
    if (packetId != UpdateBlock && packetId != UpdateBlockSynced) {
        return std::nullopt;
    }

    UpdateBlockCoords coords{};
    if (!detail::readVarInt(payload, coords.x)) return std::nullopt;
    if (protocolVersion >= kSignedUpdateBlockYProtocolVersion) {
        if (!detail::readVarInt(payload, coords.y)) return std::nullopt;
    } else {
        uint32_t unsignedY = 0;
        if (!detail::readVarUint(payload, unsignedY)) return std::nullopt;
        coords.y = static_cast<int32_t>(unsignedY);
    }
    if (!detail::readVarInt(payload, coords.z)) return std::nullopt;

    uint32_t flags = 0;
    if (!detail::readVarUint(payload, coords.runtimeId)) return std::nullopt;
    if (!detail::readVarUint(payload, flags)) return std::nullopt;
    if (!detail::readVarUint(payload, coords.layer)) return std::nullopt;

    if (packetId == UpdateBlockSynced) {
        uint64_t entityUniqueId = 0;
        uint64_t updateType     = 0;
        if (!detail::readVarUint(payload, entityUniqueId)) return std::nullopt;
        if (!detail::readVarUint(payload, updateType)) return std::nullopt;
    }

    return coords;
}

[[nodiscard]] inline bool shouldSuppressRecordedBlockPacket(
    uint16_t                       packetId,
    std::string_view               payload,
    int32_t                        dim,
    int32_t                        protocolVersion,
    model::BlockOverrideSet const& overrides
) noexcept {
    if (overrides.isDefault()) return false;
    if (packetId != protocol::PacketIds::UpdateBlock && packetId != protocol::PacketIds::UpdateBlockSynced) {
        return false;
    }
    auto const coords = parseUpdateBlockCoords(packetId, payload, protocolVersion);
    if (!coords) return false;
    return overrides.find(dim, coords->x, coords->y, coords->z, coords->layer) != nullptr;
}

} // namespace playback::core::replay
