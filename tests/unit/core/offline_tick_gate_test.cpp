#include "playback/core/replay/OfflineTickGate.h"
#include "playback/core/replay/ReplayHandPolicy.h"

#include <chrono>

#include "testing/test_framework.h"

namespace playback::core::runtime {
namespace {

OfflineTickGate::TimePoint microsPoint(int64_t us) { return OfflineTickGate::TimePoint{std::chrono::microseconds{us}}; }

TEST(OfflineTickGateTest, InactiveGateRejectsRequestsAndClaims) {
    OfflineTickGate gate;
    EXPECT_FALSE(gate.isActive());
    EXPECT_FALSE(gate.hasPending());

    OfflineReplayTickToken token{42};
    EXPECT_EQ(gate.request(token, microsPoint(100)), OfflineReplayTickRequestResult::Unavailable);
    EXPECT_FALSE(static_cast<bool>(token));
    EXPECT_EQ(token.id, 0u);

    auto const claimed = gate.claim(microsPoint(200));
    EXPECT_FALSE(claimed.controlled);
    EXPECT_FALSE(claimed.token.has_value());

    EXPECT_FALSE(gate.complete(1, 0, 1));
    EXPECT_FALSE(gate.wasCompleted(OfflineReplayTickToken{1}));
    EXPECT_FALSE(gate.completion(OfflineReplayTickToken{1}).has_value());
}

TEST(OfflineTickGateTest, BeginIsIdempotentAndEndResetsTransientState) {
    OfflineTickGate gate;
    EXPECT_TRUE(gate.begin());
    EXPECT_TRUE(gate.isActive());
    EXPECT_FALSE(gate.begin());

    // End while pending clears pending state.
    OfflineReplayTickToken pendingToken{};
    EXPECT_EQ(gate.request(pendingToken, microsPoint(100)), OfflineReplayTickRequestResult::Requested);
    EXPECT_TRUE(gate.hasPending());
    gate.end();
    EXPECT_FALSE(gate.isActive());
    EXPECT_FALSE(gate.hasPending());

    // Re-begin starts cleanly with no pending or in-flight token.
    EXPECT_TRUE(gate.begin());
    EXPECT_FALSE(gate.hasPending());
    auto const idleClaim = gate.claim(microsPoint(150));
    EXPECT_TRUE(idleClaim.controlled);
    EXPECT_FALSE(idleClaim.token.has_value());

    // End while in-flight clears in-flight state.
    OfflineReplayTickToken inFlightToken{};
    EXPECT_EQ(gate.request(inFlightToken, microsPoint(200)), OfflineReplayTickRequestResult::Requested);
    auto const claimed = gate.claim(microsPoint(250));
    ASSERT_TRUE(claimed.token.has_value());
    EXPECT_EQ(*claimed.token, inFlightToken.id);
    gate.end();
    EXPECT_FALSE(gate.complete(inFlightToken.id, 1, 2));

    // End after completion clears completion state.
    EXPECT_TRUE(gate.begin());
    OfflineReplayTickToken doneToken{};
    EXPECT_EQ(gate.request(doneToken, microsPoint(300)), OfflineReplayTickRequestResult::Requested);
    ASSERT_TRUE(gate.claim(microsPoint(320)).token.has_value());
    EXPECT_TRUE(gate.complete(doneToken.id, 5, 6));
    EXPECT_TRUE(gate.wasCompleted(doneToken));
    gate.end();
    EXPECT_FALSE(gate.wasCompleted(doneToken));
    EXPECT_FALSE(gate.completion(doneToken).has_value());

    EXPECT_TRUE(gate.begin());
    EXPECT_FALSE(gate.wasCompleted(doneToken));
    EXPECT_FALSE(gate.completion(doneToken).has_value());
}

TEST(OfflineTickGateTest, FullRequestClaimCompleteLifecycle) {
    OfflineTickGate gate;
    ASSERT_TRUE(gate.begin());

    OfflineReplayTickToken token{};
    EXPECT_EQ(gate.request(token, microsPoint(1000)), OfflineReplayTickRequestResult::Requested);
    EXPECT_TRUE(static_cast<bool>(token));
    EXPECT_EQ(token.id, 1u);
    EXPECT_TRUE(gate.hasPending());
    EXPECT_FALSE(gate.wasCompleted(token));
    EXPECT_FALSE(gate.completion(token).has_value());

    auto const claimed = gate.claim(microsPoint(1300));
    EXPECT_TRUE(claimed.controlled);
    ASSERT_TRUE(claimed.token.has_value());
    EXPECT_EQ(*claimed.token, token.id);
    EXPECT_FALSE(gate.hasPending());
    EXPECT_FALSE(gate.wasCompleted(token));

    EXPECT_TRUE(gate.complete(token.id, 10, 13));
    EXPECT_TRUE(gate.wasCompleted(token));

    auto const info = gate.completion(token);
    ASSERT_TRUE(info.has_value());
    EXPECT_EQ(info->token, token.id);
    EXPECT_EQ(info->replayTickBefore, 10);
    EXPECT_EQ(info->replayTickAfter, 13);
    EXPECT_TRUE(info->clientTickExecuted);
    EXPECT_EQ(info->replayTicksAdvanced(), 3);

    auto const nextClaim = gate.claim(microsPoint(1400));
    EXPECT_TRUE(nextClaim.controlled);
    EXPECT_FALSE(nextClaim.token.has_value());
}

TEST(OfflineTickGateTest, BusyWhilePendingOrInFlightAndNextRequestClearsPreviousCompletion) {
    OfflineTickGate gate;
    ASSERT_TRUE(gate.begin());

    OfflineReplayTickToken first{};
    ASSERT_EQ(gate.request(first, microsPoint(100)), OfflineReplayTickRequestResult::Requested);

    OfflineReplayTickToken busyPending{99};
    EXPECT_EQ(gate.request(busyPending, microsPoint(110)), OfflineReplayTickRequestResult::Busy);
    EXPECT_FALSE(static_cast<bool>(busyPending));
    EXPECT_EQ(busyPending.id, 0u);

    auto const claimed = gate.claim(microsPoint(150));
    ASSERT_TRUE(claimed.token.has_value());
    EXPECT_EQ(*claimed.token, first.id);

    OfflineReplayTickToken busyInFlight{77};
    EXPECT_EQ(gate.request(busyInFlight, microsPoint(160)), OfflineReplayTickRequestResult::Busy);
    EXPECT_FALSE(static_cast<bool>(busyInFlight));

    auto const duplicateClaim = gate.claim(microsPoint(170));
    EXPECT_TRUE(duplicateClaim.controlled);
    EXPECT_FALSE(duplicateClaim.token.has_value());

    ASSERT_TRUE(gate.complete(first.id, 5, 6));
    EXPECT_TRUE(gate.wasCompleted(first));
    EXPECT_TRUE(gate.completion(first).has_value());

    OfflineReplayTickToken second{};
    ASSERT_EQ(gate.request(second, microsPoint(200)), OfflineReplayTickRequestResult::Requested);
    EXPECT_EQ(second.id, 2u);
    EXPECT_FALSE(gate.wasCompleted(first));
    EXPECT_FALSE(gate.completion(first).has_value());
}

TEST(OfflineTickGateTest, MismatchedStaleAndZeroTokensAreRejected) {
    OfflineTickGate gate;
    ASSERT_TRUE(gate.begin());

    OfflineReplayTickToken const zeroToken{};
    EXPECT_FALSE(static_cast<bool>(zeroToken));
    EXPECT_FALSE(gate.wasCompleted(zeroToken));
    EXPECT_FALSE(gate.completion(zeroToken).has_value());
    EXPECT_FALSE(gate.complete(0, 0, 1));
    EXPECT_FALSE(gate.complete(1, 0, 1));

    OfflineReplayTickToken first{};
    ASSERT_EQ(gate.request(first, microsPoint(100)), OfflineReplayTickRequestResult::Requested);
    ASSERT_TRUE(gate.claim(microsPoint(120)).token.has_value());

    EXPECT_FALSE(gate.complete(0, 10, 11));
    EXPECT_FALSE(gate.complete(first.id + 1, 10, 11));
    EXPECT_FALSE(gate.wasCompleted(first));

    EXPECT_TRUE(gate.complete(first.id, 20, 21));
    EXPECT_FALSE(gate.complete(first.id, 20, 21));

    OfflineReplayTickToken const wrongToken{first.id + 1};
    EXPECT_FALSE(gate.wasCompleted(wrongToken));
    EXPECT_FALSE(gate.completion(wrongToken).has_value());
    EXPECT_FALSE(gate.wasCompleted(zeroToken));
    EXPECT_FALSE(gate.completion(zeroToken).has_value());
}

TEST(OfflineTickGateTest, DeterministicPacingLatencyClampsNegativeSkewAndResets) {
    OfflineTickGate gate;
    ASSERT_TRUE(gate.begin());

    OfflineReplayTickToken tok{};
    ASSERT_EQ(gate.request(tok, microsPoint(1000)), OfflineReplayTickRequestResult::Requested);
    ASSERT_TRUE(gate.claim(microsPoint(1250)).token.has_value());
    ASSERT_TRUE(gate.complete(tok.id, 0, 1));

    // Negative clock skew clamps latency to 0.
    ASSERT_EQ(gate.request(tok, microsPoint(1500)), OfflineReplayTickRequestResult::Requested);
    ASSERT_TRUE(gate.claim(microsPoint(1400)).token.has_value());
    ASSERT_TRUE(gate.complete(tok.id, 1, 2));

    ASSERT_EQ(gate.request(tok, microsPoint(2000)), OfflineReplayTickRequestResult::Requested);
    ASSERT_TRUE(gate.claim(microsPoint(2750)).token.has_value());
    ASSERT_TRUE(gate.complete(tok.id, 2, 3));

    // Pacing counters survive end()/begin() cycles until taken.
    gate.end();
    ASSERT_TRUE(gate.begin());

    auto const pacing = gate.takePacing();
    EXPECT_EQ(pacing.requests, 3u);
    EXPECT_EQ(pacing.claims, 3u);
    EXPECT_EQ(pacing.claimLatencyMicros, 1000u);
    EXPECT_EQ(pacing.maxClaimLatencyMicros, 750u);

    auto const cleared = gate.takePacing();
    EXPECT_EQ(cleared.requests, 0u);
    EXPECT_EQ(cleared.claims, 0u);
    EXPECT_EQ(cleared.claimLatencyMicros, 0u);
    EXPECT_EQ(cleared.maxClaimLatencyMicros, 0u);
}

TEST(OfflineTickGateTest, TokenIdsRemainMonotonicAcrossEndAndBeginCycles) {
    OfflineTickGate gate;

    ASSERT_TRUE(gate.begin());
    OfflineReplayTickToken first{};
    ASSERT_EQ(gate.request(first, microsPoint(100)), OfflineReplayTickRequestResult::Requested);
    gate.end();

    ASSERT_TRUE(gate.begin());
    OfflineReplayTickToken second{};
    ASSERT_EQ(gate.request(second, microsPoint(200)), OfflineReplayTickRequestResult::Requested);
    ASSERT_TRUE(gate.claim(microsPoint(210)).token.has_value());
    ASSERT_TRUE(gate.complete(second.id, 1, 2));
    gate.end();

    ASSERT_TRUE(gate.begin());
    OfflineReplayTickToken third{};
    ASSERT_EQ(gate.request(third, microsPoint(300)), OfflineReplayTickRequestResult::Requested);

    EXPECT_EQ(first.id, 1u);
    EXPECT_EQ(second.id, 2u);
    EXPECT_EQ(third.id, 3u);
    EXPECT_LT(first.id, second.id);
    EXPECT_LT(second.id, third.id);
}

TEST(OfflineTickGateTest, HandClockStepsOnlyForGrantedOfflineTicks) {
    EXPECT_EQ(kOfflineHandClockStep, std::chrono::milliseconds{50});
    EXPECT_FALSE(shouldStepOfflineHandClock(false));
    EXPECT_TRUE(shouldStepOfflineHandClock(true));

    auto const now  = microsPoint(123'456);
    auto const last = offlineHandClockLastTime(now);
    EXPECT_EQ(last, microsPoint(73'456));
    EXPECT_EQ(std::chrono::duration_cast<std::chrono::nanoseconds>(now - last).count(), 50'000'000);
}

} // namespace
} // namespace playback::core::runtime

namespace playback::core::replay {
namespace {

TEST(ReplayHandPolicyTest, RefreshesSameStackAndSwapsOnlyAfterLowering) {
    ReplayHandArm arm{2};
    EXPECT_TRUE(arm.step(true, false, 2));
    EXPECT_EQ(arm.height(1.0f), 1.0f);
    EXPECT_FALSE(arm.step(false, false, 2));
    EXPECT_NEAR(arm.height(0.5f), 0.8f, 1e-6f);
    EXPECT_NEAR(arm.height(1.0f), 0.6f, 1e-6f);
    EXPECT_FALSE(arm.step(false, false, 2));
    EXPECT_NEAR(arm.height(1.0f), 0.2f, 1e-6f);
    EXPECT_TRUE(arm.step(false, false, 2));
    EXPECT_EQ(arm.height(1.0f), 0.0f);
    EXPECT_TRUE(arm.step(true, false, 2));
    EXPECT_NEAR(arm.height(0.5f), 0.2f, 1e-6f);
    EXPECT_NEAR(arm.height(1.0f), 0.4f, 1e-6f);
}

TEST(ReplayHandPolicyTest, SlotChangesLowerOnlyNonemptyHands) {
    ReplayHandArm arm{1};
    EXPECT_FALSE(arm.step(true, false, 3));
    EXPECT_EQ(arm.slot, 1);
    EXPECT_FALSE(arm.step(true, false, 3));
    EXPECT_TRUE(arm.step(true, false, 3));
    EXPECT_EQ(arm.slot, 3);
    arm.snap(1);
    EXPECT_EQ(arm.height(0.0f), 1.0f);
    EXPECT_TRUE(arm.step(true, true, 3));
    EXPECT_EQ(arm.slot, 1);
    EXPECT_EQ(arm.height(1.0f), 1.0f);
}

TEST(ReplayHandPolicyTest, SwayWrapsTurnsHoldsOnPauseAndSettles) {
    HandSwayState sway;
    stepHandSway(sway, &sway, 0, {179, 0});
    stepHandSway(sway, &sway, 1, {-179, -90});
    EXPECT_NEAR(sway.angleVel.x, 8.0f, 1e-5f);
    EXPECT_EQ(sway.angleVel.y, -50.0f);
    EXPECT_TRUE(sway.hand.x > 0 && sway.hand.y < 0);
    auto const before = sway.hand;
    stepHandSway(sway, &sway, 1, {});
    EXPECT_EQ(sway.hand.x, before.x);
    EXPECT_EQ(sway.rotation.x, -179.0f);
    for (int tick = 2; tick <= 100; ++tick) stepHandSway(sway, &sway, tick, {-179, -90});
    EXPECT_NEAR(sway.hand.x, 0.0f, 1e-5f);
    EXPECT_NEAR(sway.hand.y, 0.0f, 1e-5f);
}

TEST(ReplayHandPolicyTest, CapsElapsedTimeAndResetsOnDiscontinuity) {
    HandSwayState sway;
    stepHandSway(sway, &sway, 0, {});
    auto capped = sway;
    stepHandSway(capped, &sway, 4, {10, 0});
    stepHandSway(sway, &sway, 20, {10, 0});
    EXPECT_TRUE(sway.hand.x > 0);
    EXPECT_EQ(sway.hand.x, capped.hand.x);
    for (auto const tick : {41, 19}) {
        auto reset = sway;
        stepHandSway(reset, &sway, tick, {20, 0});
        EXPECT_EQ(reset.hand.x, 0.0f);
        EXPECT_EQ(reset.vel.x, 0.0f);
        EXPECT_EQ(reset.angleVel.x, 0.0f);
        EXPECT_EQ(reset.rotation.x, 20.0f);
    }
    stepHandSway(capped, &capped, 5, {});
    EXPECT_EQ(capped.hand.x, 0.0f);
    sway.invalidate();
    stepHandSway(sway, &sway, 21, {});
    EXPECT_EQ(sway.hand.x, 0.0f);
}

TEST(ReplayHandPolicyTest, ExcessiveSpeedClearsBothVelocityAxesOnly) {
    HandSwayState sway;
    stepHandSway(sway, &sway, 0, {});
    sway.vel = {2000, 1};
    stepHandSway(sway, &sway, 0.1L, {});
    EXPECT_EQ(sway.vel.x, 0.0f);
    EXPECT_EQ(sway.vel.y, 0.0f);
    EXPECT_TRUE(sway.hand.x > 0 && sway.hand.y > 0);
}

} // namespace
} // namespace playback::core::replay
