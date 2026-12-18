#pragma once

#include "playback/game/Audio.h"

namespace playback::audio::exportcap {

// Platform bootstrap and hook teardown still query capture lifetime.
bool install() noexcept;
[[nodiscard]] bool uninstall() noexcept;
[[nodiscard]] bool hasRetainedState() noexcept;
[[nodiscard]] bool isAvailable(game::Context& context = game::activeContext());

[[nodiscard]] game::Result<game::Ticket> startCapture(
    game::Context& context,
    std::function<void(game::AudioChunk)> onChunk,
    std::function<void(game::AudioReceipt)> completion
);

} // namespace playback::audio::exportcap
