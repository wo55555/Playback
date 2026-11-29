#pragma once

#include <array>
#include <charconv>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>

namespace playback::core::replay {

inline constexpr std::string_view EntityChoicePrefix = "entity:";

[[nodiscard]] inline std::string makeEntityChoice(int64_t rawId) {
    return std::string{EntityChoicePrefix} + std::to_string(rawId);
}

[[nodiscard]] inline std::optional<int64_t> parseEntityChoice(std::string_view choice) {
    if (!choice.starts_with(EntityChoicePrefix)) return std::nullopt;
    choice.remove_prefix(EntityChoicePrefix.size());
    int64_t value{};
    auto const [end, error] = std::from_chars(choice.data(), choice.data() + choice.size(), value);
    if (error != std::errc{} || end != choice.data() + choice.size()) return std::nullopt;
    return value;
}

inline constexpr std::array<float, 9> PlaybackSpeeds{0.05f, 0.1f, 0.2f, 0.5f, 1.0f, 2.0f, 5.0f, 10.0f, 20.0f};

[[nodiscard]] inline std::span<float const> playbackSpeeds() noexcept { return PlaybackSpeeds; }

} // namespace playback::core::replay
