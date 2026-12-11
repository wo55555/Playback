#include "playback/core/replay/ReplayEnvironmentController.h"

#include <tuple>

namespace playback::core::replay {

ReplayEnvironmentController::ReplayEnvironmentController(ports::IReplayEnvironmentSink& sink) noexcept : mSink(sink) {}

ReplayEnvironmentState& ReplayEnvironmentController::state() noexcept { return mState; }

ReplayEnvironmentState const& ReplayEnvironmentController::state() const noexcept { return mState; }

ObserveResult ReplayEnvironmentController::observe(
    uint16_t         packetId,
    std::string_view payload,
    bool             processingSnapshot,
    bool             chunkInjectionPending,
    bool             timelineChunksStreaming
) {
    return mObserver.observe(packetId, payload, processingSnapshot, chunkInjectionPending, timelineChunksStreaming);
}

EnvironmentApplyInputs ReplayEnvironmentController::assemble(EnvironmentSample const& sample) const noexcept {
    EnvironmentApplyInputs inputs;
    inputs.sessionActive              = sample.sessionActive;
    inputs.hasPlayer                  = sample.hasPlayer;
    inputs.hasWeather                 = sample.hasWeather;
    inputs.paused                     = sample.paused;
    inputs.seekTargetTick             = sample.seekTargetTick;
    inputs.partialTickOverridePresent = sample.partialTickOverridePresent;
    inputs.partialTickOverride        = sample.partialTickOverride;
    inputs.entityPartialTick          = sample.entityPartialTick;
    // A live read (PC) wins. Otherwise the last written time stands in (Android has no read).
    if (std::optional<int> const read = mSink.readLevelTime()) {
        inputs.currentLevelTime = *read;
    } else if (mLastAppliedLevelTime) {
        inputs.currentLevelTime = *mLastAppliedLevelTime;
    }
    return inputs;
}

void ReplayEnvironmentController::enforce(EnvironmentSample const& sample) noexcept {
    EnvironmentApplyInputs const inputs = assemble(sample);
    EnvironmentCommand const     cmd    = mState.evaluate(inputs);
    // PC returns before any write when the session is inactive, and does not commit.
    if (!inputs.sessionActive) {
        return;
    }

    if (cmd.applyLevelTime) {
        // Android has no read, so skip a time already written. PC's evaluate already compared the read.
        bool const alreadyApplied =
            !mSink.readLevelTime() && mLastAppliedLevelTime && *mLastAppliedLevelTime == cmd.levelTime;
        if (!alreadyApplied) {
            mSink.applyLevelTime(cmd.levelTime);
            mLastAppliedLevelTime = cmd.levelTime;
        }
    }

    // Republished on every enforce. PC visuals listeners expect the tick; there is no cache.
    if (cmd.publishTimeState) {
        mSink.publishTimeState(cmd.recordedTimeTicks, cmd.daylightRunning, cmd.partialTick);
    }
    if (cmd.publishTimeOverride) {
        mSink.publishTimeOverride(cmd.timeOverride);
    }
    if (cmd.publishWeatherOverride) {
        mSink.publishWeatherOverride(cmd.weatherOverride);
    }

    if (cmd.publishTimeState) {
        bool const stopped = !cmd.daylightRunning;
        // Android skips an unchanged flag. A live clock read means PC, whose sink no-ops this.
        if (mSink.readLevelTime() || mLastDaylightStopped != stopped) {
            mSink.setDaylightCycleStopped(stopped);
            mLastDaylightStopped = stopped;
        }
    }

    if (cmd.writeWeather) {
        float const                           fog = cmd.writeFog ? cmd.fog : cmd.rain;
        std::tuple<float, float, float> const triple{cmd.rain, cmd.lightning, fog};
        // Android pins only when the triple changes. PC rewrites every tick and must still see
        // writeFog=false once the recorded-rain sentinel has been committed.
        if (mSink.readLevelTime() || mLastWrittenWeather != triple) {
            mSink.writeWeather(cmd.rain, cmd.lightning, cmd.writeFog, fog);
            mLastWrittenWeather = triple;
        }
        if (cmd.primeWeatherRenderer) {
            mSink.notePrimeWeatherRenderer();
        }
        // Sentinels advance only for a command that was actually written (PC commits inside writeWeather).
        mState.commitApply(cmd);
    }
}

void ReplayEnvironmentController::reset() noexcept {
    mState.reset();
    mLastAppliedLevelTime.reset();
    mLastWrittenWeather.reset();
    mLastDaylightStopped.reset();
}

void ReplayEnvironmentController::setTimeOfDayOverride(std::optional<double> ticks) noexcept {
    mState.setTimeOfDayOverride(ticks);
}

void ReplayEnvironmentController::setWeatherOverride(ReplayWeatherMode mode) noexcept {
    mState.setWeatherOverride(mode);
}

} // namespace playback::core::replay
