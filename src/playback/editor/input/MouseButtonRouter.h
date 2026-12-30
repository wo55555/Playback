#pragma once

#include <array>
#include <cstddef>
#include <optional>
#include <utility>

namespace playback::editor::input {

// A viewport capture request consumes the press without sending it to either UI.
enum class MouseButtonRoute { Game, Overlay, Consume };

template <std::size_t ButtonCount>
class MouseButtonRouter {
public:
    [[nodiscard]] MouseButtonRoute route(std::size_t button, bool down, MouseButtonRoute current) noexcept {
        auto& press = mPresses[button];
        if (!down) return std::exchange(press, std::nullopt).value_or(current);
        press = current;
        return current;
    }

    void reset() noexcept { mPresses = {}; }

private:
    std::array<std::optional<MouseButtonRoute>, ButtonCount> mPresses{};
};

} // namespace playback::editor::input
