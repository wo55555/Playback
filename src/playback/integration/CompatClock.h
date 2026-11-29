#pragma once

#include <cstdint>
#include <optional>

namespace playback::integration {

// Updates the live replay clock exposed through PlaybackCompatState; jumped marks a seek or restart.
void setCompatReplayClock(int64_t tick, bool jumped) noexcept;
// Frame fraction in [0, 1] for the active replay clock; empty clears the override.
void setCompatReplayPartial(std::optional<float> partial) noexcept;
void clearCompatReplayClock() noexcept;

} // namespace playback::integration
