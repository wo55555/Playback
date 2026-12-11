#pragma once

#include "playback/ports/IWorldEnvironment.h"
#include "playback/visuals/ReplayWorldEnvHooks.h"

#include "mc/world/actor/player/Player.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/Weather.h"
#include "mc/world/level/dimension/Dimension.h"

#include <optional>

namespace playback::replay {

class ReplaySession;

// PC writes for recorded time and weather. Header-only so Level.h stays out of core and out of ReplaySession.h.
// Only ReplaySessionWorld.cpp includes this. The controller calls readLevelTime before the recorded-time check, so
// this returns nullopt unless a player exists and a recorded time or an override is set (the old read gate).
class WindowsWorldEnvironment final : public ports::IWorldEnvironment {
public:
    explicit WindowsWorldEnvironment(ReplaySession& session) noexcept : mSession(session) {}

    [[nodiscard]] std::optional<int> readLevelTime() const override;

    [[nodiscard]] bool alwaysApplyWeatherAndDaylight() const noexcept override;

    void applyLevelTime(int ticks) override;

    // Rain and lightning are always written. Fog is written only when writeFog is set; the float is the
    // controller's stand-in (rain) when writeFog is false and must be ignored.
    void writeWeather(float rain, float lightning, bool writeFog, float fog) override;

    void publishTimeState(int recordedTicks, bool daylightRunning, float partialTick) override;

    void publishTimeOverride(std::optional<double> ticks) override;

    void publishWeatherOverride(core::replay::ReplayWeatherMode mode) override;

    // Flag only. primePausedWeatherRenderer still does the camera work.
    void notePrimeWeatherRenderer() override;

private:
    ReplaySession& mSession;
};

} // namespace playback::replay

#include "playback/replay/ReplaySession.h"

namespace playback::replay {

inline std::optional<int> WindowsWorldEnvironment::readLevelTime() const {
    if (!mSession.mReplayPlayer) {
        return std::nullopt;
    }
    if (!mSession.mEnvironment.state().recordedTime() && !mSession.mEnvironment.state().timeOfDayOverride()) {
        return std::nullopt;
    }
    return mSession.mReplayPlayer->getLevel().getTime();
}

inline bool WindowsWorldEnvironment::alwaysApplyWeatherAndDaylight() const noexcept {
    return mSession.mReplayPlayer != nullptr;
}

inline void WindowsWorldEnvironment::applyLevelTime(int ticks) {
    if (!mSession.mReplayPlayer) {
        return;
    }
    mSession.mReplayPlayer->getLevel().setTime(ticks);
}

inline void WindowsWorldEnvironment::writeWeather(float rain, float lightning, bool writeFog, float fog) {
    if (!mSession.mReplayPlayer) {
        return;
    }
    auto& dimension = mSession.mReplayPlayer->getDimension();
    if (!dimension.mHasWeather || !dimension.mWeather) {
        return;
    }
    auto& weather                 = *dimension.mWeather.get();
    weather.mRainLevel            = rain;
    weather.mOldRainLevel         = rain;
    weather.mTargetRainLevel      = rain;
    weather.mLightningLevel       = lightning;
    weather.mOldLightningLevel    = lightning;
    weather.mTargetLightningLevel = lightning;
    if (writeFog) {
        weather.mFogLevel = fog;
    }
}

inline void WindowsWorldEnvironment::publishTimeState(int recordedTicks, bool daylightRunning, float partialTick) {
    visuals::setReplayWorldTimeState(recordedTicks, daylightRunning, partialTick);
}

inline void WindowsWorldEnvironment::publishTimeOverride(std::optional<double> ticks) {
    visuals::setReplayWorldTimeOverride(ticks);
}

inline void WindowsWorldEnvironment::publishWeatherOverride(core::replay::ReplayWeatherMode mode) {
    visuals::setReplayWeatherOverride(mode);
}

inline void WindowsWorldEnvironment::notePrimeWeatherRenderer() { mSession.mWeatherRendererNeedsPrime = true; }

} // namespace playback::replay
