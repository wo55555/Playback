#pragma once

#include "playback/core/replay/ReplayWeatherMode.h"

#include <functional>
#include <optional>

namespace playback::ports {

// Narrow environment writes. Optional hooks default to no-op so Android implements the three
// world writes and PC implements the rest. readLevelTime returns nullopt when the platform
// cannot read the live level clock (Android); the controller then dedups against its own cache.
class IWorldEnvironment {
public:
    using ApplyCallback = std::function<void(bool applied)>;

    virtual ~IWorldEnvironment() = default;

    [[nodiscard]] virtual std::optional<int> readLevelTime() const { return std::nullopt; }

    // True when the platform sink expects every-tick daylight/weather writes (PC), even before
    // readLevelTime() returns a value. Defaults to readLevelTime().has_value() so existing test
    // fakes and Android sinks keep dedup semantics unchanged.
    [[nodiscard]] virtual bool alwaysApplyWeatherAndDaylight() const noexcept { return readLevelTime().has_value(); }

    virtual void applyLevelTime(int ticks) { (void)ticks; }
    virtual void applyLevelTimeAsync(int ticks, ApplyCallback onComplete) {
        applyLevelTime(ticks);
        if (onComplete) onComplete(true);
    }

    virtual void writeWeather(float rain, float lightning, bool writeFog, float fog) {
        (void)rain;
        (void)lightning;
        (void)writeFog;
        (void)fog;
    }

    virtual void writeWeatherAsync(float rain, float lightning, bool writeFog, float fog, ApplyCallback onComplete) {
        writeWeather(rain, lightning, writeFog, fog);
        if (onComplete) onComplete(true);
    }

    virtual void setDaylightCycleStopped(bool stopped) { (void)stopped; }
    virtual void setDaylightCycleStoppedAsync(bool stopped, ApplyCallback onComplete) {
        setDaylightCycleStopped(stopped);
        if (onComplete) onComplete(true);
    }

    virtual void publishTimeState(int recordedTicks, bool daylightRunning, float partialTick) {
        (void)recordedTicks;
        (void)daylightRunning;
        (void)partialTick;
    }

    virtual void publishTimeOverride(std::optional<double> ticks) { (void)ticks; }

    virtual void publishWeatherOverride(core::replay::ReplayWeatherMode mode) { (void)mode; }

    // Flag only. PC still primes the weather renderer; this hook does not.
    virtual void notePrimeWeatherRenderer() {}
};

} // namespace playback::ports
