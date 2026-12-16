#pragma once

#include "playback/ports/IWorldEnvironment.h"

#include <optional>
#include <tuple>
#include <utility>
#include <vector>

namespace playback::testing::fakes {

struct RecordedWeatherWrite {
    float rain{0.0f};
    float lightning{0.0f};
    bool  writeFog{false};
    float fog{0.0f};
};

struct RecordedTimeState {
    int   recordedTicks{0};
    bool  daylightRunning{false};
    float partialTick{0.0f};
};

// An available live clock selects PC weather and daylight behavior.
class FakeWorldEnvironment final : public ports::IWorldEnvironment {
public:
    std::optional<int> scriptedLevelTime;
    bool               asyncResult{true};
    bool               deferTime{false};
    bool               deferDaylight{false};
    bool               deferWeather{false};
    ApplyCallback      pendingTime;
    ApplyCallback      pendingDaylight;
    ApplyCallback      pendingWeather;

    std::vector<int>                             appliedLevelTimes;
    std::vector<RecordedWeatherWrite>            weatherWrites;
    std::vector<bool>                            daylightStopped;
    std::vector<RecordedTimeState>               timeStates;
    std::vector<std::optional<double>>           timeOverrides;
    std::vector<core::replay::ReplayWeatherMode> weatherOverrides;
    int                                          primeNotes{0};
    std::optional<ports::WorldWriteGuard>        lastTimeWriteGuard;
    std::optional<ports::WorldWriteGuard>        lastDaylightWriteGuard;
    std::optional<ports::WorldWriteGuard>        lastWeatherWriteGuard;
    std::optional<ports::WorldWriteGuard>        lastWriteGuard;

    [[nodiscard]] std::optional<int> readLevelTime() const override { return scriptedLevelTime; }
    [[nodiscard]] bool alwaysApplyWeatherAndDaylight() const noexcept override { return scriptedLevelTime.has_value(); }

    void applyLevelTime(int ticks) override { appliedLevelTimes.push_back(ticks); }

    void writeWeather(float rain, float lightning, bool writeFog, float fog) override {
        weatherWrites.push_back(RecordedWeatherWrite{rain, lightning, writeFog, fog});
    }

    void setDaylightCycleStopped(bool stopped) override { daylightStopped.push_back(stopped); }

    void applyLevelTimeAsync(int ticks, ApplyCallback onComplete, ports::WorldWriteGuard const& guard = {}) override {
        lastTimeWriteGuard = guard;
        lastWriteGuard     = guard;
        applyLevelTime(ticks);
        if (deferTime) pendingTime = std::move(onComplete);
        else onComplete(asyncResult);
    }

    void setDaylightCycleStoppedAsync(
        bool                          stopped,
        ApplyCallback                 onComplete,
        ports::WorldWriteGuard const& guard = {}
    ) override {
        lastDaylightWriteGuard = guard;
        lastWriteGuard         = guard;
        setDaylightCycleStopped(stopped);
        if (deferDaylight) pendingDaylight = std::move(onComplete);
        else onComplete(asyncResult);
    }

    void writeWeatherAsync(
        float                         rain,
        float                         lightning,
        bool                          writeFog,
        float                         fog,
        ApplyCallback                 onComplete,
        ports::WorldWriteGuard const& guard = {}
    ) override {
        lastWeatherWriteGuard = guard;
        lastWriteGuard        = guard;
        writeWeather(rain, lightning, writeFog, fog);
        if (deferWeather) pendingWeather = std::move(onComplete);
        else onComplete(asyncResult);
    }

    void publishTimeState(int recordedTicks, bool daylightRunning, float partialTick) override {
        timeStates.push_back(RecordedTimeState{recordedTicks, daylightRunning, partialTick});
    }

    void publishTimeOverride(std::optional<double> ticks) override { timeOverrides.push_back(ticks); }

    void publishWeatherOverride(core::replay::ReplayWeatherMode mode) override { weatherOverrides.push_back(mode); }

    void notePrimeWeatherRenderer() override { ++primeNotes; }
};

} // namespace playback::testing::fakes
