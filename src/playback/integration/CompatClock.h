#pragma once

#include <cstdint>
#include <optional>

namespace playback::integration {

struct CompatSessionSnapshot {
    bool     replayActive{false};
    bool     previewing{false};
    bool     paused{false};
    bool     catchingUp{false};
    bool     firstPersonFollow{false};
    bool     thirdPersonFollow{false};
    bool     firstPersonModHudVisible{false};
    bool     wholeHudHidden{false};
    int32_t  currentTick{0};
    int32_t  totalTicks{0};
    double   playbackSpeed{0.0};
    double   replayTimeSeconds{0.0};
    uint64_t recordedPlayerRuntimeId{0};
    uint64_t followedActorRuntimeId{0};
};

// Updates the live replay clock exposed through PlaybackState; jumped marks a seek or restart.
void setCompatReplayClock(int64_t tick, bool jumped) noexcept;
// Frame fraction in [0, 1] for the active replay clock; empty clears the override.
void setCompatReplayPartial(std::optional<float> partial) noexcept;
void clearCompatReplayClock() noexcept;

void publishCompatSessionSnapshot(CompatSessionSnapshot const& snapshot) noexcept;
void clearCompatSessionSnapshot() noexcept;

} // namespace playback::integration
