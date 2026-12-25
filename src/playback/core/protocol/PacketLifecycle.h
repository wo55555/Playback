#pragma once

#include "playback/core/protocol/PacketIds.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace playback::packet {

enum class PacketLifecycle { Ignore, PreWorldHandshake, SnapshotLatest, SnapshotSequence, Timeline };

[[nodiscard]] constexpr std::string_view packetLifecycleName(PacketLifecycle lifecycle) noexcept {
    switch (lifecycle) {
    case PacketLifecycle::Ignore:
        return "Ignore";
    case PacketLifecycle::PreWorldHandshake:
        return "PreWorldHandshake";
    case PacketLifecycle::SnapshotLatest:
        return "SnapshotLatest";
    case PacketLifecycle::SnapshotSequence:
        return "SnapshotSequence";
    case PacketLifecycle::Timeline:
        return "Timeline";
    }
    return "Unknown";
}

struct PacketLifecycleSemantics {
    PacketLifecycle                   lifecycle{PacketLifecycle::Timeline};
    bool                              replayEverySnapshot{};
    bool                              startsConfigurationEpoch{};
    std::optional<uint16_t>           supersedes;

    [[nodiscard]] constexpr bool isConfiguration() const noexcept {
        return lifecycle == PacketLifecycle::PreWorldHandshake || lifecycle == PacketLifecycle::SnapshotLatest
            || lifecycle == PacketLifecycle::SnapshotSequence;
    }

    [[nodiscard]] constexpr bool keepsSequence() const noexcept {
        return lifecycle == PacketLifecycle::SnapshotSequence;
    }

    [[nodiscard]] constexpr bool shouldReplayEverySnapshot() const noexcept {
        return replayEverySnapshot || keepsSequence();
    }
};

[[nodiscard]] PacketLifecycleSemantics describePacketLifecycle(uint16_t packetId) noexcept;

template <typename Enum>
    requires std::is_enum_v<Enum>
[[nodiscard]] inline PacketLifecycleSemantics describePacketLifecycle(Enum packetId) noexcept {
    using Underlying = std::underlying_type_t<Enum>;
    auto const raw   = static_cast<Underlying>(packetId);
    if constexpr (std::is_signed_v<Underlying>) {
        if (raw < 0) return {};
    }
    if (static_cast<uint64_t>(raw) > 0xFFFFu) return {};
    return describePacketLifecycle(static_cast<uint16_t>(raw));
}
[[nodiscard]] bool                     isLeviLaminaRegisterPacket(std::string_view payload) noexcept;
void                                   setIgnoredCustomPackets(std::vector<std::string> const& specs);
[[nodiscard]] bool                     isIgnoredCustomPacket(std::string_view payload) noexcept;

[[nodiscard]] constexpr bool isEntityMovementPacket(uint16_t packetId) noexcept {
    return packetId == core::protocol::PacketIds::MoveAbsoluteActor
        || packetId == core::protocol::PacketIds::MoveDeltaActor || packetId == core::protocol::PacketIds::MovePlayer;
}

[[nodiscard]] constexpr std::optional<uint64_t>
readMovementPacketRuntimeId(uint16_t packetId, std::string_view payload) noexcept {
    if (!isEntityMovementPacket(packetId) || payload.empty()) {
        return std::nullopt;
    }
    uint64_t value = 0;
    unsigned shift = 0;
    for (char ch : payload) {
        if (shift >= 64) {
            return std::nullopt;
        }
        auto const byte  = static_cast<uint8_t>(ch);
        value           |= static_cast<uint64_t>(byte & 0x7Fu) << shift;
        if ((byte & 0x80u) == 0) {
            return value;
        }
        shift += 7;
    }
    return std::nullopt;
}

} // namespace playback::packet
