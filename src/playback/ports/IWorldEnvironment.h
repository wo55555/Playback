#pragma once

#include "playback/core/replay/ReplayWeatherMode.h"

#include <optional>

namespace playback::ports {

// Narrow environment writes. Optional hooks default to no-op so Android implements the three
// world writes and PC implements the rest. readLevelTime returns nullopt when the platform
// cannot read the live level clock (Android); the controller then dedups against its own cache.
class IWorldEnvironment {
public:
    virtual ~IWorldEnvironment() = default;

    [[nodiscard]] virtual std::optional<int> readLevelTime() const { return std::nullopt; }

    // True when the platform sink expects every-tick daylight/weather writes (PC), even before
    // readLevelTime() returns a value. Defaults to readLevelTime().has_value() so existing test
    // fakes and Android sinks keep dedup semantics unchanged.
    [[nodiscard]] virtual bool alwaysApplyWeatherAndDaylight() const noexcept { return readLevelTime().has_value(); }

    virtual void applyLevelTime(int ticks) { (void)ticks; }

    virtual void writeWeather(float rain, float lightning, bool writeFog, float fog) {
        (void)rain;
        (void)lightning;
        (void)writeFog;
        (void)fog;
    }

    virtual void setDaylightCycleStopped(bool stopped) { (void)stopped; }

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
