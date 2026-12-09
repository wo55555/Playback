#pragma once

#include "playback/core/replay/ReplayWeatherMode.h"

#include <optional>

namespace playback::core::replay {

// Inputs sampled from the session at the moment world time and weather are applied.
struct EnvironmentApplyInputs {
    bool                 sessionActive{false};
    bool                 hasPlayer{false};
    bool                 hasWeather{false};
    int                  currentLevelTime{0};
    bool                 paused{false};
    int                  seekTargetTick{-1};
    bool                 partialTickOverridePresent{false};
    float                partialTickOverride{0.0f};
    std::optional<float> entityPartialTick;
};

// Side-effect-free description of the world time and weather writes an apply should perform.
struct EnvironmentCommand {
    bool                  applyLevelTime{false};
    int                   levelTime{0};
    bool                  publishTimeState{false};
    int                   recordedTimeTicks{0};
    bool                  daylightRunning{false};
    float                 partialTick{0.0f};
    bool                  publishTimeOverride{false};
    std::optional<double> timeOverride;
    bool                  publishWeatherOverride{false};
    ReplayWeatherMode     weatherOverride{ReplayWeatherMode::Recorded};
    bool                  writeWeather{false};
    float                 rain{0.0f};
    float                 lightning{0.0f};
    bool                  writeFog{false};
    float                 fog{0.0f};
    bool                  primeWeatherRenderer{false};
};

// Pure recorded world-time and weather decision state. Platform adapters execute EnvironmentCommand.
class ReplayEnvironmentState {
public:
    void reset() noexcept;

    void applyStartGame(
        bool  daylightLocked,
        bool  gameRuleDoDaylightCycle,
        bool  gameRuleDoWeatherCycle,
        float rainLevel,
        float lightningLevel
    ) noexcept;

    void setRecordedTime(int ticks) noexcept;
    void clearRecordedTime() noexcept;

    // Advances the recorded clock one tick while daylight is cycling and a time is already known.
    void advanceRecordedTime() noexcept;

    // Restores the daylight rule captured at StartGame, leaving weather and time untouched.
    void restoreInitialDaylightCycle() noexcept;

    // Returns false when an Always-Day snapshot's recorded dodaylightcycle=true is swallowed.
    [[nodiscard]] bool noteDaylightCycleRule(
        bool value,
        bool processingSnapshot,
        bool chunkInjectionPending,
        bool timelineChunksStreaming
    ) noexcept;

    void noteWeatherCycleRule(bool value) noexcept;

    void noteStartRaining(int eventData) noexcept;
    void noteStopRaining() noexcept;
    void noteStartThunderstorm(int eventData) noexcept;
    void noteStopThunderstorm() noexcept;

    void setTimeOfDayOverride(std::optional<double> ticks) noexcept;
    void setWeatherOverride(ReplayWeatherMode mode) noexcept;

    [[nodiscard]] std::optional<int>    recordedTime() const noexcept;
    [[nodiscard]] bool                  doDaylightCycle() const noexcept;
    [[nodiscard]] bool                  initialDoDaylightCycle() const noexcept;
    [[nodiscard]] bool                  startGameDaylightLocked() const noexcept;
    [[nodiscard]] bool                  doWeatherCycle() const noexcept;
    [[nodiscard]] float                 recordedRain() const noexcept;
    [[nodiscard]] float                 recordedLightning() const noexcept;
    [[nodiscard]] std::optional<double> timeOfDayOverride() const noexcept;
    [[nodiscard]] ReplayWeatherMode     weatherOverride() const noexcept;
    [[nodiscard]] bool                  needsPrecipitation() const noexcept;

    [[nodiscard]] EnvironmentCommand evaluate(EnvironmentApplyInputs const& in) const noexcept;

    // Updates the weather and recorded-rain sentinels only after a command is actually applied.
    void commitApply(EnvironmentCommand const& cmd) noexcept;

private:
    std::optional<int>    mRecordedTime;
    bool                  mDoDaylightCycle{true};
    bool                  mInitialDoDaylightCycle{true};
    bool                  mStartGameDaylightLocked{false};
    bool                  mDoWeatherCycle{true};
    float                 mRecordedRain{0.0f};
    float                 mRecordedLightning{0.0f};
    std::optional<double> mTimeOfDayOverride;
    ReplayWeatherMode     mWeatherOverride{ReplayWeatherMode::Recorded};
    ReplayWeatherMode     mLastAppliedWeather{ReplayWeatherMode::Recorded};
    float                 mLastAppliedRecordedRain{-1.0f};
    bool                  mWeatherRendererNeedsPrime{false};
};

} // namespace playback::core::replay
