#pragma once

#include "playback/core/replay/ReplayWeatherMode.h"
#include "playback/ports/IGameRuntime.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>

namespace playback::ports {

struct WorldEnvironmentSample {
    // Observed world and replay state at the time of enforcement.
    bool                   sessionActive{false};
    bool                   hasPlayer{false};
    std::optional<int32_t> dimensionId;
    bool                   paused{false};
    int                    seekTargetTick{-1};
    float                  partialTick{0.0f};
    bool                   partialTickOverridePresent{false};
    float                  partialTickOverride{0.0f};
    std::optional<float>   entityPartialTick;
    uint64_t               worldGeneration{0};
    uint64_t               worldSessionId{0};
    std::string            expectedLevelId;
    std::string            expectedWorldName;

    // Legacy callers expect all operations to be available unless explicitly disabled.
    bool supportsLevelTimeRead{true};
    bool supportsWeatherWrite{true};
    bool supportsFogWrite{true};
    bool supportsDaylightStop{true};
    bool hasWeather{false};
};

// When the live clock is unavailable, the controller deduplicates against its own cache.
class IWorldEnvironment {
public:
    using ApplyCallback = std::function<void(bool applied)>;

    virtual ~IWorldEnvironment() = default;

    [[nodiscard]] virtual std::optional<int> readLevelTime() const = 0;

    // True when the platform expects daylight and weather writes every tick.
    [[nodiscard]] virtual bool alwaysApplyWeatherAndDaylight() const noexcept = 0;

    virtual void applyLevelTime(int ticks)                                                                   = 0;
    virtual void applyLevelTimeAsync(int ticks, ApplyCallback onComplete, WorldWriteGuard const& guard = {}) = 0;

    virtual void writeWeather(float rain, float lightning, bool writeFog, float fog) = 0;

    virtual void writeWeatherAsync(
        float                  rain,
        float                  lightning,
        bool                   writeFog,
        float                  fog,
        ApplyCallback          onComplete,
        WorldWriteGuard const& guard = {}
    ) = 0;

    virtual void setDaylightCycleStopped(bool stopped) = 0;
    virtual void
    setDaylightCycleStoppedAsync(bool stopped, ApplyCallback onComplete, WorldWriteGuard const& guard = {}) = 0;

    virtual void publishTimeState(int recordedTicks, bool daylightRunning, float partialTick) = 0;

    virtual void publishTimeOverride(std::optional<double> ticks) = 0;

    virtual void publishWeatherOverride(core::replay::ReplayWeatherMode mode) = 0;

    // Flag only. PC still primes the weather renderer; this hook does not.
    virtual void notePrimeWeatherRenderer() = 0;
};

} // namespace playback::ports
