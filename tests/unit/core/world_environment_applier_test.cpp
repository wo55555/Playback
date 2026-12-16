#include "playback/core/replay/WorldEnvironmentApplier.h"

#include "testing/test_framework.h"
#include "unit/fakes/fake_world_environment.h"

namespace playback::core::replay {
namespace {

using playback::testing::fakes::FakeWorldEnvironment;

core::replay::EnvironmentSample liveSample() {
    EnvironmentSample sample;
    sample.sessionActive = true;
    sample.hasPlayer     = true;
    sample.hasWeather    = true;
    return sample;
}

TEST(WorldEnvironmentApplierTest, PcWritesTimeOnlyWhenItDiffersFromTheRead) {
    FakeWorldEnvironment sink;
    sink.scriptedLevelTime = 0;
    WorldEnvironmentApplier controller{sink};
    controller.state().setRecordedTime(1000);

    controller.enforce(liveSample());
    EXPECT_EQ(sink.appliedLevelTimes.size(), 1u);
    EXPECT_EQ(sink.appliedLevelTimes[0], 1000);

    sink.scriptedLevelTime = 1000;
    controller.enforce(liveSample());
    EXPECT_EQ(sink.appliedLevelTimes.size(), 1u);
}

TEST(WorldEnvironmentApplierTest, PcUnchangedRecordedRainWritesWeatherWithFogFlagFalse) {
    FakeWorldEnvironment sink;
    sink.scriptedLevelTime = 1000;
    WorldEnvironmentApplier controller{sink};
    controller.state().setRecordedTime(1000);
    controller.state().noteStartRaining(65535);

    controller.enforce(liveSample());
    EXPECT_EQ(sink.weatherWrites.size(), 1u);
    EXPECT_TRUE(sink.weatherWrites[0].writeFog);
    EXPECT_FLOAT_EQ(sink.weatherWrites[0].fog, 1.0f);

    controller.enforce(liveSample());
    EXPECT_EQ(sink.weatherWrites.size(), 2u);
    EXPECT_FALSE(sink.weatherWrites[1].writeFog);
    EXPECT_FLOAT_EQ(sink.weatherWrites[1].rain, 1.0f);
    EXPECT_FLOAT_EQ(sink.weatherWrites[1].fog, 1.0f);
}

TEST(WorldEnvironmentApplierTest, PcPublishesTimeAndWeatherOnEveryEnforce) {
    FakeWorldEnvironment sink;
    sink.scriptedLevelTime = 1000;
    WorldEnvironmentApplier controller{sink};
    controller.state().setRecordedTime(1000);
    controller.setTimeOfDayOverride(1500.0);
    controller.setWeatherOverride(ReplayWeatherMode::Clear);

    controller.enforce(liveSample());
    controller.enforce(liveSample());

    EXPECT_EQ(sink.timeStates.size(), 2u);
    EXPECT_EQ(sink.timeOverrides.size(), 2u);
    EXPECT_EQ(sink.weatherOverrides.size(), 2u);
    EXPECT_EQ(sink.timeStates[1].recordedTicks, 1000);
    EXPECT_TRUE(sink.timeOverrides[1].has_value());
    EXPECT_DOUBLE_EQ(*sink.timeOverrides[1], 1500.0);
    EXPECT_EQ(sink.weatherOverrides[1], ReplayWeatherMode::Clear);
}

TEST(WorldEnvironmentApplierTest, PcNotesPrimeOnRecordedRainAboveZeroOnly) {
    FakeWorldEnvironment sink;
    sink.scriptedLevelTime = 1000;
    WorldEnvironmentApplier controller{sink};
    controller.state().setRecordedTime(1000);
    controller.state().noteStartRaining(32768);

    controller.enforce(liveSample());
    EXPECT_EQ(sink.primeNotes, 1);

    // Committed recorded rain no longer primes, and neither do override modes (state sets the
    // prime bit only for recorded rain above zero).
    controller.enforce(liveSample());
    EXPECT_EQ(sink.primeNotes, 1);

    controller.setWeatherOverride(ReplayWeatherMode::Rain);
    controller.enforce(liveSample());
    controller.setWeatherOverride(ReplayWeatherMode::Snow);
    controller.enforce(liveSample());
    controller.setWeatherOverride(ReplayWeatherMode::Thunder);
    controller.enforce(liveSample());
    controller.setWeatherOverride(ReplayWeatherMode::Clear);
    controller.enforce(liveSample());
    EXPECT_EQ(sink.primeNotes, 1);

    // Back to recorded rain still above zero rewrites fog and primes again.
    controller.setWeatherOverride(ReplayWeatherMode::Recorded);
    controller.enforce(liveSample());
    EXPECT_EQ(sink.primeNotes, 2);

    controller.state().noteStopRaining();
    controller.enforce(liveSample());
    EXPECT_EQ(sink.primeNotes, 2);
}

TEST(WorldEnvironmentApplierTest, PcBulkSeekAppliesLevelTimeOnceAfterTheSeekEnds) {
    FakeWorldEnvironment sink;
    sink.scriptedLevelTime = 0;
    WorldEnvironmentApplier controller{sink};
    controller.state().setRecordedTime(1000);

    controller.state().advanceRecordedTime();
    controller.state().advanceRecordedTime();
    controller.state().advanceRecordedTime();
    controller.enforce(liveSample());

    EXPECT_EQ(sink.appliedLevelTimes.size(), 1u);
    EXPECT_EQ(sink.appliedLevelTimes[0], 1003);
}

TEST(WorldEnvironmentApplierTest, AndroidSecondIdenticalEnforceDoesNotReapply) {
    FakeWorldEnvironment    sink;
    WorldEnvironmentApplier controller{sink};
    controller.state().setRecordedTime(1000);
    controller.state().noteStartRaining(65535);

    controller.enforce(liveSample());
    EXPECT_EQ(sink.appliedLevelTimes.size(), 1u);
    EXPECT_EQ(sink.appliedLevelTimes[0], 1000);
    EXPECT_EQ(sink.weatherWrites.size(), 1u);
    EXPECT_EQ(sink.daylightStopped.size(), 1u);
    EXPECT_FALSE(sink.daylightStopped[0]);

    controller.enforce(liveSample());
    EXPECT_EQ(sink.appliedLevelTimes.size(), 1u);
    EXPECT_EQ(sink.weatherWrites.size(), 1u);
    EXPECT_EQ(sink.daylightStopped.size(), 1u);
}

TEST(WorldEnvironmentApplierTest, FailedAsyncWritesRetryUntilConfirmed) {
    FakeWorldEnvironment    sink;
    WorldEnvironmentApplier controller{sink};
    controller.state().setRecordedTime(1000);
    controller.state().noteStartRaining(65535);
    sink.asyncResult = false;
    controller.enforce(liveSample());
    sink.asyncResult = true;
    controller.enforce(liveSample());
    controller.enforce(liveSample());

    EXPECT_EQ(sink.appliedLevelTimes, (std::vector<int>{1000, 1000}));
    EXPECT_EQ(sink.daylightStopped, (std::vector<bool>{false, false}));
    ASSERT_EQ(sink.weatherWrites.size(), 2u);
    EXPECT_TRUE(sink.weatherWrites.back().writeFog);
    EXPECT_FLOAT_EQ(sink.weatherWrites.back().rain, 1.0f);
}

TEST(WorldEnvironmentApplierTest, PreviousWorldWeatherCompletionCannotCommitRecordedRain) {
    FakeWorldEnvironment    sink;
    WorldEnvironmentApplier controller{sink};
    controller.state().noteStartRaining(65535);
    sink.deferWeather = true;
    controller.enforce(liveSample());
    ASSERT_TRUE(sink.pendingWeather);
    controller.advanceWorldGeneration();
    sink.pendingWeather(true);
    sink.deferWeather = false;
    controller.enforce(liveSample());
    ASSERT_EQ(sink.weatherWrites.size(), 2u);
    EXPECT_TRUE(sink.weatherWrites.back().writeFog);
    EXPECT_FLOAT_EQ(sink.weatherWrites.back().fog, 1.0f);
}

TEST(WorldEnvironmentApplierTest, InvalidatingTimeOrWeatherReappliesOnlyThatValue) {
    FakeWorldEnvironment    sink;
    WorldEnvironmentApplier controller{sink};
    controller.state().setRecordedTime(1000);
    controller.state().noteStartRaining(65535);
    controller.enforce(liveSample());
    controller.invalidateAppliedTime();
    controller.enforce(liveSample());
    EXPECT_EQ(sink.appliedLevelTimes, (std::vector<int>{1000, 1000}));
    EXPECT_EQ(sink.weatherWrites.size(), 1u);
    controller.invalidateAppliedWeather();
    controller.enforce(liveSample());
    EXPECT_EQ(sink.appliedLevelTimes.size(), 2u);
    ASSERT_EQ(sink.weatherWrites.size(), 2u);
    EXPECT_FLOAT_EQ(sink.weatherWrites.back().rain, 1.0f);
}

TEST(WorldEnvironmentApplierTest, AndroidFogEqualsRainWhenWriteFogIsFalse) {
    FakeWorldEnvironment    sink;
    WorldEnvironmentApplier controller{sink};
    controller.state().setRecordedTime(1000);
    controller.state().noteStartRaining(65535);

    controller.enforce(liveSample());
    EXPECT_EQ(sink.weatherWrites.size(), 1u);
    EXPECT_TRUE(sink.weatherWrites[0].writeFog);
    EXPECT_FLOAT_EQ(sink.weatherWrites[0].rain, 1.0f);
    EXPECT_FLOAT_EQ(sink.weatherWrites[0].fog, 1.0f);

    // Lightning does not reopen the fog sentinel, but it does change the pinned triple, so the
    // rewrite carries writeFog=false and the fog stand-in equals the unchanged rain.
    controller.state().noteStartThunderstorm(65535);
    controller.enforce(liveSample());
    EXPECT_EQ(sink.weatherWrites.size(), 2u);
    EXPECT_FALSE(sink.weatherWrites[1].writeFog);
    EXPECT_FLOAT_EQ(sink.weatherWrites[1].lightning, 1.0f);
    EXPECT_FLOAT_EQ(sink.weatherWrites[1].fog, sink.weatherWrites[1].rain);
    EXPECT_FLOAT_EQ(sink.weatherWrites[1].rain, 1.0f);
}

TEST(WorldEnvironmentApplierTest, InactiveSessionWritesNothingAndDoesNotCommit) {
    FakeWorldEnvironment    sink;
    WorldEnvironmentApplier controller{sink};
    controller.state().setRecordedTime(1000);
    controller.state().noteStartRaining(65535);

    EnvironmentSample inactive;
    inactive.sessionActive = false;
    inactive.hasPlayer     = true;
    inactive.hasWeather    = true;
    controller.enforce(inactive);

    EXPECT_TRUE(sink.appliedLevelTimes.empty());
    EXPECT_TRUE(sink.weatherWrites.empty());
    EXPECT_TRUE(sink.timeStates.empty());
    EXPECT_TRUE(sink.daylightStopped.empty());

    controller.enforce(liveSample());
    EXPECT_EQ(sink.appliedLevelTimes.size(), 1u);
    EXPECT_EQ(sink.weatherWrites.size(), 1u);
    EXPECT_TRUE(sink.weatherWrites[0].writeFog);
}

class PcBeforeFirstSetTimeSink final : public ports::IWorldEnvironment {
public:
    std::vector<playback::testing::fakes::RecordedWeatherWrite> weatherWrites;

    [[nodiscard]] std::optional<int> readLevelTime() const override { return std::nullopt; }

    [[nodiscard]] bool alwaysApplyWeatherAndDaylight() const noexcept override { return true; }

    void applyLevelTime(int) override {}
    void applyLevelTimeAsync(int ticks, ApplyCallback complete, ports::WorldWriteGuard const& = {}) override {
        applyLevelTime(ticks);
        if (complete) complete(true);
    }
    void writeWeatherAsync(
        float         rain,
        float         lightning,
        bool          writeFog,
        float         fog,
        ApplyCallback complete,
        ports::WorldWriteGuard const& = {}
    ) override {
        writeWeather(rain, lightning, writeFog, fog);
        if (complete) complete(true);
    }
    void setDaylightCycleStopped(bool) override {}
    void
    setDaylightCycleStoppedAsync(bool stopped, ApplyCallback complete, ports::WorldWriteGuard const& = {}) override {
        setDaylightCycleStopped(stopped);
        if (complete) complete(true);
    }
    void publishTimeState(int, bool, float) override {}
    void publishTimeOverride(std::optional<double>) override {}
    void publishWeatherOverride(ReplayWeatherMode) override {}
    void notePrimeWeatherRenderer() override {}

    void writeWeather(float rain, float lightning, bool writeFog, float fog) override {
        weatherWrites.push_back({rain, lightning, writeFog, fog});
    }
};

TEST(WorldEnvironmentApplierTest, PcRewritesWeatherEveryTickBeforeFirstSetTime) {
    PcBeforeFirstSetTimeSink sink;
    WorldEnvironmentApplier  controller{sink};
    controller.setWeatherOverride(ReplayWeatherMode::Rain);

    controller.enforce(liveSample());
    controller.enforce(liveSample());
    controller.enforce(liveSample());

    ASSERT_EQ(sink.weatherWrites.size(), 3u);
    for (auto const& write : sink.weatherWrites) {
        EXPECT_FLOAT_EQ(write.rain, 1.0f);
        EXPECT_FLOAT_EQ(write.lightning, 0.0f);
        EXPECT_TRUE(write.writeFog);
        EXPECT_FLOAT_EQ(write.fog, 1.0f);
    }
}

TEST(WorldEnvironmentApplierTest, WorldWriteGuardCarriesIdentityAndIgnoresStaleCompletions) {
    FakeWorldEnvironment sink;
    sink.deferTime     = true;
    sink.deferDaylight = true;
    sink.deferWeather  = true;
    WorldEnvironmentApplier controller{sink};
    controller.advanceWorldGeneration();
    controller.state().setRecordedTime(1000);
    controller.state().noteStartRaining(65535);

    auto sample              = liveSample();
    sample.worldGeneration   = controller.worldGeneration();
    sample.worldSessionId    = 42;
    sample.expectedLevelId   = "lvl-1";
    sample.expectedWorldName = "World One";

    controller.enforce(sample);
    ASSERT_TRUE(sink.lastTimeWriteGuard.has_value());
    ASSERT_TRUE(sink.lastDaylightWriteGuard.has_value());
    ASSERT_TRUE(sink.lastWeatherWriteGuard.has_value());
    for (auto const& guard : {*sink.lastTimeWriteGuard, *sink.lastDaylightWriteGuard, *sink.lastWeatherWriteGuard}) {
        EXPECT_EQ(guard.worldGeneration, 1u);
        EXPECT_EQ(guard.expectedWorldSessionId, 42u);
        EXPECT_EQ(guard.expectedLevelId, "lvl-1");
        EXPECT_EQ(guard.expectedWorldName, "World One");
    }

    auto staleTime     = std::move(sink.pendingTime);
    auto staleDaylight = std::move(sink.pendingDaylight);
    auto staleWeather  = std::move(sink.pendingWeather);
    ASSERT_TRUE(static_cast<bool>(staleTime));
    ASSERT_TRUE(static_cast<bool>(staleDaylight));
    ASSERT_TRUE(static_cast<bool>(staleWeather));

    // Switch world session & generation, then fire the stale callbacks from the old world.
    controller.advanceWorldGeneration();
    sample.worldGeneration   = controller.worldGeneration();
    sample.worldSessionId    = 43;
    sample.expectedLevelId   = "lvl-2";
    sample.expectedWorldName = "World Two";

    staleTime(true);
    staleDaylight(true);
    staleWeather(true);

    sink.deferTime     = false;
    sink.deferDaylight = false;
    sink.deferWeather  = false;
    controller.enforce(sample);

    EXPECT_EQ(sink.appliedLevelTimes.size(), 2u);
    EXPECT_EQ(sink.daylightStopped.size(), 2u);
    EXPECT_EQ(sink.weatherWrites.size(), 2u);
    ASSERT_TRUE(sink.lastWeatherWriteGuard.has_value());
    EXPECT_EQ(sink.lastWeatherWriteGuard->worldGeneration, 2u);
    EXPECT_EQ(sink.lastWeatherWriteGuard->expectedWorldSessionId, 43u);
    EXPECT_EQ(sink.lastWeatherWriteGuard->expectedLevelId, "lvl-2");
    EXPECT_EQ(sink.lastWeatherWriteGuard->expectedWorldName, "World Two");
}

TEST(WorldEnvironmentApplierTest, UnsupportedCapabilitiesAreNotConfirmedAndDimensionIdPreserved) {
    FakeWorldEnvironment    sink;
    WorldEnvironmentApplier controller{sink};
    controller.state().setRecordedTime(1000);
    controller.state().noteStartRaining(65535);

    auto sample                 = liveSample();
    sample.dimensionId          = 1;
    sample.supportsWeatherWrite = false;
    sample.supportsFogWrite     = false;
    sample.supportsDaylightStop = false;

    controller.enforce(sample);
    EXPECT_EQ(sample.dimensionId, std::optional<int32_t>{1});
    EXPECT_EQ(sink.appliedLevelTimes, (std::vector<int>{1000}));
    EXPECT_TRUE(sink.weatherWrites.empty());
    EXPECT_TRUE(sink.daylightStopped.empty());

    // Enabling weather + daylight stop later must write both (neither was falsely confirmed).
    sample.supportsWeatherWrite = true;
    sample.supportsDaylightStop = true;
    controller.enforce(sample);
    EXPECT_EQ(sink.daylightStopped.size(), 1u);
    ASSERT_EQ(sink.weatherWrites.size(), 1u);
    EXPECT_FALSE(sink.weatherWrites[0].writeFog);

    // Enabling fog write later must rewrite weather with writeFog=true (fog was not falsely confirmed).
    sample.supportsFogWrite = true;
    controller.enforce(sample);
    ASSERT_EQ(sink.weatherWrites.size(), 2u);
    EXPECT_TRUE(sink.weatherWrites[1].writeFog);
    EXPECT_FLOAT_EQ(sink.weatherWrites[1].fog, 1.0f);
    EXPECT_EQ(sample.dimensionId, std::optional<int32_t>{1});
}

} // namespace
} // namespace playback::core::replay
