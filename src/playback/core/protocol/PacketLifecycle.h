#pragma once

#include "playback/core/model/PacketIds.h"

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

namespace playback::core::protocol {

// A chunk can arrive before the client's own dimension changes. Check the requested destination,
// allowing either the original session or the session bound to the destination by the client.
struct ReplayTransitionChunkTarget {
    std::optional<int32_t> dimension;

    [[nodiscard]] constexpr bool allows(std::optional<int32_t> packetDimension) const noexcept {
        return dimension && dimension == packetDimension;
    }
};

template <typename DimensionStatus>
[[nodiscard]] constexpr ReplayTransitionChunkTarget replayTransitionChunkTarget(
    DimensionStatus const& transition,
    uint64_t               liveSession,
    bool                   simulationPending,
    bool                   waitingForAck,
    uint64_t               targetSession = 0
) noexcept {
    using Progress = decltype(transition.progress);
    if ((!simulationPending && !waitingForAck) || !liveSession
        || (transition.progress != Progress::Pending && transition.progress != Progress::Ready)
        || (liveSession != transition.sessionId && liveSession != targetSession)) {
        return {};
    }
    return {transition.targetDimensionId};
}

// Callers translate their own session and transport state into this.
struct ReplayPacketIsolationContext {
    bool replayActive{false};
    bool worldJoined{false};
    bool dimensionTransitionPending{false};
    bool injected{false};
    // True only for the loader registration handshake inside a custom runtime packet.
    bool customRuntimeRegistration{false};
    bool recordedItemRegistryAvailable{false};
    bool filterMovementPackets{true};
    bool dropLocalServerWorldPackets{false};
    bool containerCloseIsAck = false;
    // Native chunk adapters supply a decision even on decode failure. Other callers may already
    // have qualified dimensionTransitionPending for the specific packet.
    std::optional<bool> transitionChunkAllowed;
};

enum class ReplayPacketIsolation : uint8_t {
    Forward,
    Drop,
    ReplaceWithRecorded,
};

[[nodiscard]] constexpr bool isNativeServerPacketReplacedByReplay(uint16_t id) noexcept {
    switch (id) {
    case PacketIds::FullChunkData:
    case PacketIds::SubChunkPacket:
    case PacketIds::SetTime:
    case PacketIds::AddActor:
    case PacketIds::AddItemActor:
    case PacketIds::AddPlayer:
    case PacketIds::RemoveActor:
    case PacketIds::TakeItemActor:
    case PacketIds::MoveAbsoluteActor:
    case PacketIds::MoveDeltaActor:
    case PacketIds::PlayerEquipment:
    case PacketIds::MobArmorEquipment:
    case PacketIds::SetActorData:
    case PacketIds::SetActorMotion:
    case PacketIds::LevelEvent:
    case PacketIds::ContainerOpen:
    case PacketIds::ContainerClose:
    case 48: // PlayerHotbar
    case 49: // InventoryContent
    case 50: // InventorySlot
    case PacketIds::BlockActorData:
    case PacketIds::GameRulesChanged:
    case PacketIds::ClientboundCloseScreen:
        return true;
    default:
        return false;
    }
}

// One decision for every native server packet observed while a replay can be running. Movement corrections stay
// dropped through a dimension change when movement filtering is enabled, while the move itself is kept until the
// replay world has joined and during that change so the client can finish the transition. Local server world packets
// are dropped only when the caller asks for full world-packet suppression rather than delegating to downstream hooks,
// except container close acknowledgments and chunk streams needed to complete a dimension transition.
[[nodiscard]] constexpr ReplayPacketIsolation
decideReplayPacketIsolation(ReplayPacketIsolationContext const& context, uint16_t id) noexcept {
    if (!context.replayActive || context.injected) return ReplayPacketIsolation::Forward;
    if (id == PacketIds::ItemRegistryPacket) {
        return context.recordedItemRegistryAvailable ? ReplayPacketIsolation::ReplaceWithRecorded
                                                     : ReplayPacketIsolation::Forward;
    }
    if (id == PacketIds::CustomRuntimePacket) {
        if (context.worldJoined && !context.customRuntimeRegistration) return ReplayPacketIsolation::Drop;
        return ReplayPacketIsolation::Forward;
    }
    if (id == PacketIds::CorrectPlayerMovePredictionPacket) {
        return context.filterMovementPackets ? ReplayPacketIsolation::Drop : ReplayPacketIsolation::Forward;
    }
    if (id == PacketIds::MovePlayer) {
        if (context.filterMovementPackets && context.worldJoined && !context.dimensionTransitionPending) {
            return ReplayPacketIsolation::Drop;
        }
        return ReplayPacketIsolation::Forward;
    }
    if (context.dropLocalServerWorldPackets && isNativeServerPacketReplacedByReplay(id)) {
        if (id == PacketIds::ContainerClose && context.containerCloseIsAck) return ReplayPacketIsolation::Forward;
        if ((id == PacketIds::FullChunkData || id == PacketIds::SubChunkPacket)
            && context.transitionChunkAllowed.value_or(context.dimensionTransitionPending)) {
            return ReplayPacketIsolation::Forward;
        }
        return ReplayPacketIsolation::Drop;
    }
    return ReplayPacketIsolation::Forward;
}

// ID-only classification for callers that already know the request is served by replay.
[[nodiscard]] constexpr bool shouldDropClientToServerPacketDuringReplay(uint16_t id) noexcept {
    return id == PacketIds::SubChunkRequestPacket;
}

enum class ReplayRequestDelivery : uint8_t { ObserveAndForward, ServedByReplay };

struct ReplayOutboundContext {
    bool                  replayActive{};
    bool                  worldJoined{};
    bool                  matchesReplayWorld{};
    bool                  dimensionTransitionPending{};
    bool                  waitingForDimensionAck{};
    ReplayRequestDelivery delivery{ReplayRequestDelivery::ObserveAndForward};
};

[[nodiscard]] constexpr bool
shouldDropClientToServerPacketDuringReplay(uint16_t id, ReplayOutboundContext const& context) noexcept {
    return shouldDropClientToServerPacketDuringReplay(id) && context.replayActive && context.worldJoined
        && context.matchesReplayWorld && !context.dimensionTransitionPending && !context.waitingForDimensionAck
        && context.delivery == ReplayRequestDelivery::ServedByReplay;
}

} // namespace playback::core::protocol
