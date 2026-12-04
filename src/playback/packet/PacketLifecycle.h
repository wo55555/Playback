#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

enum class MinecraftPacketIds : int;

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
    std::optional<MinecraftPacketIds> supersedes;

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

[[nodiscard]] PacketLifecycleSemantics describePacketLifecycle(MinecraftPacketIds packetId);
[[nodiscard]] bool                     isLeviLaminaRegisterPacket(std::string_view payload) noexcept;
void                                   setIgnoredCustomPackets(std::vector<std::string> const& specs);
[[nodiscard]] bool                     isIgnoredCustomPacket(std::string_view payload) noexcept;

} // namespace playback::packet
