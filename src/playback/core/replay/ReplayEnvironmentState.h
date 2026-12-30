#pragma once

#include "playback/core/replay/ReplayWeatherMode.h"

#include <cmath>
#include <cstdint>
#include <optional>

namespace playback::core::replay {

struct EnvironmentPresentationInput {
    std::optional<std::int32_t> timeOfDay;
    std::optional<float>        rainLevel;
    std::optional<float>        lightningLevel;
    std::optional<float>        partialTickOverride;
    bool                        hasSolidSky{};
    float                       skyR{};
    float                       skyG{};
    float                       skyB{};
    bool                        disableFog{};
    bool                        stopDaylightCycle{};
    bool                        lockWeather{};
    ReplayWeatherMode           weatherMode{ReplayWeatherMode::Recorded};
};

struct EnvironmentFieldOwnership {
    bool time{};
    bool daylightCycle{};
    bool rain{};
    bool lightning{};
    bool fog{};
    bool weatherOverride{};
};

struct EnvironmentPresentationPlan {
    ReplayWeatherMode         effectiveWeather{ReplayWeatherMode::Recorded};
    bool                      needsBaseline{};
    bool                      envActive{};
    bool                      overrideFog{};
    bool                      validUnitRanges{};
    EnvironmentFieldOwnership owned{};
};

[[nodiscard]] constexpr ReplayWeatherMode resolveEffectiveWeatherMode(
    ReplayWeatherMode mode, bool lockWeather, float rainLevel, float lightningLevel
) noexcept {
    if (mode != ReplayWeatherMode::Recorded || !lockWeather) return mode;
    if (lightningLevel > 0.0f) return ReplayWeatherMode::Thunder;
    return rainLevel > 0.0f ? ReplayWeatherMode::Rain : ReplayWeatherMode::Clear;
}

// Include outgoing overrides so the driver restores only the fields it owned.
[[nodiscard]] constexpr EnvironmentFieldOwnership computeEnvironmentFieldOwnership(
    EnvironmentPresentationInput const& next, EnvironmentPresentationInput const& prev
) noexcept {
    bool const locked = next.lockWeather || prev.lockWeather;
    return {
        .time            = next.timeOfDay || prev.timeOfDay,
        .daylightCycle   = next.stopDaylightCycle || prev.stopDaylightCycle,
        .rain            = next.rainLevel || prev.rainLevel || locked,
        .lightning       = next.lightningLevel || prev.lightningLevel || locked,
        .fog             = next.disableFog || prev.disableFog || next.hasSolidSky || prev.hasSolidSky,
        .weatherOverride = locked || next.weatherMode != ReplayWeatherMode::Recorded
                        || prev.weatherMode != ReplayWeatherMode::Recorded,
    };
}

[[nodiscard]] inline bool validateEnvironmentUnitRanges(EnvironmentPresentationInput const& in) noexcept {
    auto unit = [](float value) { return std::isfinite(value) && value >= 0.0f && value <= 1.0f; };
    return (!in.rainLevel || unit(*in.rainLevel)) && (!in.lightningLevel || unit(*in.lightningLevel))
        && (!in.partialTickOverride || unit(*in.partialTickOverride))
        && (!in.hasSolidSky || (unit(in.skyR) && unit(in.skyG) && unit(in.skyB)));
}

[[nodiscard]] inline EnvironmentPresentationPlan evaluateEnvironmentPresentation(
    EnvironmentPresentationInput const& in
) noexcept {
    auto const owned = computeEnvironmentFieldOwnership(in, {});
    bool const needsBaseline =
        owned.time || owned.daylightCycle || owned.rain || owned.lightning || owned.weatherOverride;
    return {
        .effectiveWeather = resolveEffectiveWeatherMode(
            in.weatherMode, in.lockWeather, in.rainLevel.value_or(0.0f), in.lightningLevel.value_or(0.0f)
        ),
        .needsBaseline   = needsBaseline,
        .envActive       = needsBaseline || owned.fog || in.partialTickOverride.has_value(),
        .overrideFog     = in.disableFog || owned.weatherOverride,
        .validUnitRanges = validateEnvironmentUnitRanges(in),
        .owned           = owned,
    };
}

[[nodiscard]] constexpr std::uint32_t packSolidSkyRgb(float r, float g, float b) noexcept {
    auto channel = [](float x) -> std::uint32_t {
        if (!(x > 0.0f)) return 0; // Also keep NaN out of the integer conversion.
        if (x >= 1.0f) return 255;
        return static_cast<std::uint32_t>(x * 255.0f + 0.5f);
    };
    return (channel(r) << 16) | (channel(g) << 8) | channel(b);
}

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

    // Weather advances every replay tick, independently of the daylight clock.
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

    enum class WeatherUpdate { Baseline, Timeline };
    void noteStartRaining(int eventData, WeatherUpdate update = WeatherUpdate::Baseline) noexcept;
    void noteStopRaining(WeatherUpdate update = WeatherUpdate::Baseline) noexcept;
    void noteStartThunderstorm(int eventData, WeatherUpdate update = WeatherUpdate::Baseline) noexcept;
    void noteStopThunderstorm(WeatherUpdate update = WeatherUpdate::Baseline) noexcept;

    void setTimeOfDayOverride(std::optional<double> ticks) noexcept;
    void setWeatherOverride(ReplayWeatherMode mode) noexcept;

    [[nodiscard]] std::optional<int>    recordedTime() const noexcept;
    [[nodiscard]] bool                  doDaylightCycle() const noexcept;
    [[nodiscard]] bool                  initialDoDaylightCycle() const noexcept;
    [[nodiscard]] bool                  startGameDaylightLocked() const noexcept;
    [[nodiscard]] bool                  doWeatherCycle() const noexcept;
    // Recorded levels are event targets. evaluate() emits the current interpolated levels.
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
    double                mRecordedRain{0.0};
    double                mRecordedLightning{0.0};
    float                 mRainTarget{0.0f};
    float                 mLightningTarget{0.0f};
    std::optional<double> mTimeOfDayOverride;
    ReplayWeatherMode     mWeatherOverride{ReplayWeatherMode::Recorded};
    ReplayWeatherMode     mLastAppliedWeather{ReplayWeatherMode::Recorded};
    float                 mLastAppliedRecordedRain{-1.0f};
    bool                  mWeatherRendererNeedsPrime{false};
};

} // namespace playback::core::replay
