#include "playback/core/replay/PreviewFramePolicy.h"
#include "playback/core/replay/ReplayPlaybackClock.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>

#include "testing/test_framework.h"

namespace playback::core::replay {
namespace {

using Clock     = ReplayPlaybackClock;
using TimePoint = Clock::TimePoint;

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

struct PreviewSequence {
    Clock              clock;
    PreviewFrameState  state;
    PreviewFrameInputs frame;

    explicit PreviewSequence(float speed) {
        frame.source.hasTimeline = true;
        frame.clock.playheadTick = frame.clock.appliedTick = 10;
        clock.setClipSpeedScale(speed);
        clock.markTickAdvanced(atMs(0));
    }

    void tick(int ms) {
        int const count = clock.accumulateClientTick();
        for (int i = 0; i < count; ++i) {
            ++frame.clock.playheadTick;
            ++frame.clock.appliedTick;
            clock.markTickAdvanced(atMs(ms));
        }
        frame.levelPaused = !clock.nextClientTickWillAdvance();
    }

    PreviewFrameSamples sample(int ms, float native = 0.25f) {
        auto const progress        = clock.previewProgress(atMs(ms));
        frame.clock.effectiveSpeed = clock.effectiveSpeed();
        frame.clock.previewPartial = progress.partial;
        frame.clock.cameraOffset   = progress.cameraOffset;
        return resolvePreviewFrame(state, frame, native);
    }
};

TEST(PreviewFrameSamplesTest, ScaledCameraCrossesTicksWithoutAdvancingEntities) {
    for (float const speed : {1.5f, 2.0f}) {
        PreviewSequence run(speed);
        auto            check = [&](int ms) {
            auto const frame = run.sample(ms);
            ASSERT_TRUE(frame.cameraTime.has_value());
            ASSERT_TRUE(frame.entityTime.has_value());
            EXPECT_NEAR(frame.cameraTime->value(), 10.0 + ms * speed / 50.0, 1e-5);
            EXPECT_NEAR(frame.entityTime->value(), run.frame.clock.appliedTick - 0.75, 1e-5);
            EXPECT_LE(frame.entityTime->requiredAppliedTick(), run.frame.clock.appliedTick);
            EXPECT_FLOAT_EQ(frame.worldPartial, 0.25f);
        };
        for (int ms = 0; ms <= 150; ms += 5) {
            check(ms);
            if (ms && ms % 50 == 0) {
                run.tick(ms);
                check(ms); // Same instant on both sides of the real accumulator/commit boundary.
            }
        }
        auto const stalled = run.sample(5000);
        ASSERT_TRUE(stalled.cameraTime.has_value());
        EXPECT_NEAR(stalled.cameraTime->value(), 10.0 + 4 * speed, 1e-5);
        EXPECT_FLOAT_EQ(run.clock.previewPartialTick(atMs(5000)), 1.0f);
    }
}

TEST(PreviewFrameSamplesTest, FollowHasContinuousTimeIndependentOfTimelineAndCommittedEntity) {
    PreviewSequence run(1.5f);
    auto const      regular = run.sample(40);
    ASSERT_TRUE(regular.cameraTime.has_value());
    EXPECT_FALSE(regular.followTime.has_value());
    run.frame.source.following = true;
    auto const custom          = run.sample(40);
    ASSERT_TRUE(custom.followTime.has_value());
    EXPECT_EQ(custom.followTime->value(), regular.cameraTime->value());
    EXPECT_FALSE(custom.cameraTime.has_value());

    run.tick(50);
    run.frame.source.freeView    = true;
    run.frame.source.hasTimeline = false;
    auto const manual            = run.sample(80);
    ASSERT_TRUE(manual.followTime.has_value());
    ASSERT_TRUE(manual.entityTime.has_value());
    EXPECT_NEAR(manual.followTime->value(), 12.4, 1e-5);
    EXPECT_NEAR(manual.entityTime->value(), 10.25, 1e-5);
    EXPECT_FALSE(manual.cameraTime.has_value());
    run.frame.previewPaused = true;
    EXPECT_FALSE(run.sample(85).followTime.has_value());
    run.frame.previewPaused     = false;
    run.frame.clock.seekPending = true;
    EXPECT_FALSE(run.sample(90).followTime.has_value());
}

TEST(PreviewFrameSamplesTest, CameraOffsetSurvivesPauseAndResetsOnSeekAndSourceChange) {
    PreviewSequence run(2.0f);
    auto            camera = [&](int ms) { return run.sample(ms).cameraTime.value_or(ReplaySampleTime{}).value(); };
    EXPECT_NEAR(camera(40), 11.6, 1e-5);
    run.clock.pause(atMs(40));
    run.frame.previewPaused = true;
    EXPECT_FALSE(run.sample(500).cameraTime.has_value());
    run.clock.resume(atMs(1000));
    run.frame.previewPaused = false;
    EXPECT_NEAR(camera(1000), 11.6, 1e-5);
    EXPECT_NEAR(camera(1005), 11.8, 1e-5);
    EXPECT_NEAR(camera(1100), 12.0, 1e-5);

    run.frame.clock.seekPending = true;
    EXPECT_FALSE(run.sample(1110).cameraTime.has_value());
    run.clock.resetAccumulator();
    EXPECT_FLOAT_EQ(run.clock.previewProgress(atMs(1150)).cameraOffset, 0.0f);
    run.clock.markTickAdvanced(atMs(1200));
    run.frame.clock.seekPending = false;
    ++run.frame.source.seekGeneration;
    EXPECT_NEAR(camera(1200), 10.0, 1e-5);
    EXPECT_NEAR(camera(1240), 11.6, 1e-5);
    ++run.frame.source.sessionId;
    run.clock.reset();
    run.clock.markTickAdvanced(atMs(1250));
    EXPECT_NEAR(camera(1250), 10.25, 1e-5); // Native 1x alpha wins over the new zero offset.
}

TEST(PreviewFrameSamplesTest, SlowdownDoesNotRewindAcrossTheNextCommit) {
    PreviewSequence run(2.0f);
    auto            camera = [&](int ms) { return run.sample(ms).cameraTime.value_or(ReplaySampleTime{}).value(); };
    EXPECT_NEAR(camera(40), 11.6, 1e-5);
    run.clock.setClipSpeedScale(1.0f, atMs(40));
    EXPECT_NEAR(camera(45), 11.6, 1e-5);
    run.tick(50);
    EXPECT_NEAR(camera(50), 11.6, 1e-5);
    EXPECT_NEAR(run.sample(90, 0.8f).cameraTime.value_or(ReplaySampleTime{}).value(), 11.8, 1e-5);
}

TEST(PreviewFrameSamplesTest, CameraStopsAtLastTickAndSlowTicksExtendOnlyOneClientInterval) {
    PreviewSequence fast(2.0f);
    fast.frame.clock.totalTicks = 11;
    EXPECT_EQ(fast.sample(40).cameraTime.value_or(ReplaySampleTime{}).value(), 11.0L);
    PreviewSequence slow(0.5f);
    auto            camera = [&](int ms) { return slow.sample(ms).cameraTime.value_or(ReplaySampleTime{}).value(); };
    EXPECT_NEAR(camera(50), 10.5, 1e-5);
    slow.tick(50);
    EXPECT_NEAR(camera(75), 10.75, 1e-5);
    EXPECT_NEAR(camera(100), 11.0, 1e-5);
    slow.tick(100);
    EXPECT_NEAR(camera(125), 11.25, 1e-5);
    EXPECT_NEAR(camera(5000), 11.5, 1e-5);
}

TEST(PreviewFrameSamplesTest, SlowEntitiesAdvanceAcrossHeldLevelsAndNativeWraps) {
    for (float const speed : {0.25f, 0.5f, 0.75f}) {
        for (bool following : {false, true}) {
            PreviewSequence run(speed);
            run.frame.source.following = following;
            // Include the first unpaused interval and subsequent commits with levelPaused set by the driver.
            for (int ms = 0; ms <= 400; ms += 10) {
                if (ms && ms % 50 == 0) run.tick(ms);
                float const native  = static_cast<float>(ms % 50) / 50.0f;
                auto const  frame   = run.sample(ms, native);
                auto const  applied = run.frame.clock.appliedTick;
                ASSERT_TRUE(frame.entityTime);
                EXPECT_EQ(frame.entityTime->floorTick(), applied - 1);
                EXPECT_LE(frame.entityTime->requiredAppliedTick(), applied);
                // With a nonintegral ratio the next interval can start with a nonzero remainder.
                double const expected = std::min(9.0 + ms * speed / 50.0, applied - 0.000001);
                EXPECT_NEAR(frame.entityTime->value(), expected, 1e-6);
                EXPECT_EQ(frame.worldPaused, run.frame.levelPaused);
                EXPECT_FLOAT_EQ(frame.worldPartial, run.frame.levelPaused ? 0.0f : native);
                auto const& camera = following ? frame.followTime : frame.cameraTime;
                ASSERT_TRUE(camera);
                EXPECT_NEAR(camera->value(), 10.0 + ms * speed / 50.0, 1e-5);
            }
        }
    }
}

TEST(PreviewFrameSamplesTest, SlowEntitiesRespectFreezePauseSeekAndSessionReset) {
    PreviewSequence run(0.25f);
    run.frame.levelPaused     = true;
    run.frame.overridePartial = 0.125f;
    auto entity = [&](int ms) { return run.sample(ms, 0.8f).entityTime.value_or(ReplaySampleTime{}).value(); };
    EXPECT_NEAR(entity(40), 9.2, 1e-6);
    run.tick(50);
    EXPECT_NEAR(entity(60), 9.3, 1e-6);
    run.frame.clock.freezeTrackActive = true;
    EXPECT_NEAR(entity(70), 9.125, 1e-6);
    EXPECT_NEAR(entity(80), 9.125, 1e-6);
    run.frame.clock.freezeTrackActive = false;
    EXPECT_NEAR(entity(90), 9.45, 1e-6);
    run.clock.pause(atMs(90));
    run.frame.previewPaused = true;
    EXPECT_NEAR(entity(500), 9.125, 1e-6);
    run.frame.previewPaused = false;
    run.clock.resume(atMs(500));
    EXPECT_NEAR(entity(500), 9.45, 1e-6);
    run.frame.simPaused = true;
    EXPECT_NEAR(entity(505), 9.125, 1e-6);
    run.frame.simPaused         = false;
    run.frame.clock.seekPending = true;
    EXPECT_FALSE(run.sample(510).entityTime);
    run.frame.clock.seekPending = false;
    run.clock.resetAccumulator();
    run.clock.markTickAdvanced(atMs(520));
    EXPECT_NEAR(entity(540), 9.1, 1e-6);
    ++run.frame.source.sessionId;
    run.clock.markTickAdvanced(atMs(550));
    EXPECT_NEAR(entity(550), 9.0, 1e-6);
    run.frame.source.following   = true;
    run.frame.clock.playheadTick = run.frame.clock.appliedTick = 0;
    auto const initial                                         = run.sample(570);
    ASSERT_TRUE(initial.entityTime);
    EXPECT_EQ(initial.entityTime->requiredAppliedTick(), 0);
}

TEST(PreviewFrameSamplesTest, SlowEntitySpeedChangesPreserveProgressUntilNativeCatchesUp) {
    PreviewSequence run(1.0f);
    auto            entity = [&](int ms, float native) {
        return run.sample(ms, native).entityTime.value_or(ReplaySampleTime{}).value();
    };
    EXPECT_NEAR(entity(10, 0.2f), 9.2, 1e-6);
    run.clock.setClipSpeedScale(0.5f, atMs(10));
    EXPECT_NEAR(entity(20, 0.4f), 9.3, 1e-6);
    run.tick(50);
    EXPECT_NEAR(entity(60, 0.2f), 9.7, 1e-6);
    run.clock.setClipSpeedScale(1.0f, atMs(60));
    EXPECT_NEAR(entity(65, 0.3f), 9.7, 1e-6);
    EXPECT_NEAR(entity(90, 0.8f), 9.8, 1e-6);
    run.tick(100);
    EXPECT_NEAR(entity(110, 0.2f), 10.2, 1e-6);

    PreviewSequence held(0.2f);
    held.tick(50);
    ASSERT_TRUE(held.frame.levelPaused);
    EXPECT_NEAR(held.sample(60, 0.2f).entityTime.value_or(ReplaySampleTime{}).value(), 9.24, 1e-6);
    EXPECT_TRUE(held.clock.setPlaybackSpeed(5.0f, atMs(60)));
    EXPECT_FLOAT_EQ(held.clock.effectiveSpeed(), 1.0f);
    EXPECT_NEAR(held.sample(65, 0.3f).entityTime.value_or(ReplaySampleTime{}).value(), 9.24, 1e-6);
    held.tick(100);
    EXPECT_NEAR(held.sample(110, 0.2f).entityTime.value_or(ReplaySampleTime{}).value(), 10.2, 1e-6);
}

TEST(PreviewFrameSamplesTest, NativeWrapHoldsOnlyTheCurrentInterval) {
    PreviewFrameState  state;
    PreviewFrameInputs frame;
    frame.source.hasTimeline = true;
    frame.clock              = {20, 20, 1.f, false, 0.4f};
    auto check               = [&](float native, double camera, double entity) {
        auto const sample = resolvePreviewFrame(state, frame, native);
        ASSERT_TRUE(sample.cameraTime.has_value());
        ASSERT_TRUE(sample.entityTime.has_value());
        EXPECT_NEAR(sample.cameraTime->value(), camera, 1e-5);
        EXPECT_NEAR(sample.entityTime->value(), entity, 1e-5);
        EXPECT_FLOAT_EQ(sample.worldPartial, native);
    };
    check(0.95f, 20.95, 19.95);
    check(0.05f, 20.95, 19.95);
    check(0.98f, 20.98, 19.98);
    ++frame.clock.playheadTick;
    check(0.02f, 21.02, 19.98);
    ++frame.clock.appliedTick;
    check(0.03f, 21.03, 20.03);
    frame.clock.effectiveSpeed = 0.5f;
    check(0.8f, 21.4, 20.4); // Fall back to the clock fraction when no offset was published.
}

TEST(PreviewFrameSamplesTest, SeekPauseSessionAndCameraChangesReleaseProgress) {
    PreviewFrameState  state;
    PreviewFrameInputs frame;
    frame.source.hasTimeline = true;
    frame.clock              = {8, 8};
    auto sample              = [&](float alpha) { return resolvePreviewFrame(state, frame, alpha); };
    auto camera = [&](float alpha) { return sample(alpha).cameraTime.value_or(ReplaySampleTime{}).value(); };
    EXPECT_NEAR(camera(0.9f), 8.9, 1e-5);
    frame.clock.seekPending = true;
    auto const pending      = sample(0.2f);
    EXPECT_FALSE(pending.cameraTime.has_value());
    EXPECT_FALSE(pending.entityTime.has_value());
    frame.clock.seekPending = false;
    EXPECT_NEAR(camera(0.8f), 8.8, 1e-5);
    ++frame.source.seekGeneration;
    EXPECT_NEAR(camera(0.7f), 8.7, 1e-5);
    frame.previewPaused = true;
    EXPECT_FALSE(sample(0.5f).cameraTime.has_value());
    frame.previewPaused = false;
    EXPECT_NEAR(camera(0.6f), 8.6, 1e-5);
    ++frame.source.sessionId;
    EXPECT_NEAR(camera(0.4f), 8.4, 1e-5);
    ++frame.source.poseGeneration;
    EXPECT_NEAR(camera(0.3f), 8.3, 1e-5);
    frame.source.freeView = true;
    EXPECT_FALSE(sample(0.8f).cameraTime.has_value());
    frame.source.freeView = false;
    EXPECT_NEAR(camera(0.1f), 8.1, 1e-5);
}

TEST(PreviewFrameSamplesTest, FrozenWorldUsesAppliedTickAndFollowStartsAtZero) {
    PreviewFrameState  state;
    PreviewFrameInputs frame;
    frame.source.hasTimeline = true;
    frame.levelPaused        = true;
    frame.clock              = {12, 10, 1.f, false, 0.7f};
    auto const frozen        = resolvePreviewFrame(state, frame, 0.3f);
    ASSERT_TRUE(frozen.cameraTime.has_value());
    ASSERT_TRUE(frozen.entityTime.has_value());
    EXPECT_NEAR(frozen.cameraTime->value(), 12.7, 1e-5);
    EXPECT_EQ(frozen.entityTime->value(), 9.0L);
    frame.clock.appliedTick = 0;
    EXPECT_FALSE(resolvePreviewFrame(state, frame, 0.1f).entityTime.has_value());
    frame.source.following = true;
    auto const held        = resolvePreviewFrame(state, frame, 0.1f);
    ASSERT_TRUE(held.entityTime.has_value());
    EXPECT_EQ(held.entityTime->value(), 0.0L);
    frame.clock.playheadTick = 0;
    auto const start         = resolvePreviewFrame(state, frame, 0.1f);
    ASSERT_TRUE(start.entityTime.has_value());
    EXPECT_NEAR(start.entityTime->value(), 0.7, 1e-5);
    frame.clock.playheadTick = -1;
    EXPECT_FALSE(resolvePreviewFrame(state, frame, 0.1f).entityTime.has_value());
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
