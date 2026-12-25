#pragma once

#include <cstdint>
#include <string_view>

namespace playback::core::replay {

inline constexpr int kSeekParticleWindowTicks = 40;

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
