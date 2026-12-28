#include "playback/core/replay/ReplayPacketPolicy.h"

#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/PlayerNametagCodec.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <new>
#include <optional>
#include <string>
#include <string_view>

namespace playback::core::replay {

namespace {

inline constexpr std::uint16_t kReplayPlayerHotbarId     = 48;
inline constexpr std::uint16_t kReplayInventoryContentId = 49;
inline constexpr std::uint16_t kReplayInventorySlotId    = 50;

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

ReplayPacketRoute classifyReplayPacketRoute(std::uint16_t packetId) noexcept {
    namespace PacketIds = protocol::PacketIds;
    switch (packetId) {
    case 0:
    case PacketIds::FullChunkData:
    case PacketIds::SubChunkPacket:
        return ReplayPacketRoute::RejectInvalid;
    case PacketIds::PlayerEquipment:
    case kReplayPlayerHotbarId:
    case kReplayInventoryContentId:
    case kReplayInventorySlotId:
        return ReplayPacketRoute::EquipmentAndMap;
    case PacketIds::AddPlayer:
        return ReplayPacketRoute::AddPlayer;
    case PacketIds::SetActorData:
        return ReplayPacketRoute::SetActorData;
    case PacketIds::PlayerList:
        return ReplayPacketRoute::PlayerList;
    case PacketIds::PlayerSkin:
        return ReplayPacketRoute::PlayerSkin;
    case PacketIds::MapData:
        return ReplayPacketRoute::MapData;
    default:
        return ReplayPacketRoute::Standard;
    }
}

bool shouldTrackHeldMapActor(
    std::size_t trackedCount, bool alreadyTracked, bool hasAnyHeldMap, std::size_t cap
) noexcept {
    return hasAnyHeldMap && (alreadyTracked || trackedCount < cap);
}

bool shouldEvictHeldMapOnPacket(std::uint16_t packetId) noexcept {
    return packetId == protocol::PacketIds::AddPlayer || packetId == protocol::PacketIds::RemoveActor;
}

bool shouldObserveReplayHotbarSlot(std::uint16_t packetId, std::uint8_t containerId, std::int32_t selectedSlot) noexcept {
    return packetId == protocol::PacketIds::PlayerEquipment && containerId == 0 && selectedSlot >= 0 && selectedSlot < 9;
}

ReplayNametagRepairAction planReplayNametagRepair(
    std::string_view liveTag, std::string_view candidateName, std::int64_t actorUniqueId
) noexcept {
    using Action = ReplayNametagRepairAction;
    if (liveTag.empty() || protocol::isLegacyPlaybackPlaceholderName(liveTag)) return Action::ApplyResolvedName;
    if (liveTag == candidateName || !liveTag.starts_with("Player ") || !protocol::isValidPlayerNametag(candidateName)) {
        return Action::KeepLive;
    }

    // Only a fallback generated for this actor may be replaced by a late PlayerList name.
    try {
        if (liveTag == protocol::resolveSpawnPlayerName({}, actorUniqueId)) return Action::ReplaceFallbackWithValidName;
    } catch (std::bad_alloc const&) {
        return Action::KeepLive;
    }
    return Action::KeepLive;
}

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
        auto const event = protocol::parseLevelEvent(payload);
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
        auto const event = protocol::parseLevelEvent(payload);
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
        if (auto const event = protocol::parseLevelEvent(payload)) {
            auto const eventId = event->eventId;
            return eventId == kLevelEventStartRaining || eventId == kLevelEventStopRaining
                || eventId == kLevelEventStartThunderstorm || eventId == kLevelEventStopThunderstorm;
        }
    }
    return false;
}

std::optional<std::string> replayBlockGeometryPath(std::string_view identifier) {
    constexpr std::string_view kPrefix = "geometry.";
    constexpr std::string_view kMarker = ".block.";
    auto const marker = identifier.find(kMarker);
    if (!identifier.starts_with(kPrefix) || marker == std::string_view::npos || marker <= kPrefix.size()) {
        return std::nullopt;
    }
    std::string path = "models/blocks/";
    path.append(identifier.substr(kPrefix.size(), marker - kPrefix.size()));
    path.push_back('/');
    path.append(identifier.substr(marker + kMarker.size()));
    std::replace(path.begin(), path.end(), '.', '_');
    path.append(".geometry.json");
    return path;
}

bool beginReplayBlockRegistration(
    ReplayBlockRegistration& state, ReplayBlockLaunch const& launch, std::string_view levelId
) {
    if (!launch.active || !launch.hasStart || launch.applied) return false;
    if (state.context == launch.context && state.generation == launch.generation) return false;
    state = {launch.context, launch.generation, std::string(levelId), ReplayBlockPhase::Pending};
    return true;
}

bool tryApplyReplayBlocks(
    ReplayBlockRegistration& state, ReplayBlockLaunch const& launch, std::string_view levelId
) noexcept {
    if (state.context != launch.context || state.phase != ReplayBlockPhase::Pending || state.levelId != levelId) {
        return false;
    }
    if (!launch.active || launch.generation != state.generation || !launch.hasStart || launch.applied) return false;
    state.phase = ReplayBlockPhase::Applying;
    return true;
}

bool finishReplayBlockRegistration(
    ReplayBlockRegistration& state,
    std::uint64_t            context,
    std::uint64_t            generation,
    bool                     success,
    bool                     mutated
) noexcept {
    if (state.context != context || state.generation != generation || state.phase != ReplayBlockPhase::Applying) {
        return false;
    }
    state.phase = success ? ReplayBlockPhase::Applied
                          : (mutated ? ReplayBlockPhase::Failed : ReplayBlockPhase::Pending);
    return true;
}

std::int32_t resolveReplayAbilityGameType(ReplayAbilityFacts const& facts, std::int32_t worldDefault) noexcept {
    if (facts.noClip) return 6;
    if (facts.instabuild) return 1;
    if (facts.build || facts.mine) return 0;
    if (facts.anyEnabledBool) return 2;
    return protocol::resolvePlayerGameType(5, worldDefault);
}

} // namespace playback::core::replay
