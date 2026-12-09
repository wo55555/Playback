#include "playback/core/replay/ReplayEnvironmentState.h"

#include <algorithm>
#include <cmath>

namespace playback::core::replay {

namespace {

[[nodiscard]] float clampLevelEventIntensity(int eventData) noexcept {
    return std::clamp(static_cast<float>(eventData) / 65535.0f, 0.0f, 1.0f);
}

} // namespace

void ReplayEnvironmentState::reset() noexcept {
    mRecordedTime.reset();
    mDoDaylightCycle         = true;
    mInitialDoDaylightCycle  = true;
    mStartGameDaylightLocked = false;
    mDoWeatherCycle          = true;
    mRecordedRain            = 0.0f;
    mRecordedLightning       = 0.0f;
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
    mRecordedRain            = rainLevel;
    mRecordedLightning       = lightningLevel;
}

void ReplayEnvironmentState::setRecordedTime(int ticks) noexcept { mRecordedTime = ticks; }

void ReplayEnvironmentState::clearRecordedTime() noexcept { mRecordedTime.reset(); }

void ReplayEnvironmentState::advanceRecordedTime() noexcept {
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

void ReplayEnvironmentState::noteStartRaining(int eventData) noexcept {
    mRecordedRain = clampLevelEventIntensity(eventData);
}

void ReplayEnvironmentState::noteStopRaining() noexcept { mRecordedRain = 0.0f; }

void ReplayEnvironmentState::noteStartThunderstorm(int eventData) noexcept {
    mRecordedLightning = clampLevelEventIntensity(eventData);
}

void ReplayEnvironmentState::noteStopThunderstorm() noexcept { mRecordedLightning = 0.0f; }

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

float ReplayEnvironmentState::recordedRain() const noexcept { return mRecordedRain; }

float ReplayEnvironmentState::recordedLightning() const noexcept { return mRecordedLightning; }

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
        float targetRain      = mRecordedRain;
        float targetLightning = mRecordedLightning;
        switch (mWeatherOverride) {
        case ReplayWeatherMode::Clear:
            targetRain      = 0.0f;
            targetLightning = 0.0f;
            break;
        case ReplayWeatherMode::Overcast:
        case ReplayWeatherMode::Rain:
        case ReplayWeatherMode::Snow:
            targetRain      = 1.0f;
            targetLightning = 0.0f;
            break;
        case ReplayWeatherMode::Thunder:
            targetRain      = 1.0f;
            targetLightning = 1.0f;
            break;
        case ReplayWeatherMode::Recorded:
            break;
        }
        bool const modeChanged         = (mWeatherOverride != mLastAppliedWeather);
        bool const recordedRainChanged = (mRecordedRain != mLastAppliedRecordedRain);
        cmd.writeWeather               = true;
        cmd.rain                       = targetRain;
        cmd.lightning                  = targetLightning;
        if (mWeatherOverride == ReplayWeatherMode::Clear) {
            cmd.writeFog = true;
            cmd.fog      = 0.0f;
        } else if (mWeatherOverride != ReplayWeatherMode::Recorded) {
            cmd.writeFog = true;
            cmd.fog      = 1.0f;
        } else if (modeChanged || recordedRainChanged) {
            cmd.writeFog = true;
            cmd.fog      = mRecordedRain;
            if (mRecordedRain > 0.0f) {
                cmd.primeWeatherRenderer = true;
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
