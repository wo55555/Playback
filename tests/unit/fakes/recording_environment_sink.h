#pragma once

#include "playback/ports/IReplayEnvironmentSink.h"

#include <optional>
#include <tuple>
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

// Hand-written sink. scriptedLevelTime engaged means PC mode (a live clock read);
// left disengaged means Android mode (readLevelTime stays the port default).
class RecordingEnvironmentSink final : public ports::IReplayEnvironmentSink {
public:
    std::optional<int> scriptedLevelTime;

    std::vector<int>                             appliedLevelTimes;
    std::vector<RecordedWeatherWrite>            weatherWrites;
    std::vector<bool>                            daylightStopped;
    std::vector<RecordedTimeState>               timeStates;
    std::vector<std::optional<double>>           timeOverrides;
    std::vector<core::replay::ReplayWeatherMode> weatherOverrides;
    int                                          primeNotes{0};

    [[nodiscard]] std::optional<int> readLevelTime() const override { return scriptedLevelTime; }

    void applyLevelTime(int ticks) override { appliedLevelTimes.push_back(ticks); }

    void writeWeather(float rain, float lightning, bool writeFog, float fog) override {
        weatherWrites.push_back(RecordedWeatherWrite{rain, lightning, writeFog, fog});
    }

    void setDaylightCycleStopped(bool stopped) override { daylightStopped.push_back(stopped); }

    void publishTimeState(int recordedTicks, bool daylightRunning, float partialTick) override {
        timeStates.push_back(RecordedTimeState{recordedTicks, daylightRunning, partialTick});
    }

    void publishTimeOverride(std::optional<double> ticks) override { timeOverrides.push_back(ticks); }

    void publishWeatherOverride(core::replay::ReplayWeatherMode mode) override { weatherOverrides.push_back(mode); }

    void notePrimeWeatherRenderer() override { ++primeNotes; }
};

} // namespace playback::testing::fakes
