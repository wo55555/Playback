#pragma once

#include <cstdint>

class SoundEngine;

namespace Core {
class Path;
}

namespace playback::audio {

bool               hookMemorySounds(bool enable);
[[nodiscard]] bool isMemorySoundHooked() noexcept;

uint64_t playMemorySound(
    SoundEngine&        soundEngine,
    ::Core::Path const& soundName,
    char const*         data,
    uint64_t            dataSize,
    bool                is3D,
    float               minDistance,
    float               maxDistance,
    float               volume,
    float               pitch,
    bool                useLegacyMaxDistance,
    bool                isTTS
);

// Marks the calling thread as replaying a recorded clip so the SoundEngine::playFromMemory hook does not re-record it.
struct MemorySoundReplayScope {
    bool mPrevious{};

    MemorySoundReplayScope();
    ~MemorySoundReplayScope();

    MemorySoundReplayScope(MemorySoundReplayScope const&)            = delete;
    MemorySoundReplayScope& operator=(MemorySoundReplayScope const&) = delete;
};

} // namespace playback::audio
