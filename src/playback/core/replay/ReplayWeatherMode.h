#pragma once

#include <cstdint>
#include <optional>

namespace playback::core::replay {

enum class ReplayWeatherMode : uint8_t {
    Recorded = 0,
    Clear    = 1,
    Overcast = 2,
    Rain     = 3,
    Snow     = 4,
    Thunder  = 5,
};

struct WeatherOverrideLevels {
    float               rain{0.0f};
    float               lightning{0.0f};
    float               fog{0.0f};
    bool                isRaining{false};
    bool                isLightning{false};
    bool                rainSuppressed{false};
    std::optional<bool> forceSnow;
};

[[nodiscard]] constexpr std::optional<WeatherOverrideLevels> resolveWeatherOverride(ReplayWeatherMode mode) noexcept {
    switch (mode) {
    case ReplayWeatherMode::Recorded:
        return std::nullopt;
    case ReplayWeatherMode::Clear:
        return WeatherOverrideLevels{0.0f, 0.0f, 0.0f, false, false, true, std::nullopt};
    case ReplayWeatherMode::Overcast:
        return WeatherOverrideLevels{1.0f, 0.0f, 1.0f, true, false, true, std::nullopt};
    case ReplayWeatherMode::Rain:
        return WeatherOverrideLevels{1.0f, 0.0f, 1.0f, true, false, false, false};
    case ReplayWeatherMode::Snow:
        return WeatherOverrideLevels{1.0f, 0.0f, 1.0f, true, false, true, true};
    case ReplayWeatherMode::Thunder:
        return WeatherOverrideLevels{1.0f, 1.0f, 1.0f, true, true, false, false};
    }
    return std::nullopt;
}

} // namespace playback::core::replay
