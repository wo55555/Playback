#include "playback/core/replay/ReplayPlaybackClock.h"

#include <chrono>
#include <cmath>
#include <limits>

#include "testing/test_framework.h"

namespace playback::core::replay {
namespace {

using Clock     = ReplayPlaybackClock;
using TimePoint = Clock::TimePoint;

// Epoch is the unset sentinel, so every real sample starts after it.
TimePoint atMs(int ms) { return TimePoint{} + std::chrono::milliseconds(1000 + ms); }

TEST(ReplayPlaybackClockTest, DefaultsEffectiveSpeedIsOne) {
    Clock clock;
    EXPECT_FLOAT_EQ(clock.effectiveSpeed(), 1.0f);
    EXPECT_FLOAT_EQ(clock.playbackSpeed(), 1.0f);
    EXPECT_FLOAT_EQ(clock.clipSpeedScale(), 1.0f);
    EXPECT_FLOAT_EQ(clock.accumulator(), 0.0f);
}

TEST(ReplayPlaybackClockTest, EffectiveSpeedClampsBaseTimesClipScale) {
    Clock clock;
    EXPECT_TRUE(clock.setPlaybackSpeed(20.0f));
    clock.setClipSpeedScale(32.0f);
    EXPECT_FLOAT_EQ(clock.effectiveSpeed(), 32.0f);

    clock.reset();
    EXPECT_TRUE(clock.setPlaybackSpeed(0.05f));
    clock.setClipSpeedScale(0.01f);
    EXPECT_FLOAT_EQ(clock.effectiveSpeed(), 0.01f);

    clock.reset();
    EXPECT_TRUE(clock.setPlaybackSpeed(2.0f));
    clock.setClipSpeedScale(0.5f);
    EXPECT_FLOAT_EQ(clock.effectiveSpeed(), 1.0f);
}

TEST(ReplayPlaybackClockTest, ClipScaleNonFiniteBecomesOneAndNonPositiveClampsToMin) {
    Clock clock;
    clock.setClipSpeedScale(std::numeric_limits<float>::quiet_NaN());
    EXPECT_FLOAT_EQ(clock.clipSpeedScale(), 1.0f);
    EXPECT_FLOAT_EQ(clock.effectiveSpeed(), 1.0f);

    clock.setClipSpeedScale(std::numeric_limits<float>::infinity());
    EXPECT_FLOAT_EQ(clock.clipSpeedScale(), 1.0f);

    clock.setClipSpeedScale(0.0f);
    EXPECT_FLOAT_EQ(clock.clipSpeedScale(), 0.01f);
    EXPECT_FLOAT_EQ(clock.effectiveSpeed(), 0.01f);

    clock.setClipSpeedScale(-4.0f);
    EXPECT_FLOAT_EQ(clock.clipSpeedScale(), 0.01f);

    clock.setClipSpeedScale(100.0f);
    EXPECT_FLOAT_EQ(clock.clipSpeedScale(), 32.0f);
}

TEST(ReplayPlaybackClockTest, AccumulatorAddsSpeedPerClientTickWithoutDt) {
    Clock clock;
    EXPECT_EQ(clock.accumulateClientTick(), 1);
    EXPECT_FLOAT_EQ(clock.accumulator(), 0.0f);
    EXPECT_EQ(clock.accumulateClientTick(), 1);
}

TEST(ReplayPlaybackClockTest, AccumulatorCarriesFractionAcrossTicks) {
    Clock clock;
    EXPECT_TRUE(clock.setPlaybackSpeed(0.5f));
    EXPECT_EQ(clock.accumulateClientTick(), 0);
    EXPECT_FLOAT_EQ(clock.accumulator(), 0.5f);
    EXPECT_EQ(clock.accumulateClientTick(), 1);
    EXPECT_FLOAT_EQ(clock.accumulator(), 0.0f);
    EXPECT_EQ(clock.accumulateClientTick(), 0);
    EXPECT_EQ(clock.accumulateClientTick(), 1);
}

TEST(ReplayPlaybackClockTest, AccumulatorHighSpeedReturnsMultipleTicks) {
    Clock clock;
    EXPECT_TRUE(clock.setPlaybackSpeed(20.0f));
    EXPECT_EQ(clock.accumulateClientTick(), 20);
    EXPECT_FLOAT_EQ(clock.accumulator(), 0.0f);
}

TEST(ReplayPlaybackClockTest, SpeedChangeResetsAccumulator) {
    Clock clock;
    EXPECT_TRUE(clock.setPlaybackSpeed(0.5f));
    EXPECT_EQ(clock.accumulateClientTick(), 0);
    EXPECT_GT(clock.accumulator(), 0.0f);

    EXPECT_TRUE(clock.setPlaybackSpeed(2.0f));
    EXPECT_FLOAT_EQ(clock.accumulator(), 0.0f);

    EXPECT_EQ(clock.accumulateClientTick(), 2);
    EXPECT_TRUE(clock.adjustPlaybackSpeed(1));
    EXPECT_FLOAT_EQ(clock.accumulator(), 0.0f);
}

TEST(ReplayPlaybackClockTest, SetSpeedSnapsToLadderAndIgnoresSubEpsilonChange) {
    Clock clock;
    EXPECT_TRUE(clock.setPlaybackSpeed(1.6f));
    EXPECT_FLOAT_EQ(clock.playbackSpeed(), 2.0f);

    EXPECT_FALSE(clock.setPlaybackSpeed(2.0f + 5e-5f));
    EXPECT_FLOAT_EQ(clock.playbackSpeed(), 2.0f);

    EXPECT_FALSE(clock.setPlaybackSpeed(std::numeric_limits<float>::quiet_NaN()));
    EXPECT_FLOAT_EQ(clock.playbackSpeed(), 2.0f);

    EXPECT_FALSE(clock.setPlaybackSpeed(std::numeric_limits<float>::infinity()));
    EXPECT_FLOAT_EQ(clock.playbackSpeed(), 2.0f);
}

TEST(ReplayPlaybackClockTest, AdjustSpeedStepsLadderAndReportsChange) {
    Clock clock;
    EXPECT_FALSE(clock.adjustPlaybackSpeed(0));
    EXPECT_FLOAT_EQ(clock.playbackSpeed(), 1.0f);

    EXPECT_TRUE(clock.adjustPlaybackSpeed(1));
    EXPECT_FLOAT_EQ(clock.playbackSpeed(), 2.0f);
    EXPECT_TRUE(clock.adjustPlaybackSpeed(-1));
    EXPECT_FLOAT_EQ(clock.playbackSpeed(), 1.0f);

    EXPECT_TRUE(clock.setPlaybackSpeed(0.05f));
    EXPECT_TRUE(clock.adjustPlaybackSpeed(-1));
    EXPECT_FLOAT_EQ(clock.playbackSpeed(), 0.05f);

    EXPECT_TRUE(clock.setPlaybackSpeed(20.0f));
    EXPECT_TRUE(clock.adjustPlaybackSpeed(1));
    EXPECT_FLOAT_EQ(clock.playbackSpeed(), 20.0f);
}

TEST(ReplayPlaybackClockTest, PartialIsZeroBeforeFirstAdvance) {
    Clock clock;
    EXPECT_FLOAT_EQ(clock.previewPartialTick(atMs(500)), 0.0f);
    EXPECT_FLOAT_EQ(clock.previewPartialTick(TimePoint{}), 0.0f);
}

TEST(ReplayPlaybackClockTest, PartialIsWallClockTimesSpeedOver20Hz) {
    Clock      clock;
    auto const start = atMs(1000);
    clock.markTickAdvanced(start);
    EXPECT_FLOAT_EQ(clock.previewPartialTick(start + std::chrono::milliseconds(25)), 0.5f);

    EXPECT_TRUE(clock.setPlaybackSpeed(2.0f));
    clock.markTickAdvanced(start);
    EXPECT_FLOAT_EQ(clock.previewPartialTick(start + std::chrono::milliseconds(25)), 1.0f);
}

TEST(ReplayPlaybackClockTest, PartialClampsToOneNotPoint999) {
    Clock      clock;
    auto const start = atMs(0);
    clock.markTickAdvanced(start);
    EXPECT_FLOAT_EQ(clock.previewPartialTick(start + std::chrono::milliseconds(50)), 1.0f);
    EXPECT_FLOAT_EQ(clock.previewPartialTick(start + std::chrono::seconds(2)), 1.0f);
    EXPECT_FLOAT_EQ(clock.previewPartialTick(start - std::chrono::milliseconds(10)), 0.0f);
}

TEST(ReplayPlaybackClockTest, MarkAdvancedRestartsPartialAndClearsFreeze) {
    Clock      clock;
    auto const start = atMs(2000);
    clock.markTickAdvanced(start);
    clock.freezePartial(0.4f);
    EXPECT_FLOAT_EQ(clock.previewPartialTick(start + std::chrono::seconds(1)), 0.4f);

    auto const later = start + std::chrono::milliseconds(10);
    clock.markTickAdvanced(later);
    EXPECT_FLOAT_EQ(clock.previewPartialTick(later), 0.0f);
    EXPECT_NEAR(clock.previewPartialTick(later + std::chrono::milliseconds(25)), 0.5f, 1e-4f);
}

TEST(ReplayPlaybackClockTest, PauseFreezesPartialAtCurrentValue) {
    Clock      clock;
    auto const start = atMs(0);
    clock.markTickAdvanced(start);
    auto const pausedAt = start + std::chrono::milliseconds(25);
    clock.pause(pausedAt);
    EXPECT_FLOAT_EQ(clock.previewPartialTick(pausedAt), 0.5f);
}

TEST(ReplayPlaybackClockTest, FrozenPartialIgnoresLaterTime) {
    Clock      clock;
    auto const start = atMs(0);
    clock.markTickAdvanced(start);
    clock.pause(start + std::chrono::milliseconds(10));
    EXPECT_FLOAT_EQ(clock.previewPartialTick(start + std::chrono::seconds(5)), 0.2f);
}

TEST(ReplayPlaybackClockTest, ResumeBackdatesSoFirstPartialMatchesFrozen) {
    Clock clock;
    EXPECT_TRUE(clock.setPlaybackSpeed(2.0f));
    auto const start = atMs(5000);
    clock.markTickAdvanced(start);
    auto const pausedAt = start + std::chrono::milliseconds(10);
    clock.pause(pausedAt);
    EXPECT_FLOAT_EQ(clock.previewPartialTick(pausedAt), 0.4f);

    auto const resumedAt = pausedAt + std::chrono::seconds(3);
    clock.resume(resumedAt);
    EXPECT_NEAR(clock.previewPartialTick(resumedAt), 0.4f, 1e-4f);
    EXPECT_GT(clock.previewPartialTick(resumedAt + std::chrono::milliseconds(10)), 0.4f);
}

TEST(ReplayPlaybackClockTest, FreezePartialZeroOverridesWallClock) {
    Clock      clock;
    auto const start = atMs(0);
    clock.markTickAdvanced(start);
    clock.freezePartial(0.0f);
    EXPECT_FLOAT_EQ(clock.previewPartialTick(start + std::chrono::milliseconds(40)), 0.0f);
}

TEST(ReplayPlaybackClockTest, NextTickWillAdvanceMatchesLevelFreezeCondition) {
    Clock clock;
    EXPECT_TRUE(clock.setPlaybackSpeed(0.5f));
    EXPECT_FALSE(clock.nextClientTickWillAdvance());
    EXPECT_EQ(clock.accumulateClientTick(), 0);
    EXPECT_TRUE(clock.nextClientTickWillAdvance());
    EXPECT_EQ(clock.accumulateClientTick(), 1);
    EXPECT_FALSE(clock.nextClientTickWillAdvance());

    clock.resetAccumulator();
    EXPECT_TRUE(clock.setPlaybackSpeed(1.0f));
    EXPECT_TRUE(clock.nextClientTickWillAdvance());
}

TEST(ReplayPlaybackClockTest, EntitySampleTrailsOneTick) {
    auto const sample = Clock::entitySample(7, 0.25f);
    ASSERT_TRUE(sample.has_value());
    EXPECT_EQ(sample->floorTick(), 6);
    EXPECT_NEAR(sample->partialTick(), 0.25f, 1e-4f);
}

TEST(ReplayPlaybackClockTest, EntitySampleNulloptAtTickZero) {
    EXPECT_FALSE(Clock::entitySample(0, 0.5f).has_value());
    EXPECT_TRUE(Clock::entitySample(-1, 0.5f).has_value() == false);
}

TEST(ReplayPlaybackClockTest, CameraSampleUsesPlayhead) {
    auto const sample = Clock::cameraSample(4, 0.5f);
    ASSERT_TRUE(sample.has_value());
    EXPECT_EQ(sample->floorTick(), 4);
    EXPECT_NEAR(sample->partialTick(), 0.5f, 1e-4f);

    auto const clamped = Clock::cameraSample(-3, 0.0f);
    ASSERT_TRUE(clamped.has_value());
    EXPECT_EQ(clamped->floorTick(), 0);
}

TEST(ReplayPlaybackClockTest, ResetRestoresDefaults) {
    Clock clock;
    EXPECT_TRUE(clock.setPlaybackSpeed(5.0f));
    clock.setClipSpeedScale(2.0f);
    EXPECT_EQ(clock.accumulateClientTick(), 10);
    clock.markTickAdvanced(atMs(100));
    clock.freezePartial(0.3f);

    clock.reset();
    EXPECT_FLOAT_EQ(clock.playbackSpeed(), 1.0f);
    EXPECT_FLOAT_EQ(clock.clipSpeedScale(), 1.0f);
    EXPECT_FLOAT_EQ(clock.accumulator(), 0.0f);
    EXPECT_FLOAT_EQ(clock.effectiveSpeed(), 1.0f);
    EXPECT_FLOAT_EQ(clock.previewPartialTick(atMs(1000)), 0.0f);
}

} // namespace
} // namespace playback::core::replay
