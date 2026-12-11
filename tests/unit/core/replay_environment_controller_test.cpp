#include "playback/core/replay/ReplayEnvironmentController.h"

#include "testing/test_framework.h"
#include "unit/fakes/recording_environment_sink.h"

namespace playback::core::replay {
namespace {

using playback::testing::fakes::RecordingEnvironmentSink;

core::replay::EnvironmentSample liveSample() {
    EnvironmentSample sample;
    sample.sessionActive = true;
    sample.hasPlayer     = true;
    sample.hasWeather    = true;
    return sample;
}

TEST(ReplayEnvironmentControllerTest, PcWritesTimeOnlyWhenItDiffersFromTheRead) {
    RecordingEnvironmentSink sink;
    sink.scriptedLevelTime = 0;
    ReplayEnvironmentController controller{sink};
    controller.state().setRecordedTime(1000);

    controller.enforce(liveSample());
    EXPECT_EQ(sink.appliedLevelTimes.size(), 1u);
    EXPECT_EQ(sink.appliedLevelTimes[0], 1000);

    sink.scriptedLevelTime = 1000;
    controller.enforce(liveSample());
    EXPECT_EQ(sink.appliedLevelTimes.size(), 1u);
}

TEST(ReplayEnvironmentControllerTest, PcUnchangedRecordedRainWritesWeatherWithFogFlagFalse) {
    RecordingEnvironmentSink sink;
    sink.scriptedLevelTime = 1000;
    ReplayEnvironmentController controller{sink};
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

TEST(ReplayEnvironmentControllerTest, PcPublishesTimeAndWeatherOnEveryEnforce) {
    RecordingEnvironmentSink sink;
    sink.scriptedLevelTime = 1000;
    ReplayEnvironmentController controller{sink};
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

TEST(ReplayEnvironmentControllerTest, PcNotesPrimeOnRecordedRainAboveZeroOnly) {
    RecordingEnvironmentSink sink;
    sink.scriptedLevelTime = 1000;
    ReplayEnvironmentController controller{sink};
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

TEST(ReplayEnvironmentControllerTest, PcBulkSeekAppliesLevelTimeOnceAfterTheSeekEnds) {
    RecordingEnvironmentSink sink;
    sink.scriptedLevelTime = 0;
    ReplayEnvironmentController controller{sink};
    controller.state().setRecordedTime(1000);

    controller.state().advanceRecordedTime();
    controller.state().advanceRecordedTime();
    controller.state().advanceRecordedTime();
    controller.enforce(liveSample());

    EXPECT_EQ(sink.appliedLevelTimes.size(), 1u);
    EXPECT_EQ(sink.appliedLevelTimes[0], 1003);
}

TEST(ReplayEnvironmentControllerTest, AndroidSecondIdenticalEnforceDoesNotReapply) {
    RecordingEnvironmentSink    sink;
    ReplayEnvironmentController controller{sink};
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

TEST(ReplayEnvironmentControllerTest, AndroidFogEqualsRainWhenWriteFogIsFalse) {
    RecordingEnvironmentSink    sink;
    ReplayEnvironmentController controller{sink};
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

TEST(ReplayEnvironmentControllerTest, InactiveSessionWritesNothingAndDoesNotCommit) {
    RecordingEnvironmentSink    sink;
    ReplayEnvironmentController controller{sink};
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

} // namespace
} // namespace playback::core::replay
