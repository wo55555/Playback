#pragma once

namespace playback::audio {

bool hookMemorySounds(bool enable);

// Marks the calling thread as replaying a recorded clip so the SoundEngine::playFromMemory hook does not re-record it.
struct MemorySoundReplayScope {
    bool mPrevious{};

    MemorySoundReplayScope();
    ~MemorySoundReplayScope();

    MemorySoundReplayScope(MemorySoundReplayScope const&)            = delete;
    MemorySoundReplayScope& operator=(MemorySoundReplayScope const&) = delete;
};

} // namespace playback::audio
