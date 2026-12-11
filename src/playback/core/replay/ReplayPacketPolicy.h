#pragma once

#include <cstdint>
#include <string_view>

namespace playback::core::replay {

[[nodiscard]] bool isTransientLevelEventId(int32_t eventId) noexcept;

[[nodiscard]] bool shouldDropPacketDuringSeekCatchUp(uint16_t packetId, std::string_view payload) noexcept;

[[nodiscard]] bool
shouldDropCrossVersionBlockEdit(uint16_t packetId, bool crossVersionMode, uint8_t storageVersion) noexcept;

[[nodiscard]] bool isSnapshotImmediateGamePacket(uint16_t packetId, std::string_view payload) noexcept;

} // namespace playback::core::replay
