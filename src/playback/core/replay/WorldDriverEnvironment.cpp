#include "playback/core/replay/WorldDriver.h"

#include "playback/game/Client.h"
#include "playback/game/View.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace playback::core::replay {

void WorldDriver::enforceReplayWorldTime(std::optional<float> partialTickOverride) {
    if ((!mLiveSession && !hasJoinedReplayWorld()) || shouldInterruptCurrentTick()) return;
    auto const guard = activeGuard();
    if (guard == game::WorldGuard{}) return;

    if (partialTickOverride && !std::isfinite(*partialTickOverride)) partialTickOverride.reset();
    EnvironmentApplyInputs inputs{};
    inputs.sessionActive              = true;
    inputs.hasPlayer                  = true;
    inputs.hasWeather                 = !mLiveSession || mEnvironment.weatherOverride() != ReplayWeatherMode::Recorded;
    inputs.paused                     = mIsPaused;
    inputs.seekTargetTick             = mSeekTargetTick;
    inputs.partialTickOverridePresent = partialTickOverride.has_value();
    inputs.partialTickOverride        = std::clamp(partialTickOverride.value_or(0.0f), 0.0f, 1.0f);
    auto const cmd                    = mEnvironment.evaluate(inputs);

    // The provider takes a complete snapshot, including midnight when evaluate skips a zero-to-zero write.
    game::WorldEnvironmentState state{};
    if (cmd.timeOverride) {
        double const whole        = std::floor(*cmd.timeOverride);
        state.timeOfDay           = static_cast<int32_t>(whole);
        state.partialTickOverride = static_cast<float>(*cmd.timeOverride - whole);
        state.stopDaylightCycle   = true;
    } else if (cmd.publishTimeState) {
        state.timeOfDay           = cmd.recordedTimeTicks;
        state.partialTickOverride = cmd.partialTick;
        state.stopDaylightCycle   = !cmd.daylightRunning;
    } else {
        state.stopDaylightCycle = !mEnvironment.doDaylightCycle();
    }
    if (cmd.writeWeather) {
        state.rainLevel      = std::clamp(cmd.rain, 0.0f, 1.0f);
        state.lightningLevel = std::clamp(cmd.lightning, 0.0f, 1.0f);
        state.lockWeather    = cmd.weatherOverride != ReplayWeatherMode::Recorded;
    }

    auto const caps     = game::client::capabilitySnapshot(mContext);
    state.hideParticles = mHideParticles && caps.hideParticles.available;
    state.solidSky      = mSolidSky && caps.solidSky.available;
    if (state.solidSky) {
        auto const channel = [this](unsigned shift) {
            return static_cast<float>((mSolidSkyColor >> shift) & 255u) / 255.0f;
        };
        state.solidSkyColor = model::Vec3{channel(16), channel(8), channel(0)};
    }
    auto const status = game::view::applyWorldEnvironment(mContext, guard, state);
    if (game::isOk(status)) mEnvironment.commitApply(cmd);
    else report(status);
    if (caps.particleAging.available)
        report(
            game::view::setParticleAgingPaused(mContext, guard, shouldFreezeLevel() || mBulkSeekMode || mInSnapshot)
        );
}

void WorldDriver::setTimeOfDayOverride(std::optional<double> ticks) {
    if (ticks
        && (!std::isfinite(*ticks) || *ticks < std::numeric_limits<int32_t>::min()
            || std::floor(*ticks) > std::numeric_limits<int32_t>::max()))
        return;
    if (mEnvironment.timeOfDayOverride() == ticks) return;
    mEnvironment.setTimeOfDayOverride(ticks);
    enforceReplayWorldTime();
}

void WorldDriver::setWeatherOverride(ReplayWeatherMode mode) {
    if (mEnvironment.weatherOverride() == mode) return;
    mEnvironment.setWeatherOverride(mode);
    enforceReplayWorldTime();
}

void WorldDriver::setSolidSky(bool enabled, uint32_t color) {
    color &= 0xffffffu;
    if (mSolidSky == enabled && (!enabled || mSolidSkyColor == color)) return;
    mSolidSky      = enabled;
    mSolidSkyColor = color;
    enforceReplayWorldTime();
}

void WorldDriver::resetEnvironment() {
    auto const guard = activeGuard();
    if (guard != game::WorldGuard{}) {
        auto const caps = game::client::capabilitySnapshot(mContext);
        if (caps.hideParticles.available) report(game::view::setParticlesHidden(mContext, guard, false));
        if (caps.particleAging.available) report(game::view::setParticleAgingPaused(mContext, guard, false));
        if (!mLiveSession) report(game::view::clearParticles(mContext, guard));
        report(game::view::restoreWorldEnvironment(mContext, guard));
    }
    mEnvironment.reset();
    mSolidSky      = false;
    mSolidSkyColor = 0;
    mHideParticles = false;
}

} // namespace playback::core::replay
