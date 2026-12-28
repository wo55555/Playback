#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace playback::core::replay {

inline constexpr int         kSeekParticleWindowTicks = 40;
inline constexpr std::size_t kMaxHeldMapTrackedActors = 256;

enum class ReplayPacketRoute : std::uint8_t {
    RejectInvalid,
    Standard,
    EquipmentAndMap,
    AddPlayer,
    SetActorData,
    PlayerList,
    PlayerSkin,
    MapData,
};

[[nodiscard]] ReplayPacketRoute classifyReplayPacketRoute(std::uint16_t packetId) noexcept;

[[nodiscard]] bool shouldTrackHeldMapActor(
    std::size_t trackedCount,
    bool        alreadyTracked,
    bool        hasAnyHeldMap,
    std::size_t cap = kMaxHeldMapTrackedActors
) noexcept;

[[nodiscard]] bool shouldEvictHeldMapOnPacket(std::uint16_t packetId) noexcept;

[[nodiscard]] bool shouldObserveReplayHotbarSlot(
    std::uint16_t packetId, std::uint8_t containerId, std::int32_t selectedSlot
) noexcept;

[[nodiscard]] constexpr bool shouldTrustReplaySkin(bool validRgbaDimensions, bool isLivePersona) noexcept {
    return validRgbaDimensions && !isLivePersona;
}

enum class ReplayNametagRepairAction : std::uint8_t { KeepLive, ApplyResolvedName, ReplaceFallbackWithValidName };

[[nodiscard]] ReplayNametagRepairAction planReplayNametagRepair(
    std::string_view liveTag, std::string_view candidateName, std::int64_t actorUniqueId
) noexcept;

// The caller also checks whether chunk injection is holding replay.
[[nodiscard]] constexpr bool isBulkSeekCatchUpTick(int currentTick, int targetTick, bool exportSeek) noexcept {
    return !exportSeek && currentTick < static_cast<int64_t>(targetTick) - kSeekParticleWindowTicks;
}

[[nodiscard]] constexpr bool isInSeekParticleWindow(int currentTick, int targetTick, bool exportSeek) noexcept {
    return !exportSeek && targetTick >= 0 && currentTick >= targetTick - kSeekParticleWindowTicks;
}

[[nodiscard]] bool isTransientLevelEventId(int32_t eventId) noexcept;

[[nodiscard]] bool isTransientParticleLevelEventId(int32_t eventId) noexcept;
[[nodiscard]] bool isSeekParticlePacket(uint16_t packetId, std::string_view payload) noexcept;

[[nodiscard]] bool
shouldDropPacketDuringSeekCatchUp(uint16_t packetId, std::string_view payload, bool allowParticles = false) noexcept;

[[nodiscard]] bool
shouldDropCrossVersionBlockEdit(uint16_t packetId, bool crossVersionMode, uint8_t storageVersion) noexcept;

[[nodiscard]] bool isSnapshotImmediateGamePacket(uint16_t packetId, std::string_view payload) noexcept;

} // namespace playback::core::replay
