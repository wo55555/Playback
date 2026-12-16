#include "playback/core/replay/ReplayPacketPolicy.h"

#include "playback/core/protocol/PacketIds.h"
#include "playback/ports/PacketCodec.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace playback::core::replay {

namespace {

constexpr int32_t kLevelEventStartRaining      = 3001;
constexpr int32_t kLevelEventStartThunderstorm = 3002;
constexpr int32_t kLevelEventStopRaining       = 3003;
constexpr int32_t kLevelEventStopThunderstorm  = 3004;

[[nodiscard]] std::optional<int32_t> peekZigZagVarInt32(std::string_view payload) noexcept {
    uint32_t    raw   = 0;
    std::size_t index = 0;
    for (unsigned shift = 0; shift < 35; shift += 7) {
        if (index >= payload.size()) {
            return std::nullopt;
        }
        uint8_t const byte  = static_cast<uint8_t>(payload[index++]);
        raw                |= static_cast<uint32_t>(byte & 0x7Fu) << shift;
        if ((byte & 0x80u) == 0) {
            return static_cast<int32_t>((raw >> 1) ^ (~(raw & 1u) + 1u));
        }
    }
    return std::nullopt;
}

} // namespace

bool isTransientLevelEventId(int32_t eventId) noexcept {
    // Only skip known transient sound/particle/FX ranges; preserve weather (3001-3004),
    // pause/sim-time (3005-3007), block cracking (3600-3602), music (1900-1903), sleeping (9800-9801), etc.
    return (eventId >= 1000 && eventId <= 1067) || (eventId >= 2000 && eventId <= 2040)
        || (eventId >= 3500 && eventId <= 3515) || (eventId >= 3603 && eventId <= 3616)
        || (eventId >= 9810 && eventId <= 9816) || eventId >= 16384;
}

bool isTransientParticleLevelEventId(int32_t eventId) noexcept {
    return (eventId >= 2000 && eventId <= 2040) || (eventId >= 3500 && eventId <= 3515) || eventId >= 16384;
}

bool isSeekParticlePacket(uint16_t packetId, std::string_view payload) noexcept {
    namespace PacketIds = protocol::PacketIds;
    switch (packetId) {
    case PacketIds::SpawnParticleEffect:
        return true;
    case PacketIds::LevelEvent: {
        auto const event = ports::packetCodec().parseLevelEvent(payload);
        return event && isTransientParticleLevelEventId(event->eventId);
    }
    case PacketIds::LevelEventGeneric: {
        auto const eventId = peekZigZagVarInt32(payload);
        return eventId && isTransientParticleLevelEventId(*eventId);
    }
    default:
        return false;
    }
}

bool shouldDropPacketDuringSeekCatchUp(uint16_t packetId, std::string_view payload, bool allowParticles) noexcept {
    namespace PacketIds = protocol::PacketIds;

    if (allowParticles && isSeekParticlePacket(packetId, payload)) return false;

    switch (packetId) {
    case PacketIds::LevelSoundEvent:
    case PacketIds::LevelSoundEventV2Deprecated:
    case PacketIds::LevelSoundEventV1Deprecated:
    case PacketIds::PlaySound:
    case PacketIds::SpawnParticleEffect:
    case PacketIds::HurtArmor:
    case PacketIds::PlayerArmorDamage:
    case PacketIds::CameraShake:
    case PacketIds::OnScreenTextureAnimation:
    case PacketIds::ToastRequest:
    case PacketIds::MotionPredictionHints:
    case PacketIds::SetActorMotion:
        return true;
    case PacketIds::LevelEvent: {
        auto const event = ports::packetCodec().parseLevelEvent(payload);
        return event && isTransientLevelEventId(event->eventId);
    }
    case PacketIds::LevelEventGeneric: {
        // The native codec has no parser for this CompoundTag payload. Read only the event ID.
        auto const eventId = peekZigZagVarInt32(payload);
        return eventId && isTransientLevelEventId(*eventId);
    }
    default:
        return false;
    }
}

bool shouldDropCrossVersionBlockEdit(uint16_t packetId, bool crossVersionMode, uint8_t storageVersion) noexcept {
    namespace PacketIds = protocol::PacketIds;

    // Raw block IDs are version-specific regardless of the terrain source selected for this snapshot.
    return crossVersionMode && storageVersion > 0
        && (packetId == PacketIds::UpdateBlock || packetId == PacketIds::UpdateBlockSynced
            || packetId == PacketIds::UpdateSubChunkBlocks);
}

bool isSnapshotImmediateGamePacket(uint16_t packetId, std::string_view payload) noexcept {
    namespace PacketIds = protocol::PacketIds;

    if (packetId == PacketIds::DimensionDataPacket || packetId == PacketIds::SetTime
        || packetId == PacketIds::GameRulesChanged) {
        return true;
    }
    if (packetId == PacketIds::LevelEvent) {
        if (auto const event = ports::packetCodec().parseLevelEvent(payload)) {
            auto const eventId = event->eventId;
            return eventId == kLevelEventStartRaining || eventId == kLevelEventStopRaining
                || eventId == kLevelEventStartThunderstorm || eventId == kLevelEventStopThunderstorm;
        }
    }
    return false;
}

} // namespace playback::core::replay
