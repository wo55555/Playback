#pragma once

#include "playback/ports/IWorldEnvironment.h"
#include "playback/visuals/ReplayWorldEnvHooks.h"

#include "mc/world/actor/player/Player.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/Weather.h"
#include "mc/world/level/dimension/Dimension.h"

#include <optional>

namespace playback::platform::windows::replay {

class WindowsReplayBackend;

// PC writes for recorded time and weather. Header-only so Level.h stays out of core and out of
// WindowsReplayBackend.h. Only WindowsReplayBackendWorld.cpp includes this. The controller calls readLevelTime
// before the recorded-time check, so this returns nullopt unless a player exists and a recorded time or an
// override is set (the original read gate).
class WindowsReplayWorldEnv final : public ports::IWorldEnvironment {
public:
    explicit WindowsReplayWorldEnv(WindowsReplayBackend& backend) noexcept : mBackend(backend) {}

    [[nodiscard]] std::optional<int> readLevelTime() const override;

    [[nodiscard]] bool alwaysApplyWeatherAndDaylight() const noexcept override;

    void applyLevelTime(int ticks) override { applyLevelTimeAsync(ticks, {}); }
    void applyLevelTimeAsync(int ticks, ApplyCallback onComplete, ports::WorldWriteGuard const& guard = {}) override;

    // Rain and lightning are always written. Fog is written only when writeFog is set; the float is the
    // controller's stand-in (rain) when writeFog is false and must be ignored.
    void writeWeather(float rain, float lightning, bool writeFog, float fog) override {
        writeWeatherAsync(rain, lightning, writeFog, fog, {});
    }
    void writeWeatherAsync(
        float                         rain,
        float                         lightning,
        bool                          writeFog,
        float                         fog,
        ApplyCallback                 onComplete,
        ports::WorldWriteGuard const& guard = {}
    ) override;

    void setDaylightCycleStopped(bool stopped) override { setDaylightCycleStoppedAsync(stopped, {}); }
    void setDaylightCycleStoppedAsync(
        bool                          stopped,
        ApplyCallback                 onComplete,
        ports::WorldWriteGuard const& guard = {}
    ) override;

    void publishTimeState(int recordedTicks, bool daylightRunning, float partialTick) override;

    void publishTimeOverride(std::optional<double> ticks) override;

    void publishWeatherOverride(core::replay::ReplayWeatherMode mode) override;

    // Flag only. primePausedWeatherRenderer still does the camera work.
    void notePrimeWeatherRenderer() override;

private:
    WindowsReplayBackend& mBackend;
};

} // namespace playback::platform::windows::replay

#include "playback/platform/windows/replay/WindowsReplayBackend.h"

namespace playback::platform::windows::replay {

inline std::optional<int> WindowsReplayWorldEnv::readLevelTime() const {
    if (!mBackend.mReplayPlayer) {
        return std::nullopt;
    }
    if (!mBackend.mEnvironment.state().recordedTime() && !mBackend.mEnvironment.state().timeOfDayOverride()) {
        return std::nullopt;
    }
    return mBackend.mReplayPlayer->getLevel().getTime();
}

inline bool WindowsReplayWorldEnv::alwaysApplyWeatherAndDaylight() const noexcept {
    return mBackend.mReplayPlayer != nullptr;
}

inline void WindowsReplayWorldEnv::setDaylightCycleStoppedAsync(
    bool          stopped,
    ApplyCallback onComplete,
    ports::WorldWriteGuard const&
) {
    // Replay world rules permanently disable doDaylightCycle.
    if (onComplete) onComplete(mBackend.mReplayPlayer != nullptr && stopped);
}

inline void
WindowsReplayWorldEnv::applyLevelTimeAsync(int ticks, ApplyCallback onComplete, ports::WorldWriteGuard const&) {
    if (!mBackend.mReplayPlayer) {
        if (onComplete) onComplete(false);
        return;
    }
    mBackend.mReplayPlayer->getLevel().setTime(ticks);
    if (onComplete) onComplete(true);
}

inline void WindowsReplayWorldEnv::writeWeatherAsync(
    float         rain,
    float         lightning,
    bool          writeFog,
    float         fog,
    ApplyCallback onComplete,
    ports::WorldWriteGuard const&
) {
    if (!mBackend.mReplayPlayer) {
        if (onComplete) onComplete(false);
        return;
    }
    auto& dimension = mBackend.mReplayPlayer->getDimension();
    if (!dimension.mHasWeather || !dimension.mWeather) {
        if (onComplete) onComplete(false);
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
    if (onComplete) onComplete(true);
}

inline void WindowsReplayWorldEnv::publishTimeState(int recordedTicks, bool daylightRunning, float partialTick) {
    visuals::setReplayWorldTimeState(recordedTicks, daylightRunning, partialTick);
}

inline void WindowsReplayWorldEnv::publishTimeOverride(std::optional<double> ticks) {
    visuals::setReplayWorldTimeOverride(ticks);
}

inline void WindowsReplayWorldEnv::publishWeatherOverride(core::replay::ReplayWeatherMode mode) {
    visuals::setReplayWeatherOverride(mode);
}

inline void WindowsReplayWorldEnv::notePrimeWeatherRenderer() { mBackend.mWeatherRendererNeedsPrime = true; }

} // namespace playback::platform::windows::replay
