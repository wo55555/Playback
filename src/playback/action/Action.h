#pragma once

#include <cstdint>
#include <string_view>

namespace playback::replay {
class ReplaySession;
}
namespace playback::io {
class PlaybackBuffer;
}

namespace playback::action {

enum class ActionId : uint8_t {
    NextTick            = 1,
    SnapshotContext     = 2,
    CreateLocalPlayer   = 3,
    LevelChunkCached    = 4,
    SubChunkCached      = 5,
    ConfigurationPacket = 6,
    GamePacket          = 7,
    MoveEntities        = 8,
    // Camera offset from the recorded local player's position (sneak/swim eye drop) plus the rendered FOV in degrees,
    // four floats per tick; the snapshot context carries the same values for the snapshot tick.
    LocalCameraOffset = 9,
    // Recorded local player view between the previous and this tick, one sample per rendered frame: a count, then the
    // partial tick (0 to 1, exclusive), pitch and yaw. Written only for ticks whose view did not turn in a straight
    // line.
    LocalViewSamples      = 10,
    PersistentChunkCached = 11,
    PersistentBlockUpdate = 12,
    PersistentItemUpdate  = 13,
    // In-memory audio clip played through SoundEngine::playFromMemory (content hash, sound name, and playback flags).
    MemorySound      = 14,
    ModChannelDict   = 15,
    ModStateBaseline = 16,
    ModData          = 17,
};

[[nodiscard]] std::string_view actionIdName(ActionId id) noexcept;
[[nodiscard]] bool             isValidActionId(uint8_t raw) noexcept;
void                           dispatchAction(ActionId id, replay::ReplaySession& session, io::PlaybackBuffer& data);

} // namespace playback::action
