#include "playback/core/replay/ObserverReadbackPolicy.h"
#include "playback/core/replay/ObserverStateLease.h"
#include "playback/core/replay/PresentationTransitionPlan.h"
#include "playback/core/ui/OverlayFramePolicy.h"
#include "playback/game/caps/SessionCap.h"

#include "testing/test_framework.h"

namespace playback::core::replay {
namespace {

constexpr ObserverOwnerIdentity Owner{17, 0, 42, 0x1000};

ui::OverlayFrameDecision followFrame(ObserverReadbackResult const& readback) {
    game::SessionState session{};
    session.inWorld         = true;
    session.playerAvailable = true;
    session.gameType        = readback.logicalGameType;
    return ui::evaluateOverlayFramePolicy({
        .editorVisible    = true,
        .followActive     = true,
        .nonSpectatorMode = game::isNonSpectatorSession(session),
    });
}

TEST(ObserverPresentationContractTest, FirstPersonFollowDoesNotYieldSpectatorSession) {
    ObserverModeLease lease;
    lease.beginHud(Owner, 6);
    lease.beginHud(Owner, 0);
    lease.beginHand(Owner, 0);
    auto const readback = resolveLogicalObserverGameType(lease, Owner, 0, 1);
    EXPECT_EQ(readback.logicalGameType, 6);
    EXPECT_TRUE(readback.usedLeaseBaseline);
    EXPECT_FALSE(readback.staleLeaseDetected);
    auto const frame = followFrame(readback);
    EXPECT_FALSE(frame.nonSpectatorYield);
    EXPECT_TRUE(frame.editorOpen);
    EXPECT_TRUE(frame.cameraOverrideActive);
    lease.endHand(true);
    EXPECT_TRUE(lease.hudActive());
    EXPECT_EQ(resolveLogicalObserverGameType(lease, Owner, 0, 1).logicalGameType, 6);
}

TEST(ObserverPresentationContractTest, NonExplicitBaselineNeverFallsBackToSpoofedMode) {
    for (int32_t baseline : {-1, 5}) {
        ObserverModeLease lease;
        lease.beginHud(Owner, baseline);
        EXPECT_EQ(lease.logicalBaseline(Owner), baseline);
        auto const spectator = resolveLogicalObserverGameType(lease, Owner, 0, 6);
        EXPECT_TRUE(spectator.usedLeaseBaseline);
        EXPECT_EQ(spectator.logicalGameType, 6);
        auto const unknown = resolveLogicalObserverGameType(lease, Owner, 0, 5);
        EXPECT_TRUE(unknown.usedLeaseBaseline);
        EXPECT_EQ(unknown.logicalGameType, -1);
        EXPECT_FALSE(followFrame(unknown).nonSpectatorYield);
    }
}

TEST(ObserverPresentationContractTest, HandOnlyReentrantReadbackUsesOuterBaseline) {
    ObserverModeLease lease;
    lease.beginHand(Owner, 6);
    EXPECT_EQ(resolveLogicalObserverGameType(lease, Owner, 0, 1).logicalGameType, 6);
    lease.beginHand(Owner, 0);
    EXPECT_EQ(resolveLogicalObserverGameType(lease, Owner, 1, 0).logicalGameType, 6);
    lease.endHand(true);
    EXPECT_TRUE(lease.handActive());
    EXPECT_EQ(lease.logicalBaseline(Owner), 6);
    lease.endHand(false);
    EXPECT_FALSE(lease.handActive());
    EXPECT_TRUE(lease.handRestorePending());
    lease.beginHand(Owner, 0);
    EXPECT_EQ(lease.logicalBaseline(Owner), 6);
    lease.endHand(false);
    lease.markHandRestored();
    EXPECT_FALSE(lease.hasAnyLease());
    EXPECT_FALSE(lease.logicalBaseline(Owner).has_value());
}

TEST(ObserverPresentationContractTest, OwnerMismatchAndPointerReuseInvalidateLease) {
    constexpr ObserverOwnerIdentity replacements[]{
        {18, 0, 42, 0x1000},
        {17, 1, 42, 0x1000},
        {17, 0, 43, 0x1000},
        {17, 0, 42, 0x2000},
        {},
    };
    for (auto const& current : replacements) {
        ObserverModeLease lease;
        lease.beginHud(Owner, 6);
        EXPECT_FALSE(lease.discardIfOwnerChanged(Owner));
        EXPECT_FALSE(lease.logicalBaseline(current).has_value());
        auto const readback = resolveLogicalObserverGameType(lease, current, 1, 6);
        EXPECT_TRUE(readback.staleLeaseDetected);
        EXPECT_FALSE(readback.usedLeaseBaseline);
        EXPECT_EQ(readback.logicalGameType, 1);
        EXPECT_TRUE(lease.discardIfOwnerChanged(current));
        EXPECT_FALSE(lease.hasAnyLease());
    }
}

TEST(ObserverPresentationContractTest, RealModeChangeStillYields) {
    ObserverModeLease lease;
    lease.beginHud(Owner, 6);
    lease.endHud();
    auto const readback = resolveLogicalObserverGameType(lease, Owner, 0, 6);
    EXPECT_FALSE(readback.usedLeaseBaseline);
    EXPECT_FALSE(readback.staleLeaseDetected);
    EXPECT_EQ(readback.logicalGameType, 0);
    auto const frame = followFrame(readback);
    EXPECT_TRUE(frame.nonSpectatorYield);
    EXPECT_FALSE(frame.editorOpen);
    EXPECT_FALSE(frame.cameraOverrideActive);
}

TEST(ObserverPresentationContractTest, RestoreExhaustionProtectsLogicalBaseline) {
    EXPECT_EQ(evaluateRestoreRetry(2, 3, false), RestoreRetryAction::Retry);
    EXPECT_EQ(evaluateRestoreRetry(3, 3, false), RestoreRetryAction::KeepLeaseAfterExhaustion);
    EXPECT_EQ(evaluateRestoreRetry(3, 3, true), RestoreRetryAction::Complete);

    ObserverModeLease lease;
    lease.beginHud(Owner, 6);
    lease.endHud(false);
    EXPECT_TRUE(lease.hudActive());
    EXPECT_TRUE(lease.restoreExhausted());
    EXPECT_EQ(resolveLogicalObserverGameType(lease, Owner, 0, 1).logicalGameType, 6);
    lease.endHud();
    EXPECT_FALSE(lease.restoreExhausted());

    lease.beginHand(Owner, 6);
    lease.endHand(false);
    lease.markRestoreExhausted();
    EXPECT_TRUE(lease.handRestorePending());
    EXPECT_TRUE(lease.restoreExhausted());
    EXPECT_EQ(resolveLogicalObserverGameType(lease, Owner, 0, 1).logicalGameType, 6);
    lease.markHandRestored();
    EXPECT_FALSE(lease.hasAnyLease());
    EXPECT_FALSE(lease.restoreExhausted());
}

TEST(ObserverPresentationContractTest, PresentationTransitionDefersServerCancelUntilCommit) {
    auto const replacement = evaluatePresentationTransition({
        .restoreAndCancel  = true,
        .nativeFreeMode    = true,
        .hasActiveBaseline = true,
        .hasPreviousMirror = true,
    });
    EXPECT_TRUE(replacement.restoreBeforeApply);
    EXPECT_FALSE(replacement.cancelServerObserverBeforeApply);
    EXPECT_TRUE(replacement.cancelServerObserverOnCommit);
    EXPECT_TRUE(replacement.rollbackReplaysPrevious);

    auto const follow = evaluatePresentationTransition({.restoreAndCancel = true});
    EXPECT_FALSE(follow.restoreBeforeApply);
    EXPECT_FALSE(follow.cancelServerObserverBeforeApply);
    EXPECT_FALSE(follow.cancelServerObserverOnCommit);
    EXPECT_FALSE(follow.rollbackReplaysPrevious);
    EXPECT_FALSE(evaluatePresentationTransition({.nativeFreeMode = true}).cancelServerObserverOnCommit);

    auto const clear = evaluatePresentationTransition({.emptyTarget = true, .restoreAndCancel = true});
    EXPECT_FALSE(clear.clearCameraUndoBeforeRestore);
    EXPECT_TRUE(clear.restoreBeforeApply);
    EXPECT_TRUE(clear.cancelServerObserverBeforeApply);
    EXPECT_FALSE(clear.cancelServerObserverOnCommit);
    auto const park = evaluatePresentationTransition({.emptyTarget = true});
    EXPECT_TRUE(park.clearCameraUndoBeforeRestore);
    EXPECT_TRUE(park.restoreBeforeApply);
    EXPECT_FALSE(park.cancelServerObserverBeforeApply);
}

} // namespace
} // namespace playback::core::replay
