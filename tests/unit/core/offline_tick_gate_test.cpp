#include "playback/core/replay/OfflineTickGate.h"
#include "playback/core/replay/ReplayHandPolicy.h"
#include "playback/core/replay/ReplayPacketPolicy.h"
#include "playback/core/replay/ReplayScreenEffectPolicy.h"

#include <chrono>
#include <limits>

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

TEST(ReplayHandPolicyTest, HandSourceAndSlotPriority) {
    using Slot   = ReplayHandSlotSource;
    using Item   = ReplayHandItemSource;
    using Packet = ReplayHandPacketSource;
    EXPECT_EQ(resolveReplayHandSlotSource(true, true), Slot::Recorded);
    EXPECT_EQ(resolveReplayHandSlotSource(false, true), Slot::Recorded);
    EXPECT_EQ(resolveReplayHandSlotSource(true, false), Slot::Local);
    EXPECT_EQ(resolveReplayHandSlotSource(false, false), Slot::Remote);

    EXPECT_EQ(resolveReplayHandItemSource(true, true), Item::LocalInventory);
    EXPECT_EQ(resolveReplayHandItemSource(true, false), Item::LocalInventory);
    EXPECT_EQ(resolveReplayHandItemSource(false, true), Item::ObservedEquipment);
    EXPECT_EQ(resolveReplayHandItemSource(false, false), Item::RemoteInventory);

    EXPECT_EQ(resolveReplayHandPacketSource(false, true, false), Packet::Primary);
    EXPECT_EQ(resolveReplayHandPacketSource(false, false, true), Packet::Missing);
    EXPECT_EQ(resolveReplayHandPacketSource(true, true, true), Packet::Primary);
    EXPECT_EQ(resolveReplayHandPacketSource(true, false, true), Packet::OffhandCache);
    EXPECT_EQ(resolveReplayHandPacketSource(true, false, false), Packet::Missing);
}

TEST(ReplayHandPolicyTest, HotbarHeldWinsAndCacheFillsOnlyGaps) {
    auto const local = evaluateReplayHotbar(true, 4, 2);
    EXPECT_TRUE(local.selectionOnly);
    EXPECT_FALSE(local.cacheHeld);
    EXPECT_EQ(local.selected, 4);

    auto const below = evaluateReplayHotbar(false, -1, 4);
    EXPECT_FALSE(below.cacheHeld);
    EXPECT_EQ(below.selected, 0);
    auto const first = evaluateReplayHotbar(false, 0, 4);
    EXPECT_FALSE(first.selectionOnly);
    EXPECT_TRUE(first.cacheHeld);
    EXPECT_EQ(first.selected, 0);
    auto const last = evaluateReplayHotbar(false, std::nullopt, 8);
    EXPECT_TRUE(last.cacheHeld);
    EXPECT_EQ(last.selected, 8);
    auto const above = evaluateReplayHotbar(false, std::nullopt, 9);
    EXPECT_FALSE(above.cacheHeld);
    EXPECT_EQ(above.selected, 8);

    using Source = ReplayHotbarItemSource;
    // The held stack is authoritative even when it is air and the cache still has an item.
    EXPECT_EQ(resolveReplayHotbarItemSource(true, true, true), Source::HeldItem);
    EXPECT_EQ(resolveReplayHotbarItemSource(true, false, false), Source::HeldItem);
    EXPECT_EQ(resolveReplayHotbarItemSource(false, true, true), Source::EquipmentCache);
    EXPECT_EQ(resolveReplayHotbarItemSource(false, true, false), Source::RemoteInventory);
    EXPECT_EQ(resolveReplayHotbarItemSource(false, false, true), Source::RemoteInventory);
}

TEST(ReplayHandPolicyTest, HandTickRewindPauseAndCatchUp) {
    auto const check = [](ReplayHandTickPlan actual, ReplayHandTickPlan expected) {
        EXPECT_EQ(actual.snap, expected.snap);
        EXPECT_EQ(actual.tick, expected.tick);
        EXPECT_EQ(actual.steps, expected.steps);
        EXPECT_FLOAT_EQ(actual.partial, expected.partial);
    };
    check(evaluateReplayHandTicks(4, {-1, 1}, false, 8), {true, -1, 0, 1.0f});
    check(evaluateReplayHandTicks(4, {1, 0}, false, 8), {true, -1, 0, 1.0f});
    check(evaluateReplayHandTicks(-1, {0, 1}, false, 8), {true, 0, 0, 1.0f});
    check(evaluateReplayHandTicks(4, {9, 2}, true, 8), {true, 5, 0, 0.5f});
    check(evaluateReplayHandTicks(6, {5, 1}, false, 8), {true, 5, 0, 1.0f});

    constexpr auto fractional = evaluateReplayHandTicks(4, {17, 4}, false, 8);
    check(fractional, {false, 5, 1, 0.25f});
    check(evaluateReplayHandTicks(5, {17, 4}, false, 8), {false, 5, 0, 0.25f});
    check(evaluateReplayHandTicks(5, {5, 1}, false, 8), {false, 5, 0, 1.0f});

    check(evaluateReplayHandTicks(2, {10, 1}, false, 8), {false, 10, 8, 1.0f});
    check(evaluateReplayHandTicks(2, {11, 1}, false, 8), {true, 11, 0, 1.0f});
    check(evaluateReplayHandTicks(2, {22, 1}, false, 20), {false, 22, 20, 1.0f});
    check(evaluateReplayHandTicks(2, {23, 1}, false, 20), {true, 23, 0, 1.0f});
}

TEST(ReplayHandPolicyTest, HandPassSelectionCoversSleepSpectatorUseAndSwing) {
    constexpr HandPassSelectionInput ready{
        .subjectGameType     = 0,
        .hasSwingOffsets     = true,
        .swingSnapshotsValid = true,
        .sampleTimeValid     = true,
    };
    auto const idle = evaluateHandPassSelection(ready);
    EXPECT_FALSE(idle.hideHand);
    EXPECT_FALSE(idle.copyUsingItem);
    EXPECT_TRUE(idle.copySwing);
    EXPECT_FALSE(idle.resetHandAnimation);
    EXPECT_TRUE(evaluateHandPassSelection({.subjectSleeping = true}).hideHand);
    EXPECT_TRUE(evaluateHandPassSelection({.subjectGameType = 6}).hideHand);

    auto in                 = ready;
    in.subjectUsingItemFlag = true;
    EXPECT_TRUE(evaluateHandPassSelection(in).copyUsingItem);
    in.sameActor    = true;
    auto const self = evaluateHandPassSelection(in);
    EXPECT_FALSE(self.copyUsingItem);
    EXPECT_FALSE(self.copySwing);

    in                     = ready;
    in.borrowedUseDuration = 1;
    EXPECT_FALSE(evaluateHandPassSelection(in).copyUsingItem);
    in.hasBorrowedUse = true;
    EXPECT_TRUE(evaluateHandPassSelection(in).copyUsingItem);
    in.borrowedUseDuration = 0;
    EXPECT_FALSE(evaluateHandPassSelection(in).copyUsingItem);

    in                 = ready;
    in.hasSwingOffsets = false;
    EXPECT_FALSE(evaluateHandPassSelection(in).copySwing);
    in                     = ready;
    in.swingSnapshotsValid = false;
    EXPECT_FALSE(evaluateHandPassSelection(in).copySwing);
    in                    = ready;
    in.animContextChanged = true;
    EXPECT_TRUE(evaluateHandPassSelection(in).resetHandAnimation);
    in                 = ready;
    in.sampleTimeValid = false;
    EXPECT_TRUE(evaluateHandPassSelection(in).resetHandAnimation);
}

TEST(ReplayHandPolicyTest, SubjectSleepFadeAccumulatesOnlyOnTickAdvanceAndRespectsAllowFlag) {
    SubjectSleepFadeState state;
    int                   first{}, second{};
    stepSubjectSleepFade(state, &first, true, false, true, true, 10);
    EXPECT_FLOAT_EQ(state.sleepTicks, 1.0f);
    EXPECT_FLOAT_EQ(state.viewWeight, 1.0f);
    stepSubjectSleepFade(state, &first, true, false, true, true, 10);
    EXPECT_FLOAT_EQ(state.sleepTicks, 1.0f);
    stepSubjectSleepFade(state, &first, true, false, true, true, 15);
    EXPECT_FLOAT_EQ(state.sleepTicks, 2.0f);
    EXPECT_EQ(state.lastTick, 15);

    stepSubjectSleepFade(state, &first, true, false, true, true, 9);
    EXPECT_FLOAT_EQ(state.sleepTicks, 1.0f);
    stepSubjectSleepFade(state, &first, true, true, true, true, 10);
    EXPECT_FLOAT_EQ(state.sleepTicks, 2.0f);
    EXPECT_FLOAT_EQ(state.viewWeight, 0.0f);
    stepSubjectSleepFade(state, &second, true, false, true, true, 11);
    EXPECT_EQ(state.subject, &second);
    EXPECT_FLOAT_EQ(state.sleepTicks, 1.0f);
    EXPECT_FLOAT_EQ(state.viewWeight, 1.0f);

    stepSubjectSleepFade(state, &second, true, false, true, false, 12);
    EXPECT_EQ(state.subject, nullptr);
    EXPECT_EQ(state.lastTick, -1);
    EXPECT_FLOAT_EQ(state.sleepTicks, 0.0f);
    EXPECT_FLOAT_EQ(state.viewWeight, 0.0f);
}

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

TEST(ReplayScreenEffectPolicyTest, NauseaRequiresPresentEffectWithInfiniteDurationOrOverSixtyTicks) {
    EXPECT_FALSE(isNauseaEffectActive(false, -1));
    EXPECT_FALSE(isNauseaEffectActive(false, 61));
    EXPECT_FALSE(isNauseaEffectActive(true, -2));
    EXPECT_TRUE(isNauseaEffectActive(true, -1));
    EXPECT_FALSE(isNauseaEffectActive(true, 0));
    EXPECT_FALSE(isNauseaEffectActive(true, 60));
    EXPECT_TRUE(isNauseaEffectActive(true, 61));
}

TEST(ReplayScreenEffectPolicyTest, SampleFreshThroughFiveHundredMillisecondsUnlessExportExempt) {
    EXPECT_FALSE(isScreenEffectSampleFresh(1000, 999, false));
    EXPECT_TRUE(isScreenEffectSampleFresh(1000, 1000, false));
    EXPECT_TRUE(isScreenEffectSampleFresh(1000, 1500, false));
    EXPECT_FALSE(isScreenEffectSampleFresh(1000, 1501, false));
    EXPECT_TRUE(isScreenEffectSampleFresh(1000, 1501, true));
    EXPECT_TRUE(isScreenEffectSampleFresh(1000, 999, true));
}

TEST(ReplayScreenEffectPolicyTest, SleepVignetteRequiresFirstPersonFollowAndPositiveWeight) {
    EXPECT_FALSE(shouldRenderSleepVignette(false, false, 1.0f));
    EXPECT_FALSE(shouldRenderSleepVignette(true, true, 1.0f));
    EXPECT_FALSE(shouldRenderSleepVignette(true, false, -1.0f));
    EXPECT_FALSE(shouldRenderSleepVignette(true, false, 0.0f));
    EXPECT_TRUE(shouldRenderSleepVignette(true, false, 0.5f));
}

TEST(ReplayScreenEffectPolicyTest, PerspectiveToggleBlockedOnlyWithHooksAndFollow) {
    EXPECT_FALSE(shouldBlockTogglePerspective(false, false));
    EXPECT_FALSE(shouldBlockTogglePerspective(false, true));
    EXPECT_FALSE(shouldBlockTogglePerspective(true, false));
    EXPECT_TRUE(shouldBlockTogglePerspective(true, true));
    EXPECT_FALSE(shouldBlockTogglePerspective(true, true, true));
    EXPECT_TRUE(shouldBlockTogglePerspective(true, true, false));
    EXPECT_FALSE(shouldBlockTogglePerspective(true, false, true));
    EXPECT_FALSE(shouldBlockTogglePerspective(false, true, true));
}

TEST(ReplayScreenEffectPolicyTest, FreeCamFirstPersonAndFollowPerspectiveCycle) {
    EXPECT_FALSE(shouldForceFreeCamFirstPerson(false, false, false));
    EXPECT_FALSE(shouldForceFreeCamFirstPerson(false, false, true));
    EXPECT_FALSE(shouldForceFreeCamFirstPerson(true, true, false));
    EXPECT_FALSE(shouldForceFreeCamFirstPerson(true, true, true));
    EXPECT_TRUE(shouldForceFreeCamFirstPerson(true, false, false));
    EXPECT_FALSE(shouldForceFreeCamFirstPerson(true, false, true));

    EXPECT_EQ(nextFollowPerspective(0), 1);
    EXPECT_EQ(nextFollowPerspective(1), 2);
    EXPECT_EQ(nextFollowPerspective(2), 0);
    EXPECT_EQ(nextFollowPerspective(-1), 0);
    EXPECT_EQ(nextFollowPerspective(3), 0);
    EXPECT_EQ(nextFollowPerspective(99), 0);
}

TEST(ReplayScreenEffectPolicyTest, TransparentOverlayAllowsFollowOrHiddenExportExceptInThirdPerson) {
    EXPECT_FALSE(shouldApplyTransparentOverlay(false, false, false));
    EXPECT_TRUE(shouldApplyTransparentOverlay(true, false, false));
    EXPECT_TRUE(shouldApplyTransparentOverlay(false, true, false));
    EXPECT_TRUE(shouldApplyTransparentOverlay(true, true, false));
    EXPECT_FALSE(shouldApplyTransparentOverlay(false, false, true));
    EXPECT_FALSE(shouldApplyTransparentOverlay(true, false, true));
    EXPECT_FALSE(shouldApplyTransparentOverlay(false, true, true));
    EXPECT_FALSE(shouldApplyTransparentOverlay(true, true, true));
}

TEST(ReplayScreenEffectPolicyTest, ObserverCameraKeepsTargetWhileScopingOrUsingItem) {
    EXPECT_FALSE(shouldKeepObserverCameraTarget(false, false));
    EXPECT_TRUE(shouldKeepObserverCameraTarget(true, false));
    EXPECT_TRUE(shouldKeepObserverCameraTarget(false, true));
    EXPECT_TRUE(shouldKeepObserverCameraTarget(true, true));
}

TEST(ReplayScreenEffectPolicyTest, SubjectOverlaysRequireFollowAndSubjectCondition) {
    for (auto enabled : {shouldRenderSpyglassScope, shouldRenderFireOverlay, shouldRenderSuffocationOverlay}) {
        EXPECT_FALSE(enabled(false, false));
        EXPECT_FALSE(enabled(false, true));
        EXPECT_FALSE(enabled(true, false));
        EXPECT_TRUE(enabled(true, true));
    }
}

TEST(ReplayScreenEffectPolicyTest, SleepFadeClampsAtFiveSeconds) {
    EXPECT_EQ(computeSleepVignetteAlpha(-1), 0.0f);
    EXPECT_EQ(computeSleepVignetteAlpha(0), 0.0f);
    EXPECT_EQ(computeSleepVignetteAlpha(50), 0.4315f);
    EXPECT_EQ(computeSleepVignetteAlpha(100), 0.863f);
    EXPECT_EQ(computeSleepVignetteAlpha(101), 0.863f);
}

TEST(ReplayScreenEffectPolicyTest, PortalCapsElapsedTimeAndResetsOnRewind) {
    PortalDistortionState state;
    EXPECT_EQ(state.advance(1, false, false, true).level, 0.0f);
    EXPECT_EQ(state.advancePortal(20, false, true), 0.1f);
    auto const same = state.advance(20, false, false, true);
    EXPECT_EQ(same.level, 0.1f);
    EXPECT_EQ(same.rotation, 400.0f);
    EXPECT_NEAR(state.advancePortal(20.5L, false, false), 0.075f, 1e-6f);
    EXPECT_EQ(state.advancePortal(2, false, true), 0.0f);
    for (int i = 1; i <= 12; ++i) state.advancePortal(2 + i * 8, false, true);
    EXPECT_EQ(state.advancePortal(98, false, true), 1.0f);
    state.reset();
    EXPECT_EQ(state.advancePortal(99, false, true), 0.0f);
}

TEST(ReplayScreenEffectPolicyTest, NauseaFreezesPortalAndResidualWarpUsesMaximum) {
    PortalDistortionState state;
    state.advance(0, false, false, true);
    auto const nausea = state.advance(8, true, true, true);
    EXPECT_NEAR(nausea.level, 8 * 0.0066667f, 1e-6f);
    EXPECT_EQ(nausea.portalOverlay, 0.0f);
    EXPECT_EQ(nausea.rotation, 56.0f);
    EXPECT_EQ(state.advance(7, true, true, true).level, nausea.level);
    auto const fade = state.advance(8, true, false, true);
    EXPECT_NEAR(fade.level, nausea.level - 0.05f, 1e-6f);
    EXPECT_EQ(fade.portalOverlay, 0.0f);
    auto const resumed = state.advance(8, false, false, true);
    EXPECT_EQ(resumed.portalOverlay, 0.1f);
    EXPECT_EQ(resumed.level, resumed.portalOverlay);
    state.reset();
    EXPECT_EQ(state.advance(9, true, true, false).level, 0.0f);
    EXPECT_EQ(state.advance(10, false, false, false).level, 0.0f);
}

TEST(ReplayScreenEffectPolicyTest, FovRequiresAvailableFiniteDegreesInsideOpenRange) {
    EXPECT_EQ(selectReplayFov(false, 10, 70), 70.0f);
    EXPECT_EQ(selectReplayFov(true, 10, 70), 10.0f);
    using Limits = std::numeric_limits<float>;
    for (float fov : {1.0f, 179.0f, Limits::quiet_NaN(), Limits::infinity()}) {
        EXPECT_EQ(selectReplayFov(true, fov, 70), 70.0f);
    }
}

TEST(ReplayScreenEffectPolicyTest, PersonaPrefersLiveSkin) {
    EXPECT_EQ(selectSkinSource(true, true), SkinSource::LiveEntity);
    EXPECT_EQ(selectSkinSource(true, false), SkinSource::LiveEntity);
    EXPECT_EQ(selectSkinSource(false, true), SkinSource::PlayerListCache);
    EXPECT_EQ(selectSkinSource(false, false), SkinSource::None);
}

TEST(ReplayScreenEffectPolicyTest, MapBackfillTracksChangesPerHandIncludingReleaseAndSwap) {
    HeldMapBackfillTracker tracker;
    using Hands = HeldMapBackfillTracker::Hands;
    EXPECT_EQ(tracker.update(0, 7), (Hands{0, 7}));
    EXPECT_EQ(tracker.update(0, 7), Hands{});
    EXPECT_EQ(tracker.update(7, 0), (Hands{7, 0}));
    EXPECT_EQ(tracker.update(7, 7), (Hands{std::nullopt, 7}));
    EXPECT_EQ(tracker.update(std::nullopt, 7), Hands{});
    EXPECT_EQ(tracker.update(7, 7), (Hands{7, std::nullopt}));
    tracker.reset();
    EXPECT_EQ(tracker.update(7, 7), (Hands{7, 7}));
}

} // namespace
} // namespace playback::core::replay
