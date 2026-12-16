#include "playback/core/replay/WorldEnvironmentApplier.h"

#include <tuple>

namespace playback::core::replay {

WorldEnvironmentApplier::WorldEnvironmentApplier(ports::IWorldEnvironment& sink) noexcept : mSink(sink) {}

ReplayEnvironmentState& WorldEnvironmentApplier::state() noexcept { return mState; }

ReplayEnvironmentState const& WorldEnvironmentApplier::state() const noexcept { return mState; }

ObserveResult WorldEnvironmentApplier::observe(
    uint16_t         packetId,
    std::string_view payload,
    bool             processingSnapshot,
    bool             chunkInjectionPending,
    bool             timelineChunksStreaming
) {
    return mObserver.observe(packetId, payload, processingSnapshot, chunkInjectionPending, timelineChunksStreaming);
}

EnvironmentApplyInputs WorldEnvironmentApplier::assemble(EnvironmentSample const& sample) const noexcept {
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
    } else {
        std::lock_guard lock(mConfirmed->mutex);
        // evaluate takes an int. For an unknown clock, choose a value distinct from the target.
        auto const target       = mState.timeOfDayOverride().value_or(mState.recordedTime().value_or(0));
        inputs.currentLevelTime = mConfirmed->appliedLevelTime.value_or(target < 0 ? 0 : -1);
    }
    return inputs;
}

void WorldEnvironmentApplier::enforce(EnvironmentSample const& sample) noexcept {
    commitConfirmedWeather();
    auto const                   cache  = mConfirmed;
    auto const                   gen    = worldGeneration();
    EnvironmentApplyInputs const inputs = assemble(sample);
    EnvironmentCommand const     cmd    = mState.evaluate(inputs);
    // PC returns before any write when the session is inactive, and does not commit.
    if (!inputs.sessionActive) {
        return;
    }

    if (cmd.applyLevelTime) {
        // Android has no read, so skip a time already written. PC's evaluate already compared the read.
        bool const              live = mSink.readLevelTime().has_value();
        std::optional<uint64_t> revision;
        {
            std::lock_guard lock(cache->mutex);
            if (live || (cache->appliedLevelTime != cmd.levelTime && cache->pendingLevelTime != cmd.levelTime)) {
                cache->pendingLevelTime = cmd.levelTime;
                revision                = cache->timeRevision;
            }
        }
        if (revision) {
            mSink.applyLevelTimeAsync(cmd.levelTime, [cache, gen, rev = *revision, val = cmd.levelTime](bool applied) {
                std::lock_guard lock(cache->mutex);
                if (cache->worldGeneration != gen || cache->timeRevision != rev) return;
                if (cache->pendingLevelTime == val) cache->pendingLevelTime.reset();
                if (applied) cache->appliedLevelTime = val;
            });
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
        // Android skips an unchanged flag. PC rewrites every tick (its sink no-ops this).
        bool const              always = mSink.alwaysApplyWeatherAndDaylight();
        std::optional<uint64_t> revision;
        {
            std::lock_guard lock(cache->mutex);
            if (always || (cache->daylightStopped != stopped && cache->pendingDaylightStopped != stopped)) {
                cache->pendingDaylightStopped = stopped;
                revision                      = cache->daylightRevision;
            }
        }
        if (revision) {
            mSink.setDaylightCycleStoppedAsync(stopped, [cache, gen, rev = *revision, stopped](bool applied) {
                std::lock_guard lock(cache->mutex);
                if (cache->worldGeneration != gen || cache->daylightRevision != rev) return;
                if (cache->pendingDaylightStopped == stopped) cache->pendingDaylightStopped.reset();
                if (applied) cache->daylightStopped = stopped;
            });
        }
    }

    if (cmd.writeWeather) {
        float const                           fog = cmd.writeFog ? cmd.fog : cmd.rain;
        std::tuple<float, float, float> const triple{cmd.rain, cmd.lightning, fog};
        // Android pins only when the triple changes. PC rewrites every tick and must still see
        // writeFog=false once the recorded-rain sentinel has been committed.
        bool const              always = mSink.alwaysApplyWeatherAndDaylight();
        std::optional<uint64_t> revision;
        {
            std::lock_guard lock(cache->mutex);
            if (always || (cache->writtenWeather != triple && cache->pendingWeather != triple)) {
                cache->pendingWeather = triple;
                revision              = cache->weatherRevision;
            }
        }
        if (revision) {
            mSink.writeWeatherAsync(
                cmd.rain,
                cmd.lightning,
                cmd.writeFog,
                fog,
                [cache, gen, rev = *revision, triple, cmd](bool applied) {
                    std::lock_guard lock(cache->mutex);
                    if (cache->worldGeneration != gen || cache->weatherRevision != rev) return;
                    if (cache->pendingWeather == triple) cache->pendingWeather.reset();
                    if (applied) {
                        cache->writtenWeather          = triple;
                        cache->pendingWeatherCommitCmd = cmd;
                    }
                }
            );
            commitConfirmedWeather();
        }
        if (cmd.primeWeatherRenderer) {
            mSink.notePrimeWeatherRenderer();
        }
    }
}

void WorldEnvironmentApplier::reset() noexcept {
    mState.reset();
    advanceWorldGeneration();
}

void WorldEnvironmentApplier::commitConfirmedWeather() noexcept {
    std::lock_guard lock(mConfirmed->mutex);
    if (mConfirmed->pendingWeatherCommitCmd) {
        mState.commitApply(*mConfirmed->pendingWeatherCommitCmd);
        mConfirmed->pendingWeatherCommitCmd.reset();
    }
}

void WorldEnvironmentApplier::ConfirmedCache::clear() noexcept {
    appliedLevelTime.reset();
    pendingLevelTime.reset();
    writtenWeather.reset();
    pendingWeather.reset();
    pendingWeatherCommitCmd.reset();
    daylightStopped.reset();
    pendingDaylightStopped.reset();
    ++timeRevision;
    ++weatherRevision;
    ++daylightRevision;
}

void WorldEnvironmentApplier::advanceWorldGeneration() noexcept {
    std::lock_guard lock(mConfirmed->mutex);
    ++mConfirmed->worldGeneration;
    mConfirmed->clear();
}

uint64_t WorldEnvironmentApplier::worldGeneration() const noexcept {
    std::lock_guard lock(mConfirmed->mutex);
    return mConfirmed->worldGeneration;
}

void WorldEnvironmentApplier::invalidateAppliedCache() noexcept {
    std::lock_guard lock(mConfirmed->mutex);
    mConfirmed->clear();
}

void WorldEnvironmentApplier::invalidateAppliedTime() noexcept {
    std::lock_guard lock(mConfirmed->mutex);
    mConfirmed->appliedLevelTime.reset();
    mConfirmed->pendingLevelTime.reset();
    ++mConfirmed->timeRevision;
}

void WorldEnvironmentApplier::invalidateAppliedWeather() noexcept {
    std::lock_guard lock(mConfirmed->mutex);
    mConfirmed->writtenWeather.reset();
    mConfirmed->pendingWeather.reset();
    mConfirmed->pendingWeatherCommitCmd.reset();
    ++mConfirmed->weatherRevision;
}

void WorldEnvironmentApplier::invalidateAppliedDaylight() noexcept {
    std::lock_guard lock(mConfirmed->mutex);
    mConfirmed->daylightStopped.reset();
    mConfirmed->pendingDaylightStopped.reset();
    ++mConfirmed->daylightRevision;
}

void WorldEnvironmentApplier::setTimeOfDayOverride(std::optional<double> ticks) noexcept {
    mState.setTimeOfDayOverride(ticks);
}

void WorldEnvironmentApplier::setWeatherOverride(ReplayWeatherMode mode) noexcept { mState.setWeatherOverride(mode); }

} // namespace playback::core::replay
