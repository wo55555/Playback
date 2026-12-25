#include "playback/core/replay/ReplayEnvironmentState.h"

#include <algorithm>
#include <cmath>

namespace playback::core::replay {

namespace {

[[nodiscard]] float clampLevelEventIntensity(int eventData) noexcept {
    return std::clamp(static_cast<float>(eventData) / 65535.0f, 0.0f, 1.0f);
}

[[nodiscard]] double advanceIntensity(double current, double target) noexcept {
    constexpr double step = 0.01;
    // Absorb rounding residue when a fade reverses and returns to zero.
    if (std::abs(target - current) <= step + 1e-12) {
        return target;
    }
    return current + std::copysign(step, target - current);
}

} // namespace

void ReplayEnvironmentState::reset() noexcept {
    mRecordedTime.reset();
    mDoDaylightCycle         = true;
    mInitialDoDaylightCycle  = true;
    mStartGameDaylightLocked = false;
    mDoWeatherCycle          = true;
    mRecordedRain            = mRainTarget = 0.0f;
    mRecordedLightning       = mLightningTarget = 0.0f;
    mTimeOfDayOverride.reset();
    mWeatherOverride           = ReplayWeatherMode::Recorded;
    mLastAppliedWeather        = ReplayWeatherMode::Recorded;
    mLastAppliedRecordedRain   = -1.0f;
    mWeatherRendererNeedsPrime = false;
}

void ReplayEnvironmentState::applyStartGame(
    bool  daylightLocked,
    bool  gameRuleDoDaylightCycle,
    bool  gameRuleDoWeatherCycle,
    float rainLevel,
    float lightningLevel
) noexcept {
    mStartGameDaylightLocked = daylightLocked;
    mInitialDoDaylightCycle  = daylightLocked ? false : gameRuleDoDaylightCycle;
    mDoDaylightCycle         = mInitialDoDaylightCycle;
    mDoWeatherCycle          = gameRuleDoWeatherCycle;
    mRecordedRain            = mRainTarget = rainLevel;
    mRecordedLightning       = mLightningTarget = lightningLevel;
}

void ReplayEnvironmentState::setRecordedTime(int ticks) noexcept { mRecordedTime = ticks; }

void ReplayEnvironmentState::clearRecordedTime() noexcept { mRecordedTime.reset(); }

void ReplayEnvironmentState::advanceRecordedTime() noexcept {
    mRecordedRain      = advanceIntensity(mRecordedRain, mRainTarget);
    mRecordedLightning = advanceIntensity(mRecordedLightning, mLightningTarget);
    if (mRecordedTime && mDoDaylightCycle) {
        ++*mRecordedTime;
    }
}

void ReplayEnvironmentState::restoreInitialDaylightCycle() noexcept { mDoDaylightCycle = mInitialDoDaylightCycle; }

bool ReplayEnvironmentState::noteDaylightCycleRule(
    bool value,
    bool processingSnapshot,
    bool chunkInjectionPending,
    bool timelineChunksStreaming
) noexcept {
    // Earlier recordings emitted raw dodaylightcycle=true in snapshots for Always Day worlds.
    bool const swallow = value && mStartGameDaylightLocked
                      && (processingSnapshot || (chunkInjectionPending && !timelineChunksStreaming));
    if (swallow) {
        return false;
    }
    mDoDaylightCycle = value;
    return true;
}

void ReplayEnvironmentState::noteWeatherCycleRule(bool value) noexcept { mDoWeatherCycle = value; }

void ReplayEnvironmentState::noteStartRaining(int eventData, WeatherUpdate update) noexcept {
    mRainTarget = clampLevelEventIntensity(eventData);
    if (update == WeatherUpdate::Baseline) {
        mRecordedRain = mRainTarget;
    }
}

void ReplayEnvironmentState::noteStopRaining(WeatherUpdate update) noexcept { noteStartRaining(0, update); }

void ReplayEnvironmentState::noteStartThunderstorm(int eventData, WeatherUpdate update) noexcept {
    mLightningTarget = clampLevelEventIntensity(eventData);
    if (update == WeatherUpdate::Baseline) {
        mRecordedLightning = mLightningTarget;
    }
}

void ReplayEnvironmentState::noteStopThunderstorm(WeatherUpdate update) noexcept { noteStartThunderstorm(0, update); }

void ReplayEnvironmentState::setTimeOfDayOverride(std::optional<double> ticks) noexcept { mTimeOfDayOverride = ticks; }

void ReplayEnvironmentState::setWeatherOverride(ReplayWeatherMode mode) noexcept {
    if (mWeatherOverride != mode) {
        mWeatherOverride = mode;
        mWeatherRendererNeedsPrime =
            mode == ReplayWeatherMode::Rain || mode == ReplayWeatherMode::Snow || mode == ReplayWeatherMode::Thunder;
    }
}

std::optional<int> ReplayEnvironmentState::recordedTime() const noexcept { return mRecordedTime; }

bool ReplayEnvironmentState::doDaylightCycle() const noexcept { return mDoDaylightCycle; }

bool ReplayEnvironmentState::initialDoDaylightCycle() const noexcept { return mInitialDoDaylightCycle; }

bool ReplayEnvironmentState::startGameDaylightLocked() const noexcept { return mStartGameDaylightLocked; }

bool ReplayEnvironmentState::doWeatherCycle() const noexcept { return mDoWeatherCycle; }

float ReplayEnvironmentState::recordedRain() const noexcept { return mRainTarget; }

float ReplayEnvironmentState::recordedLightning() const noexcept { return mLightningTarget; }

std::optional<double> ReplayEnvironmentState::timeOfDayOverride() const noexcept { return mTimeOfDayOverride; }

ReplayWeatherMode ReplayEnvironmentState::weatherOverride() const noexcept { return mWeatherOverride; }

bool ReplayEnvironmentState::needsPrecipitation() const noexcept {
    return mWeatherOverride == ReplayWeatherMode::Rain || mWeatherOverride == ReplayWeatherMode::Snow
        || mWeatherOverride == ReplayWeatherMode::Thunder
        || (mWeatherOverride == ReplayWeatherMode::Recorded && mRecordedRain > 0.0f);
}

EnvironmentCommand ReplayEnvironmentState::evaluate(EnvironmentApplyInputs const& in) const noexcept {
    EnvironmentCommand cmd{};
    if (!in.sessionActive) {
        return cmd;
    }

    if (in.hasPlayer && (mRecordedTime || mTimeOfDayOverride)) {
        int const effectiveInt =
            mTimeOfDayOverride ? static_cast<int>(std::floor(*mTimeOfDayOverride)) : *mRecordedTime;
        if (in.currentLevelTime != effectiveInt) {
            cmd.applyLevelTime = true;
            cmd.levelTime      = effectiveInt;
        }
    }

    if (mRecordedTime) {
        bool const daylightRunning =
            mDoDaylightCycle
            && (in.partialTickOverridePresent ? (in.seekTargetTick < 0) : (!in.paused && in.seekTargetTick < 0));
        float partial = 0.0f;
        if (daylightRunning) {
            if (in.partialTickOverridePresent) {
                partial = in.partialTickOverride;
            } else if (in.entityPartialTick) {
                partial = *in.entityPartialTick;
            }
        }
        cmd.publishTimeState  = true;
        cmd.recordedTimeTicks = *mRecordedTime;
        cmd.daylightRunning   = daylightRunning;
        cmd.partialTick       = partial;
    }

    cmd.publishTimeOverride    = true;
    cmd.timeOverride           = mTimeOfDayOverride;
    cmd.publishWeatherOverride = true;
    cmd.weatherOverride        = mWeatherOverride;

    if (in.hasPlayer && in.hasWeather) {
        if (auto const levels = resolveWeatherOverride(mWeatherOverride)) {
            cmd.writeWeather = true;
            cmd.rain         = levels->rain;
            cmd.lightning    = levels->lightning;
            cmd.writeFog     = true;
            cmd.fog          = levels->fog;
        } else {
            bool const modeChanged         = (mWeatherOverride != mLastAppliedWeather);
            bool const recordedRainChanged = (static_cast<float>(mRecordedRain) != mLastAppliedRecordedRain);
            cmd.writeWeather               = true;
            cmd.rain                       = static_cast<float>(mRecordedRain);
            cmd.lightning                  = static_cast<float>(mRecordedLightning);
            if (modeChanged || recordedRainChanged) {
                cmd.writeFog = true;
                cmd.fog      = cmd.rain;
                if (mRecordedRain > 0.0f) {
                    cmd.primeWeatherRenderer = true;
                }
            }
        }
    }
    return cmd;
}

void ReplayEnvironmentState::commitApply(EnvironmentCommand const& cmd) noexcept {
    // Sentinels advance only for a command that was actually written, matching the PC apply order.
    if (!cmd.writeWeather) {
        return;
    }
    mLastAppliedWeather = cmd.weatherOverride;
    if (cmd.weatherOverride == ReplayWeatherMode::Clear) {
        mLastAppliedRecordedRain = -1.0f;
    } else if (cmd.weatherOverride != ReplayWeatherMode::Recorded) {
        mLastAppliedRecordedRain = -1.0f;
    } else if (cmd.writeFog) {
        mLastAppliedRecordedRain   = cmd.fog;
        mWeatherRendererNeedsPrime = cmd.primeWeatherRenderer || mWeatherRendererNeedsPrime;
    }
}

} // namespace playback::core::replay
