#pragma once

#include "playback/core/replay/ReplayWeatherMode.h"

#include <functional>
#include <optional>

namespace playback::ports {

// When the live clock is unavailable, the controller deduplicates against its own cache.
class IWorldEnvironment {
public:
    using ApplyCallback = std::function<void(bool applied)>;

    virtual ~IWorldEnvironment() = default;

    [[nodiscard]] virtual std::optional<int> readLevelTime() const = 0;

    // True when the platform expects daylight and weather writes every tick.
    [[nodiscard]] virtual bool alwaysApplyWeatherAndDaylight() const noexcept = 0;

    virtual void applyLevelTime(int ticks)                                = 0;
    virtual void applyLevelTimeAsync(int ticks, ApplyCallback onComplete) = 0;

    virtual void writeWeather(float rain, float lightning, bool writeFog, float fog) = 0;

    virtual void writeWeatherAsync(float rain, float lightning, bool writeFog, float fog, ApplyCallback onComplete) = 0;

    virtual void setDaylightCycleStopped(bool stopped)                                = 0;
    virtual void setDaylightCycleStoppedAsync(bool stopped, ApplyCallback onComplete) = 0;

    virtual void publishTimeState(int recordedTicks, bool daylightRunning, float partialTick) = 0;

    virtual void publishTimeOverride(std::optional<double> ticks) = 0;

    virtual void publishWeatherOverride(core::replay::ReplayWeatherMode mode) = 0;

    // Flag only. PC still primes the weather renderer; this hook does not.
    virtual void notePrimeWeatherRenderer() = 0;
};

} // namespace playback::ports
