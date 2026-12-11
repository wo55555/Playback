#include "playback/core/replay/SeekFreezeController.h"

#include <chrono>

#include "testing/test_framework.h"

namespace playback::core::replay {
namespace {

SeekFreezeInputs activeSeekInputs() noexcept {
    return SeekFreezeInputs{
        .replayActive               = true,
        .joinedReplayWorld          = true,
        .exportActive               = false,
        .seekPending                = true,
        .dimensionTransitionPending = false,
        .waitingForScreenClose      = false,
    };
}

std::chrono::steady_clock::time_point timeAtMs(int64_t ms) noexcept {
    return std::chrono::steady_clock::time_point{std::chrono::milliseconds(ms)};
}

TEST(SeekFreezeControllerTest, ReasonNamesMatchExpectedStrings) {
    EXPECT_EQ(seekFreezeEndReasonName(SeekFreezeEndReason::SeekDone), "seekDone");
    EXPECT_EQ(seekFreezeEndReasonName(SeekFreezeEndReason::Dimension), "dimension");
    EXPECT_EQ(seekFreezeEndReasonName(SeekFreezeEndReason::ScreenClose), "screenClose");
    EXPECT_EQ(seekFreezeEndReasonName(SeekFreezeEndReason::Export), "export");
    EXPECT_EQ(seekFreezeEndReasonName(SeekFreezeEndReason::Inactive), "inactive");
    EXPECT_EQ(seekFreezeEndReasonName(SeekFreezeEndReason::Timeout), "timeout");
    EXPECT_EQ(seekFreezeEndReasonName(static_cast<SeekFreezeEndReason>(255)), "unknown");
}

TEST(SeekFreezeControllerTest, BlockersPreventFreezeAndEndActiveEpisodesWithExpectedReason) {
    SeekFreezeController controller;
    EXPECT_FALSE(controller.isDisplayFrozen());

    // Inactive blockers: not active, or active without having joined the replay world.
    {
        auto inputs         = activeSeekInputs();
        inputs.replayActive = false;
        auto const step     = controller.evaluateGraphicsUpdate(inputs, timeAtMs(100));
        EXPECT_FALSE(step.skipGraphicsUpdate);
        EXPECT_FALSE(step.beganFreeze);
        EXPECT_FALSE(step.endedFreeze.has_value());
        EXPECT_FALSE(controller.isDisplayFrozen());
    }
    {
        auto inputs              = activeSeekInputs();
        inputs.joinedReplayWorld = false;
        auto const step          = controller.evaluateGraphicsUpdate(inputs, timeAtMs(110));
        EXPECT_FALSE(step.skipGraphicsUpdate);
        EXPECT_FALSE(step.beganFreeze);
        EXPECT_FALSE(step.endedFreeze.has_value());
        EXPECT_FALSE(controller.isDisplayFrozen());
    }

    // Export, dimension transition, and screen-close blockers prevent entering freeze.
    {
        auto inputs         = activeSeekInputs();
        inputs.exportActive = true;
        auto const step     = controller.evaluateGraphicsUpdate(inputs, timeAtMs(120));
        EXPECT_FALSE(step.skipGraphicsUpdate);
        EXPECT_FALSE(step.beganFreeze);
        EXPECT_FALSE(step.endedFreeze.has_value());
    }
    {
        auto inputs                       = activeSeekInputs();
        inputs.dimensionTransitionPending = true;
        auto const step                   = controller.evaluateGraphicsUpdate(inputs, timeAtMs(130));
        EXPECT_FALSE(step.skipGraphicsUpdate);
        EXPECT_FALSE(step.beganFreeze);
        EXPECT_FALSE(step.endedFreeze.has_value());
    }
    {
        auto inputs                  = activeSeekInputs();
        inputs.waitingForScreenClose = true;
        auto const step              = controller.evaluateGraphicsUpdate(inputs, timeAtMs(140));
        EXPECT_FALSE(step.skipGraphicsUpdate);
        EXPECT_FALSE(step.beganFreeze);
        EXPECT_FALSE(step.endedFreeze.has_value());
    }

    // Each blocker ends an active freeze episode with the matching reason and priority.
    auto checkBlockerEndsEpisode = [&](SeekFreezeInputs const& blockerInputs, SeekFreezeEndReason expectedReason) {
        controller.reset();
        auto const begin = controller.evaluateGraphicsUpdate(activeSeekInputs(), timeAtMs(1000));
        EXPECT_TRUE(begin.beganFreeze);
        EXPECT_TRUE(begin.skipGraphicsUpdate);

        auto const end = controller.evaluateGraphicsUpdate(blockerInputs, timeAtMs(1075));
        EXPECT_FALSE(end.skipGraphicsUpdate);
        EXPECT_FALSE(end.beganFreeze);
        ASSERT_TRUE(end.endedFreeze.has_value());
        EXPECT_EQ(end.endedFreeze->reason, expectedReason);
        EXPECT_EQ(end.endedFreeze->skippedFrames, 1u);
        EXPECT_EQ(end.endedFreeze->durationMs, 75);
    };

    {
        auto inputs                       = activeSeekInputs();
        inputs.replayActive               = false;
        inputs.exportActive               = true;
        inputs.dimensionTransitionPending = true;
        checkBlockerEndsEpisode(inputs, SeekFreezeEndReason::Inactive);
    }
    {
        auto inputs                       = activeSeekInputs();
        inputs.exportActive               = true;
        inputs.seekPending                = false;
        inputs.dimensionTransitionPending = true;
        checkBlockerEndsEpisode(inputs, SeekFreezeEndReason::Export);
    }
    {
        auto inputs                       = activeSeekInputs();
        inputs.dimensionTransitionPending = true;
        inputs.waitingForScreenClose      = true;
        checkBlockerEndsEpisode(inputs, SeekFreezeEndReason::Dimension);
    }
    {
        auto inputs                  = activeSeekInputs();
        inputs.waitingForScreenClose = true;
        checkBlockerEndsEpisode(inputs, SeekFreezeEndReason::ScreenClose);
    }
}

TEST(SeekFreezeControllerTest, BeginSkipResumeLifecycleAndThreeFrameResumeGuard) {
    SeekFreezeController controller;
    EXPECT_FALSE(controller.isDisplayFrozen());

    auto const frame1 = controller.evaluateGraphicsUpdate(activeSeekInputs(), timeAtMs(500));
    EXPECT_TRUE(frame1.beganFreeze);
    EXPECT_TRUE(frame1.skipGraphicsUpdate);
    EXPECT_FALSE(frame1.endedFreeze.has_value());
    EXPECT_TRUE(controller.isDisplayFrozen());

    auto const frame2 = controller.evaluateGraphicsUpdate(activeSeekInputs(), timeAtMs(516));
    EXPECT_FALSE(frame2.beganFreeze);
    EXPECT_TRUE(frame2.skipGraphicsUpdate);
    EXPECT_FALSE(frame2.endedFreeze.has_value());
    EXPECT_TRUE(controller.isDisplayFrozen());

    auto const frame3 = controller.evaluateGraphicsUpdate(activeSeekInputs(), timeAtMs(533));
    EXPECT_FALSE(frame3.beganFreeze);
    EXPECT_TRUE(frame3.skipGraphicsUpdate);
    EXPECT_FALSE(frame3.endedFreeze.has_value());
    EXPECT_TRUE(controller.isDisplayFrozen());

    auto doneInputs        = activeSeekInputs();
    doneInputs.seekPending = false;
    auto const resumed     = controller.evaluateGraphicsUpdate(doneInputs, timeAtMs(550));
    EXPECT_FALSE(resumed.beganFreeze);
    EXPECT_FALSE(resumed.skipGraphicsUpdate);
    ASSERT_TRUE(resumed.endedFreeze.has_value());
    EXPECT_EQ(resumed.endedFreeze->reason, SeekFreezeEndReason::SeekDone);
    EXPECT_EQ(resumed.endedFreeze->skippedFrames, 3u);
    EXPECT_EQ(resumed.endedFreeze->durationMs, 50);

    // Resume guard keeps the display frozen for 3 presented graphics updates.
    EXPECT_TRUE(controller.isDisplayFrozen());
    controller.noteGraphicsUpdatePresented();
    EXPECT_TRUE(controller.isDisplayFrozen());
    controller.noteGraphicsUpdatePresented();
    EXPECT_TRUE(controller.isDisplayFrozen());
    controller.noteGraphicsUpdatePresented();
    EXPECT_FALSE(controller.isDisplayFrozen());

    // Additional presented frames keep the display unfrozen.
    controller.noteGraphicsUpdatePresented();
    EXPECT_FALSE(controller.isDisplayFrozen());
}

TEST(SeekFreezeControllerTest, TimeoutLatchesAndRearmsOnlyOnSeekDoneOrInactive) {
    SeekFreezeController controller(std::chrono::milliseconds(500), kDefaultResumeGuardFrames);

    auto const begin = controller.evaluateGraphicsUpdate(activeSeekInputs(), timeAtMs(1000));
    EXPECT_TRUE(begin.beganFreeze);
    EXPECT_TRUE(begin.skipGraphicsUpdate);

    auto const mid = controller.evaluateGraphicsUpdate(activeSeekInputs(), timeAtMs(1499));
    EXPECT_FALSE(mid.beganFreeze);
    EXPECT_TRUE(mid.skipGraphicsUpdate);
    EXPECT_FALSE(mid.endedFreeze.has_value());

    // Reaching max freeze duration ends the episode with Timeout and latches mTimedOut.
    auto const timedOut = controller.evaluateGraphicsUpdate(activeSeekInputs(), timeAtMs(1500));
    EXPECT_FALSE(timedOut.beganFreeze);
    EXPECT_FALSE(timedOut.skipGraphicsUpdate);
    ASSERT_TRUE(timedOut.endedFreeze.has_value());
    EXPECT_EQ(timedOut.endedFreeze->reason, SeekFreezeEndReason::Timeout);
    EXPECT_EQ(timedOut.endedFreeze->skippedFrames, 2u);
    EXPECT_EQ(timedOut.endedFreeze->durationMs, 500);
    EXPECT_TRUE(controller.isDisplayFrozen());
    controller.noteGraphicsUpdatePresented();
    controller.noteGraphicsUpdatePresented();
    controller.noteGraphicsUpdatePresented();
    EXPECT_FALSE(controller.isDisplayFrozen());

    // Continued seekPending stays un-frozen while timeout is latched.
    auto const stillLatched = controller.evaluateGraphicsUpdate(activeSeekInputs(), timeAtMs(1600));
    EXPECT_FALSE(stillLatched.beganFreeze);
    EXPECT_FALSE(stillLatched.skipGraphicsUpdate);
    EXPECT_FALSE(stillLatched.endedFreeze.has_value());
    EXPECT_FALSE(controller.isDisplayFrozen());

    // Export, Dimension, and ScreenClose blockers do not clear the timeout latch.
    auto exportInputs         = activeSeekInputs();
    exportInputs.exportActive = true;
    EXPECT_FALSE(controller.evaluateGraphicsUpdate(exportInputs, timeAtMs(1650)).skipGraphicsUpdate);

    auto dimInputs                       = activeSeekInputs();
    dimInputs.dimensionTransitionPending = true;
    EXPECT_FALSE(controller.evaluateGraphicsUpdate(dimInputs, timeAtMs(1700)).skipGraphicsUpdate);

    auto screenInputs                  = activeSeekInputs();
    screenInputs.waitingForScreenClose = true;
    EXPECT_FALSE(controller.evaluateGraphicsUpdate(screenInputs, timeAtMs(1750)).skipGraphicsUpdate);

    auto const stillLatchedAfterBlockers = controller.evaluateGraphicsUpdate(activeSeekInputs(), timeAtMs(1800));
    EXPECT_FALSE(stillLatchedAfterBlockers.beganFreeze);
    EXPECT_FALSE(stillLatchedAfterBlockers.skipGraphicsUpdate);

    // SeekDone clears the latch and allows a new freeze episode.
    auto doneInputs        = activeSeekInputs();
    doneInputs.seekPending = false;
    EXPECT_FALSE(controller.evaluateGraphicsUpdate(doneInputs, timeAtMs(1850)).skipGraphicsUpdate);

    auto const rearmedBySeekDone = controller.evaluateGraphicsUpdate(activeSeekInputs(), timeAtMs(1900));
    EXPECT_TRUE(rearmedBySeekDone.beganFreeze);
    EXPECT_TRUE(rearmedBySeekDone.skipGraphicsUpdate);

    // Expire again, then verify Inactive also clears the latch.
    auto const secondTimeout = controller.evaluateGraphicsUpdate(activeSeekInputs(), timeAtMs(2400));
    ASSERT_TRUE(secondTimeout.endedFreeze.has_value());
    EXPECT_EQ(secondTimeout.endedFreeze->reason, SeekFreezeEndReason::Timeout);

    auto inactiveInputs         = activeSeekInputs();
    inactiveInputs.replayActive = false;
    EXPECT_FALSE(controller.evaluateGraphicsUpdate(inactiveInputs, timeAtMs(2450)).skipGraphicsUpdate);

    auto const rearmedByInactive = controller.evaluateGraphicsUpdate(activeSeekInputs(), timeAtMs(2500));
    EXPECT_TRUE(rearmedByInactive.beganFreeze);
    EXPECT_TRUE(rearmedByInactive.skipGraphicsUpdate);
}

TEST(SeekFreezeControllerTest, ResetClearsActiveEpisodeResumeGuardAndTimeoutLatch) {
    SeekFreezeController controller(std::chrono::milliseconds(100), kDefaultResumeGuardFrames);

    // Reset during an active freeze episode immediately unfreezes and drops the episode.
    auto const begin = controller.evaluateGraphicsUpdate(activeSeekInputs(), timeAtMs(100));
    EXPECT_TRUE(begin.beganFreeze);
    EXPECT_TRUE(controller.isDisplayFrozen());

    controller.reset();
    EXPECT_FALSE(controller.isDisplayFrozen());

    auto doneInputs        = activeSeekInputs();
    doneInputs.seekPending = false;
    auto const afterReset  = controller.evaluateGraphicsUpdate(doneInputs, timeAtMs(120));
    EXPECT_FALSE(afterReset.endedFreeze.has_value());

    // Reset during the resume guard window clears the display freeze immediately.
    EXPECT_TRUE(controller.evaluateGraphicsUpdate(activeSeekInputs(), timeAtMs(200)).beganFreeze);
    auto const ended = controller.evaluateGraphicsUpdate(doneInputs, timeAtMs(220));
    ASSERT_TRUE(ended.endedFreeze.has_value());
    EXPECT_TRUE(controller.isDisplayFrozen());

    controller.reset();
    EXPECT_FALSE(controller.isDisplayFrozen());

    // Reset clears a latched timeout so the next seekPending freezes again.
    EXPECT_TRUE(controller.evaluateGraphicsUpdate(activeSeekInputs(), timeAtMs(300)).beganFreeze);
    auto const timedOut = controller.evaluateGraphicsUpdate(activeSeekInputs(), timeAtMs(400));
    ASSERT_TRUE(timedOut.endedFreeze.has_value());
    EXPECT_EQ(timedOut.endedFreeze->reason, SeekFreezeEndReason::Timeout);

    controller.reset();
    EXPECT_FALSE(controller.isDisplayFrozen());
    auto const rearmed = controller.evaluateGraphicsUpdate(activeSeekInputs(), timeAtMs(450));
    EXPECT_TRUE(rearmed.beganFreeze);
    EXPECT_TRUE(rearmed.skipGraphicsUpdate);
    EXPECT_TRUE(controller.isDisplayFrozen());
}

} // namespace
} // namespace playback::core::replay
