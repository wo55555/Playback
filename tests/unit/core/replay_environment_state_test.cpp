#include "playback/core/replay/ReplayEnvironmentState.h"

#include <cmath>
#include <limits>
#include <optional>

#include "testing/test_framework.h"

namespace playback::core::replay {
namespace {

EnvironmentApplyInputs activeInputs() {
    EnvironmentApplyInputs in;
    in.sessionActive = true;
    in.hasPlayer     = true;
    in.hasWeather    = true;
    return in;
}

TEST(ReplayEnvironmentStateTest, InactiveSessionReturnsEmptyCommand) {
    ReplayEnvironmentState state;
    state.setRecordedTime(12000);
    state.noteStartRaining(65535);
    state.setWeatherOverride(ReplayWeatherMode::Rain);

    EnvironmentApplyInputs in;
    in.sessionActive = false;
    in.hasPlayer     = true;
    in.hasWeather    = true;

    EnvironmentCommand const cmd = state.evaluate(in);
    EXPECT_FALSE(cmd.applyLevelTime);
    EXPECT_FALSE(cmd.publishTimeState);
    EXPECT_FALSE(cmd.publishTimeOverride);
    EXPECT_FALSE(cmd.publishWeatherOverride);
    EXPECT_FALSE(cmd.writeWeather);
    EXPECT_FALSE(cmd.writeFog);
    EXPECT_FALSE(cmd.primeWeatherRenderer);
}

TEST(ReplayEnvironmentStateTest, StartGameDaylightLockAndAlwaysDaySnapshotLie) {
    ReplayEnvironmentState state;
    state.applyStartGame(true, true, true, 0.25f, 0.5f);

    EXPECT_TRUE(state.startGameDaylightLocked());
    EXPECT_FALSE(state.initialDoDaylightCycle());
    EXPECT_FALSE(state.doDaylightCycle());
    EXPECT_TRUE(state.doWeatherCycle());
    EXPECT_FLOAT_EQ(state.recordedRain(), 0.25f);
    EXPECT_FLOAT_EQ(state.recordedLightning(), 0.5f);

    // Snapshot lie: dodaylightcycle=true while Always Day is locked and a snapshot is being applied.
    EXPECT_FALSE(state.noteDaylightCycleRule(true, true, false, false));
    EXPECT_FALSE(state.doDaylightCycle());

    // Chunk injection still pending, timeline chunks not streaming: the same lie is swallowed.
    EXPECT_FALSE(state.noteDaylightCycleRule(true, false, true, false));
    EXPECT_FALSE(state.doDaylightCycle());

    // Streaming timeline chunks are real rule changes and must stick.
    EXPECT_TRUE(state.noteDaylightCycleRule(true, false, true, true));
    EXPECT_TRUE(state.doDaylightCycle());

    // A false rule is never swallowed, even during a snapshot.
    EXPECT_TRUE(state.noteDaylightCycleRule(false, true, true, false));
    EXPECT_FALSE(state.doDaylightCycle());

    ReplayEnvironmentState unlocked;
    unlocked.applyStartGame(false, true, false, 0.0f, 0.0f);
    EXPECT_FALSE(unlocked.startGameDaylightLocked());
    EXPECT_TRUE(unlocked.initialDoDaylightCycle());
    EXPECT_TRUE(unlocked.doDaylightCycle());
    EXPECT_FALSE(unlocked.doWeatherCycle());
    EXPECT_TRUE(unlocked.noteDaylightCycleRule(false, true, false, false));
    EXPECT_FALSE(unlocked.doDaylightCycle());
}

TEST(ReplayEnvironmentStateTest, RainAndThunderClampLevelEventIntensity) {
    ReplayEnvironmentState state;

    state.noteStartRaining(0);
    EXPECT_FLOAT_EQ(state.recordedRain(), 0.0f);
    state.noteStartRaining(32768);
    EXPECT_FLOAT_EQ(state.recordedRain(), 32768.0f / 65535.0f);
    state.noteStartRaining(65535);
    EXPECT_FLOAT_EQ(state.recordedRain(), 1.0f);
    state.noteStartRaining(100000);
    EXPECT_FLOAT_EQ(state.recordedRain(), 1.0f);
    state.noteStartRaining(-10);
    EXPECT_FLOAT_EQ(state.recordedRain(), 0.0f);

    state.noteStopRaining();
    EXPECT_FLOAT_EQ(state.recordedRain(), 0.0f);

    state.noteStartThunderstorm(65535);
    EXPECT_FLOAT_EQ(state.recordedLightning(), 1.0f);
    state.noteStartThunderstorm(16384);
    EXPECT_FLOAT_EQ(state.recordedLightning(), 16384.0f / 65535.0f);
    state.noteStartThunderstorm(-1);
    EXPECT_FLOAT_EQ(state.recordedLightning(), 0.0f);
    state.noteStopThunderstorm();
    EXPECT_FLOAT_EQ(state.recordedLightning(), 0.0f);

    state.noteWeatherCycleRule(false);
    EXPECT_FALSE(state.doWeatherCycle());
    state.noteWeatherCycleRule(true);
    EXPECT_TRUE(state.doWeatherCycle());
}

TEST(ReplayEnvironmentStateTest, TimelineWeatherAdvancesWithoutDaylightAndClampsAtTargets) {
    using Update = ReplayEnvironmentState::WeatherUpdate;
    ReplayEnvironmentState state;
    state.applyStartGame(true, false, false, 0.0f, 0.0f);
    state.noteStartRaining(65535, Update::Timeline);
    state.noteStartThunderstorm(1000, Update::Timeline);
    EXPECT_FALSE(state.needsPrecipitation());
    EXPECT_FLOAT_EQ(state.evaluate(activeInputs()).rain, 0.0f);
    state.advanceRecordedTime();
    auto const first = state.evaluate(activeInputs());
    EXPECT_FLOAT_EQ(first.rain, 0.01f);
    EXPECT_FLOAT_EQ(first.lightning, 0.01f);
    EXPECT_FLOAT_EQ(first.fog, first.rain);
    EXPECT_TRUE(state.needsPrecipitation());
    for (int i = 1; i < 50; ++i) {
        state.advanceRecordedTime();
    }
    auto const halfway = state.evaluate(activeInputs());
    EXPECT_FLOAT_EQ(halfway.rain, 0.5f);
    EXPECT_FLOAT_EQ(halfway.lightning, 1000.0f / 65535.0f);

    state.noteStopRaining(Update::Timeline);
    state.noteStopThunderstorm(Update::Timeline);
    EXPECT_FLOAT_EQ(state.evaluate(activeInputs()).rain, 0.5f);
    state.advanceRecordedTime();
    auto const fading = state.evaluate(activeInputs());
    EXPECT_FLOAT_EQ(fading.rain, 0.49f);
    EXPECT_NEAR(fading.lightning, halfway.lightning - 0.01f, 1e-6f);
    for (int i = 1; i < 50; ++i) {
        state.advanceRecordedTime();
    }
    EXPECT_FALSE(state.needsPrecipitation());
    EXPECT_FLOAT_EQ(state.evaluate(activeInputs()).lightning, 0.0f);
}

TEST(ReplayEnvironmentStateTest, SeekWeatherBaselineDiscardsPendingTimelineTargets) {
    using Update = ReplayEnvironmentState::WeatherUpdate;
    ReplayEnvironmentState state;
    state.noteStartRaining(65535, Update::Timeline);
    state.noteStartThunderstorm(65535, Update::Timeline);
    state.advanceRecordedTime();
    state.restoreInitialDaylightCycle();
    state.noteStartRaining(32768, Update::Baseline);
    state.noteStopThunderstorm(Update::Baseline);
    auto const restored = state.evaluate(activeInputs());
    EXPECT_FLOAT_EQ(restored.rain, 32768.0f / 65535.0f);
    EXPECT_FLOAT_EQ(restored.lightning, 0.0f);
    state.advanceRecordedTime();
    EXPECT_FLOAT_EQ(state.evaluate(activeInputs()).rain, restored.rain);
    EXPECT_FLOAT_EQ(state.evaluate(activeInputs()).lightning, restored.lightning);

    state.noteStopRaining(Update::Timeline);
    state.applyStartGame(false, true, true, 0.4f, 0.2f);
    state.advanceRecordedTime();
    EXPECT_FLOAT_EQ(state.evaluate(activeInputs()).rain, 0.4f);
    EXPECT_FLOAT_EQ(state.evaluate(activeInputs()).lightning, 0.2f);
    state.reset();
    state.advanceRecordedTime();
    EXPECT_FALSE(state.needsPrecipitation());
    EXPECT_FLOAT_EQ(state.evaluate(activeInputs()).lightning, 0.0f);
}

TEST(ReplayEnvironmentStateTest, WeatherModesWriteRainLightningFogAndPrime) {
    ReplayEnvironmentState state;
    state.setRecordedTime(1000);
    state.noteStartRaining(32768);
    state.noteStartThunderstorm(16384);

    auto const recorded = state.evaluate(activeInputs());
    EXPECT_TRUE(recorded.writeWeather);
    EXPECT_FLOAT_EQ(recorded.rain, 32768.0f / 65535.0f);
    EXPECT_FLOAT_EQ(recorded.lightning, 16384.0f / 65535.0f);
    EXPECT_TRUE(recorded.writeFog);
    EXPECT_FLOAT_EQ(recorded.fog, 32768.0f / 65535.0f);
    EXPECT_TRUE(recorded.primeWeatherRenderer);
    EXPECT_EQ(static_cast<int>(recorded.weatherOverride), static_cast<int>(ReplayWeatherMode::Recorded));
    EXPECT_TRUE(state.needsPrecipitation());
    state.commitApply(recorded);

    // Unchanged recorded rain does not rewrite fog or re-prime.
    auto const recordedAgain = state.evaluate(activeInputs());
    EXPECT_TRUE(recordedAgain.writeWeather);
    EXPECT_FALSE(recordedAgain.writeFog);
    EXPECT_FALSE(recordedAgain.primeWeatherRenderer);

    state.setWeatherOverride(ReplayWeatherMode::Clear);
    auto const clear = state.evaluate(activeInputs());
    EXPECT_FLOAT_EQ(clear.rain, 0.0f);
    EXPECT_FLOAT_EQ(clear.lightning, 0.0f);
    EXPECT_TRUE(clear.writeFog);
    EXPECT_FLOAT_EQ(clear.fog, 0.0f);
    EXPECT_FALSE(clear.primeWeatherRenderer);
    EXPECT_FALSE(state.needsPrecipitation());
    state.commitApply(clear);

    state.setWeatherOverride(ReplayWeatherMode::Overcast);
    auto const overcast = state.evaluate(activeInputs());
    EXPECT_FLOAT_EQ(overcast.rain, 1.0f);
    EXPECT_FLOAT_EQ(overcast.lightning, 0.0f);
    EXPECT_TRUE(overcast.writeFog);
    EXPECT_FLOAT_EQ(overcast.fog, 1.0f);
    EXPECT_FALSE(overcast.primeWeatherRenderer);
    EXPECT_FALSE(state.needsPrecipitation());

    state.setWeatherOverride(ReplayWeatherMode::Rain);
    EXPECT_TRUE(state.needsPrecipitation());
    auto const rain = state.evaluate(activeInputs());
    EXPECT_FLOAT_EQ(rain.rain, 1.0f);
    EXPECT_FLOAT_EQ(rain.lightning, 0.0f);
    EXPECT_FLOAT_EQ(rain.fog, 1.0f);
    EXPECT_FALSE(rain.primeWeatherRenderer);

    state.setWeatherOverride(ReplayWeatherMode::Snow);
    EXPECT_TRUE(state.needsPrecipitation());
    auto const snow = state.evaluate(activeInputs());
    EXPECT_FLOAT_EQ(snow.rain, 1.0f);
    EXPECT_FLOAT_EQ(snow.lightning, 0.0f);
    EXPECT_FLOAT_EQ(snow.fog, 1.0f);

    state.setWeatherOverride(ReplayWeatherMode::Thunder);
    EXPECT_TRUE(state.needsPrecipitation());
    auto const thunder = state.evaluate(activeInputs());
    EXPECT_FLOAT_EQ(thunder.rain, 1.0f);
    EXPECT_FLOAT_EQ(thunder.lightning, 1.0f);
    EXPECT_TRUE(thunder.writeFog);
    EXPECT_FLOAT_EQ(thunder.fog, 1.0f);
    EXPECT_FALSE(thunder.primeWeatherRenderer);
    EXPECT_EQ(static_cast<int>(thunder.weatherOverride), static_cast<int>(ReplayWeatherMode::Thunder));

    // Returning to Recorded with rain still above zero rewrites fog and primes.
    state.setWeatherOverride(ReplayWeatherMode::Recorded);
    auto const back = state.evaluate(activeInputs());
    EXPECT_FLOAT_EQ(back.rain, 32768.0f / 65535.0f);
    EXPECT_FLOAT_EQ(back.lightning, 16384.0f / 65535.0f);
    EXPECT_TRUE(back.writeFog);
    EXPECT_FLOAT_EQ(back.fog, 32768.0f / 65535.0f);
    EXPECT_TRUE(back.primeWeatherRenderer);
    EXPECT_TRUE(state.needsPrecipitation());

    // Dry recorded weather does not prime.
    ReplayEnvironmentState dry;
    dry.setRecordedTime(1);
    auto const dryCmd = dry.evaluate(activeInputs());
    EXPECT_TRUE(dryCmd.writeWeather);
    EXPECT_FLOAT_EQ(dryCmd.rain, 0.0f);
    EXPECT_TRUE(dryCmd.writeFog);
    EXPECT_FLOAT_EQ(dryCmd.fog, 0.0f);
    EXPECT_FALSE(dryCmd.primeWeatherRenderer);
    EXPECT_FALSE(dry.needsPrecipitation());
}

TEST(ReplayEnvironmentStateTest, DroppedEvaluatePreservesFogSentinel) {
    ReplayEnvironmentState state;
    state.setRecordedTime(500);
    state.noteStartRaining(65535);

    EnvironmentCommand const first = state.evaluate(activeInputs());
    EXPECT_TRUE(first.writeFog);
    EXPECT_FLOAT_EQ(first.fog, 1.0f);
    EXPECT_TRUE(first.primeWeatherRenderer);

    // Dropping the command must leave the sentinel untouched, so the next evaluate still writes fog.
    EnvironmentCommand const second = state.evaluate(activeInputs());
    EXPECT_TRUE(second.writeFog);
    EXPECT_FLOAT_EQ(second.fog, 1.0f);
    EXPECT_TRUE(second.primeWeatherRenderer);

    state.commitApply(second);
    EnvironmentCommand const third = state.evaluate(activeInputs());
    EXPECT_FALSE(third.writeFog);
    EXPECT_FALSE(third.primeWeatherRenderer);

    // A later recorded-rain change reopens the fog write without committing the previous mode.
    state.noteStopRaining();
    EnvironmentCommand const stopped = state.evaluate(activeInputs());
    EXPECT_TRUE(stopped.writeFog);
    EXPECT_FLOAT_EQ(stopped.fog, 0.0f);
    EXPECT_FALSE(stopped.primeWeatherRenderer);

    EnvironmentCommand const stillStopped = state.evaluate(activeInputs());
    EXPECT_TRUE(stillStopped.writeFog);
    state.commitApply(stillStopped);
    EXPECT_FALSE(state.evaluate(activeInputs()).writeFog);
}

TEST(ReplayEnvironmentStateTest, TimeOverrideFloorsAndDaylightRunningFollowsPauseSeekAndPartial) {
    ReplayEnvironmentState state;
    state.applyStartGame(false, true, true, 0.0f, 0.0f);
    state.setRecordedTime(1000);

    EnvironmentApplyInputs playing = activeInputs();
    playing.currentLevelTime       = 0;
    playing.paused                 = false;
    playing.seekTargetTick         = -1;
    playing.entityPartialTick      = 0.4f;

    EnvironmentCommand const running = state.evaluate(playing);
    EXPECT_TRUE(running.applyLevelTime);
    EXPECT_EQ(running.levelTime, 1000);
    EXPECT_TRUE(running.publishTimeState);
    EXPECT_EQ(running.recordedTimeTicks, 1000);
    EXPECT_TRUE(running.daylightRunning);
    EXPECT_FLOAT_EQ(running.partialTick, 0.4f);
    EXPECT_TRUE(running.publishTimeOverride);
    EXPECT_FALSE(running.timeOverride.has_value());

    // Matching level time skips the write.
    playing.currentLevelTime = 1000;
    EXPECT_FALSE(state.evaluate(playing).applyLevelTime);

    // Pause stops daylight and zeros the partial even when an entity sample exists.
    playing.paused                  = true;
    EnvironmentCommand const paused = state.evaluate(playing);
    EXPECT_FALSE(paused.daylightRunning);
    EXPECT_FLOAT_EQ(paused.partialTick, 0.0f);

    // Seek stops daylight the same way.
    playing.paused                   = false;
    playing.seekTargetTick           = 40;
    EnvironmentCommand const seeking = state.evaluate(playing);
    EXPECT_FALSE(seeking.daylightRunning);
    EXPECT_FLOAT_EQ(seeking.partialTick, 0.0f);

    // An explicit partial override runs daylight during pause, but not during a seek.
    playing.partialTickOverridePresent           = true;
    playing.partialTickOverride                  = 0.75f;
    playing.paused                               = true;
    playing.seekTargetTick                       = -1;
    EnvironmentCommand const overrideWhilePaused = state.evaluate(playing);
    EXPECT_TRUE(overrideWhilePaused.daylightRunning);
    EXPECT_FLOAT_EQ(overrideWhilePaused.partialTick, 0.75f);

    playing.seekTargetTick                        = 10;
    EnvironmentCommand const overrideWhileSeeking = state.evaluate(playing);
    EXPECT_FALSE(overrideWhileSeeking.daylightRunning);
    EXPECT_FLOAT_EQ(overrideWhileSeeking.partialTick, 0.0f);

    // A locked daylight cycle never runs, even with a partial override.
    EXPECT_TRUE(state.noteDaylightCycleRule(false, false, false, false));
    playing.seekTargetTick            = -1;
    EnvironmentCommand const cycleOff = state.evaluate(playing);
    EXPECT_FALSE(cycleOff.daylightRunning);
    EXPECT_FLOAT_EQ(cycleOff.partialTick, 0.0f);

    // Time override floors toward -inf and wins over the recorded tick for the level write.
    state.setTimeOfDayOverride(12345.9);
    EnvironmentApplyInputs overridden = activeInputs();
    overridden.currentLevelTime       = 0;
    EnvironmentCommand const floored  = state.evaluate(overridden);
    EXPECT_TRUE(floored.applyLevelTime);
    EXPECT_EQ(floored.levelTime, 12345);
    EXPECT_TRUE(floored.publishTimeOverride);
    ASSERT_TRUE(floored.timeOverride.has_value());
    EXPECT_DOUBLE_EQ(*floored.timeOverride, 12345.9);
    EXPECT_EQ(floored.recordedTimeTicks, 1000);

    state.setTimeOfDayOverride(-1.2);
    EnvironmentCommand const negativeFloor = state.evaluate(overridden);
    EXPECT_EQ(negativeFloor.levelTime, -2);

    state.setTimeOfDayOverride(std::nullopt);
    EXPECT_FALSE(state.timeOfDayOverride().has_value());
    EnvironmentCommand const cleared = state.evaluate(overridden);
    EXPECT_EQ(cleared.levelTime, 1000);
    EXPECT_FALSE(cleared.timeOverride.has_value());

    // No recorded time and no override publishes nothing for the level clock.
    ReplayEnvironmentState   empty;
    EnvironmentCommand const noTime = empty.evaluate(activeInputs());
    EXPECT_FALSE(noTime.applyLevelTime);
    EXPECT_FALSE(noTime.publishTimeState);
    EXPECT_TRUE(noTime.publishTimeOverride);
    EXPECT_TRUE(noTime.publishWeatherOverride);
    EXPECT_TRUE(noTime.writeWeather);

    // A player without a weather component still publishes time but does not write weather.
    EnvironmentApplyInputs noWeather  = activeInputs();
    noWeather.hasWeather              = false;
    EnvironmentCommand const timeOnly = state.evaluate(noWeather);
    EXPECT_TRUE(timeOnly.publishTimeState);
    EXPECT_FALSE(timeOnly.writeWeather);
    EXPECT_FALSE(timeOnly.writeFog);

    state.reset();
    EXPECT_FALSE(state.recordedTime().has_value());
    EXPECT_TRUE(state.doDaylightCycle());
    EXPECT_TRUE(state.initialDoDaylightCycle());
    EXPECT_FALSE(state.startGameDaylightLocked());
    EXPECT_FLOAT_EQ(state.recordedRain(), 0.0f);
    EXPECT_EQ(static_cast<int>(state.weatherOverride()), static_cast<int>(ReplayWeatherMode::Recorded));
}

TEST(ReplayEnvironmentStateTest, AdvanceRecordedTimeFollowsDaylightAndRestoreKeepsWeather) {
    ReplayEnvironmentState state;

    // No recorded time yet: advancing is a no-op.
    state.advanceRecordedTime();
    EXPECT_FALSE(state.recordedTime().has_value());

    // Clearing drops only the recorded tick.
    state.setRecordedTime(40);
    state.clearRecordedTime();
    EXPECT_FALSE(state.recordedTime().has_value());
    EXPECT_TRUE(state.doDaylightCycle());

    state.setRecordedTime(1000);
    state.advanceRecordedTime();
    ASSERT_TRUE(state.recordedTime().has_value());
    EXPECT_EQ(*state.recordedTime(), 1001);

    // Daylight off stops the clock without clearing the recorded tick.
    EXPECT_TRUE(state.noteDaylightCycleRule(false, false, false, false));
    state.advanceRecordedTime();
    EXPECT_EQ(*state.recordedTime(), 1001);

    EXPECT_TRUE(state.noteDaylightCycleRule(true, false, false, false));
    state.advanceRecordedTime();
    EXPECT_EQ(*state.recordedTime(), 1002);

    // A snapshot restores the StartGame daylight rule and leaves rain, lightning and time alone.
    state.applyStartGame(true, true, false, 0.4f, 0.2f);
    EXPECT_FALSE(state.doDaylightCycle());
    EXPECT_TRUE(state.noteDaylightCycleRule(true, false, false, true));
    EXPECT_TRUE(state.doDaylightCycle());
    state.noteStartRaining(65535);
    state.setRecordedTime(50);

    state.restoreInitialDaylightCycle();
    EXPECT_FALSE(state.doDaylightCycle());
    EXPECT_FALSE(state.initialDoDaylightCycle());
    EXPECT_FLOAT_EQ(state.recordedRain(), 1.0f);
    EXPECT_FLOAT_EQ(state.recordedLightning(), 0.2f);
    ASSERT_TRUE(state.recordedTime().has_value());
    EXPECT_EQ(*state.recordedTime(), 50);
    EXPECT_FALSE(state.doWeatherCycle());
}

TEST(ReplayEnvironmentStateTest, EffectiveWeatherModePriorityAndFogOverride) {
    using Mode = ReplayWeatherMode;
    EnvironmentPresentationInput in{.rainLevel = 0.5f, .lightningLevel = 0.1f};
    auto const recorded = evaluateEnvironmentPresentation(in);
    EXPECT_EQ(recorded.effectiveWeather, Mode::Recorded);
    EXPECT_FALSE(recorded.overrideFog);

    in.lockWeather   = true;
    auto const storm = evaluateEnvironmentPresentation(in);
    EXPECT_EQ(storm.effectiveWeather, Mode::Thunder);
    EXPECT_TRUE(storm.overrideFog);
    in.lightningLevel = 0.0f;
    EXPECT_EQ(evaluateEnvironmentPresentation(in).effectiveWeather, Mode::Rain);
    in.rainLevel = 0.0f;
    EXPECT_EQ(evaluateEnvironmentPresentation(in).effectiveWeather, Mode::Clear);
    in.lightningLevel = 0.1f;
    EXPECT_EQ(evaluateEnvironmentPresentation(in).effectiveWeather, Mode::Thunder);

    for (auto mode : {Mode::Clear, Mode::Overcast, Mode::Rain, Mode::Snow, Mode::Thunder}) {
        in.weatherMode    = mode;
        in.lightningLevel = mode == Mode::Thunder ? 0.0f : 0.1f;
        for (bool locked : {false, true}) {
            in.lockWeather  = locked;
            auto const plan = evaluateEnvironmentPresentation(in);
            EXPECT_EQ(plan.effectiveWeather, mode);
            EXPECT_TRUE(plan.overrideFog);
        }
    }
}

TEST(ReplayEnvironmentStateTest, EnvironmentFieldOwnershipAndValidation) {
    using Input = EnvironmentPresentationInput;
    constexpr Input clock{.timeOfDay = 0, .stopDaylightCycle = true};
    constexpr Input weather{.hasSolidSky = true, .lockWeather = true};
    for (auto const& owned : {
             computeEnvironmentFieldOwnership(clock, weather),
             computeEnvironmentFieldOwnership(weather, clock),
         }) {
        EXPECT_TRUE(owned.time);
        EXPECT_TRUE(owned.daylightCycle);
        EXPECT_TRUE(owned.rain);
        EXPECT_TRUE(owned.lightning);
        EXPECT_TRUE(owned.fog);
        EXPECT_TRUE(owned.weatherOverride);
    }
    auto const stopped = computeEnvironmentFieldOwnership({}, {.stopDaylightCycle = true});
    EXPECT_TRUE(stopped.daylightCycle);
    EXPECT_FALSE(stopped.time);
    auto const locked = computeEnvironmentFieldOwnership({.lockWeather = true}, {});
    EXPECT_TRUE(locked.rain);
    EXPECT_TRUE(locked.lightning);
    EXPECT_TRUE(locked.weatherOverride);
    EXPECT_FALSE(locked.fog);
    auto const levels = computeEnvironmentFieldOwnership({.rainLevel = 0.0f}, {.lightningLevel = 0.0f});
    EXPECT_TRUE(levels.rain);
    EXPECT_TRUE(levels.lightning);
    EXPECT_FALSE(levels.time);
    EXPECT_FALSE(levels.daylightCycle);
    EXPECT_FALSE(levels.fog);
    EXPECT_FALSE(levels.weatherOverride);
    auto const fog = computeEnvironmentFieldOwnership({.disableFog = true}, {});
    EXPECT_TRUE(fog.fog);
    EXPECT_FALSE(fog.rain);
    EXPECT_FALSE(fog.lightning);
    EXPECT_FALSE(fog.weatherOverride);
    EXPECT_TRUE(computeEnvironmentFieldOwnership({}, {.disableFog = true}).fog);
    EXPECT_TRUE(computeEnvironmentFieldOwnership({}, {.weatherMode = ReplayWeatherMode::Snow}).weatherOverride);

    using Limits = std::numeric_limits<float>;
    auto const checkRanges = [](float value, bool valid) {
        EXPECT_EQ(validateEnvironmentUnitRanges({.rainLevel = value}), valid);
        EXPECT_EQ(validateEnvironmentUnitRanges({.lightningLevel = value}), valid);
        EXPECT_EQ(validateEnvironmentUnitRanges({.partialTickOverride = value}), valid);
        EXPECT_EQ(validateEnvironmentUnitRanges({.hasSolidSky = true, .skyR = value}), valid);
        EXPECT_EQ(validateEnvironmentUnitRanges({.hasSolidSky = true, .skyG = value}), valid);
        EXPECT_EQ(validateEnvironmentUnitRanges({.hasSolidSky = true, .skyB = value}), valid);
    };
    for (float value : {0.0f, 0.5f, 1.0f}) checkRanges(value, true);
    for (float value : {-0.1f, 1.1f, Limits::quiet_NaN(), Limits::infinity()}) checkRanges(value, false);
    EXPECT_EQ(packSolidSkyRgb(0.0f, 0.5f, 1.0f), 0x0080FFu);
    EXPECT_EQ(packSolidSkyRgb(1.1f, -0.1f, 0.5f), 0xFF0080u);
}

TEST(ReplayEnvironmentStateTest, ResolveWeatherOverrideMapsAllModes) {
    constexpr auto recorded = resolveWeatherOverride(ReplayWeatherMode::Recorded);
    EXPECT_FALSE(recorded.has_value());

    constexpr auto clear = resolveWeatherOverride(ReplayWeatherMode::Clear);
    ASSERT_TRUE(clear.has_value());
    EXPECT_FLOAT_EQ(clear->rain, 0.0f);
    EXPECT_FLOAT_EQ(clear->lightning, 0.0f);
    EXPECT_FLOAT_EQ(clear->fog, 0.0f);
    EXPECT_FALSE(clear->isRaining);
    EXPECT_FALSE(clear->isLightning);
    EXPECT_TRUE(clear->rainSuppressed);
    EXPECT_FALSE(clear->forceSnow.has_value());

    constexpr auto overcast = resolveWeatherOverride(ReplayWeatherMode::Overcast);
    ASSERT_TRUE(overcast.has_value());
    EXPECT_FLOAT_EQ(overcast->rain, 1.0f);
    EXPECT_FLOAT_EQ(overcast->lightning, 0.0f);
    EXPECT_FLOAT_EQ(overcast->fog, 1.0f);
    EXPECT_TRUE(overcast->isRaining);
    EXPECT_FALSE(overcast->isLightning);
    EXPECT_TRUE(overcast->rainSuppressed);
    EXPECT_FALSE(overcast->forceSnow.has_value());

    constexpr auto rain = resolveWeatherOverride(ReplayWeatherMode::Rain);
    ASSERT_TRUE(rain.has_value());
    EXPECT_FLOAT_EQ(rain->rain, 1.0f);
    EXPECT_FLOAT_EQ(rain->lightning, 0.0f);
    EXPECT_FLOAT_EQ(rain->fog, 1.0f);
    EXPECT_TRUE(rain->isRaining);
    EXPECT_FALSE(rain->isLightning);
    EXPECT_FALSE(rain->rainSuppressed);
    ASSERT_TRUE(rain->forceSnow.has_value());
    EXPECT_FALSE(*rain->forceSnow);

    constexpr auto snow = resolveWeatherOverride(ReplayWeatherMode::Snow);
    ASSERT_TRUE(snow.has_value());
    EXPECT_FLOAT_EQ(snow->rain, 1.0f);
    EXPECT_FLOAT_EQ(snow->lightning, 0.0f);
    EXPECT_FLOAT_EQ(snow->fog, 1.0f);
    EXPECT_TRUE(snow->isRaining);
    EXPECT_FALSE(snow->isLightning);
    EXPECT_TRUE(snow->rainSuppressed);
    ASSERT_TRUE(snow->forceSnow.has_value());
    EXPECT_TRUE(*snow->forceSnow);

    constexpr auto thunder = resolveWeatherOverride(ReplayWeatherMode::Thunder);
    ASSERT_TRUE(thunder.has_value());
    EXPECT_FLOAT_EQ(thunder->rain, 1.0f);
    EXPECT_FLOAT_EQ(thunder->lightning, 1.0f);
    EXPECT_FLOAT_EQ(thunder->fog, 1.0f);
    EXPECT_TRUE(thunder->isRaining);
    EXPECT_TRUE(thunder->isLightning);
    EXPECT_FALSE(thunder->rainSuppressed);
    ASSERT_TRUE(thunder->forceSnow.has_value());
    EXPECT_FALSE(*thunder->forceSnow);
}

} // namespace
} // namespace playback::core::replay
