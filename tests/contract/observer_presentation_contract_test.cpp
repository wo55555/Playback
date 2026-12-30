#include "playback/core/replay/ObserverReadbackPolicy.h"
#include "playback/core/replay/ObserverStateLease.h"
#include "playback/core/replay/SimulationModePolicy.h"
#include "playback/core/ui/OverlayFramePolicy.h"
#include "playback/game/caps/SessionCap.h"

#include <array>
#include <cmath>
#include <limits>
#include <optional>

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
        .nonSpectatorMode = playback::core::replay::isNonSpectatorSession(session),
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

TEST(ObserverPresentationContractTest, HealthClampAppliesOnlyToLiveMirrorNotRestore) {
    using Mode = ObserverHudAttributeWriteMode;
    for (float value : {0.0f, 0.5f}) {
        EXPECT_FLOAT_EQ(clampObserverHudAttributeValue(true, value, Mode::LiveMirror), 1.0f);
        EXPECT_FLOAT_EQ(clampObserverHudAttributeValue(true, value, Mode::RestoreBaseline), value);
        EXPECT_FLOAT_EQ(clampObserverHudAttributeValue(false, value, Mode::LiveMirror), value);
        EXPECT_FLOAT_EQ(clampObserverHudAttributeValue(false, value, Mode::RestoreBaseline), value);
    }
    EXPECT_FLOAT_EQ(clampObserverHudAttributeValue(true, 12.0f, Mode::LiveMirror), 12.0f);
    constexpr float nan = std::numeric_limits<float>::quiet_NaN();
    EXPECT_FLOAT_EQ(clampObserverHudAttributeValue(true, nan, Mode::LiveMirror), 1.0f);
    EXPECT_TRUE(std::isnan(clampObserverHudAttributeValue(true, nan, Mode::RestoreBaseline)));
    EXPECT_TRUE(std::isnan(clampObserverHudAttributeValue(false, nan, Mode::LiveMirror)));
    EXPECT_TRUE(std::isnan(clampObserverHudAttributeValue(false, nan, Mode::RestoreBaseline)));
}

TEST(ObserverPresentationContractTest, MirrorReuseActionAndBaselineDiscardMatrix) {
    using Reuse  = ObserverMirrorReuseInput;
    using Action = ObserverMirrorReuseAction;
    constexpr Reuse matches{true, true, true, true, true};
    EXPECT_EQ(evaluateObserverMirrorReuse(matches), Action::ReuseAndDiff);
    for (auto field : {
             &Reuse::ownerMatches,
             &Reuse::subjectMatches,
             &Reuse::recorderMatches,
             &Reuse::skinFlagMatches,
             &Reuse::hudFlagMatches,
         }) {
        auto mismatch   = matches;
        mismatch.*field = false;
        EXPECT_EQ(evaluateObserverMirrorReuse(mismatch), Action::FullRestoreThenApply);
    }

    using Baseline = ObserverBaselineDiscardInput;
    constexpr Baseline saved{true, true, true, true, true, true, true};
    EXPECT_FALSE(shouldDiscardObserverBaseline(saved));
    EXPECT_FALSE(shouldDiscardObserverBaseline({.livePlayerPresent = true}));
    for (auto field : {
             &Baseline::livePlayerPresent,
             &Baseline::savedPlayerTokenMatches,
             &Baseline::savedHudLocalIdMatches,
             &Baseline::leaseOwnerMatches,
         }) {
        auto stale   = saved;
        stale.*field = false;
        EXPECT_TRUE(shouldDiscardObserverBaseline(stale));
    }
}

TEST(ObserverPresentationContractTest, HudApplyAndRestoreOrderContract) {
    using Step = ObserverHudStep;
    constexpr std::array apply{
        Step::Mode, Step::Skin, Step::Offhand, Step::Air, Step::HotbarAndSelection, Step::Armor, Step::Attributes,
    };
    constexpr std::array restore{
        Step::Mode, Step::Air, Step::HotbarAndSelection, Step::Offhand, Step::Armor, Step::Attributes, Step::Skin,
    };
    EXPECT_EQ(kObserverHudApplyOrder, apply);
    EXPECT_EQ(kObserverHudRestoreOrder, restore);
}

TEST(ObserverPresentationContractTest, EquipmentOverrideAndSubjectReset) {
    using Action = ObserverEquipmentAction;
    EXPECT_EQ(evaluateObserverArmor(false, true, false, true, true), Action::Restore);
    EXPECT_EQ(evaluateObserverArmor(true, false, false, true, true), Action::Keep);
    EXPECT_EQ(evaluateObserverArmor(true, true, true, false, false), Action::Keep);
    EXPECT_EQ(evaluateObserverArmor(true, true, false, false, false), Action::Apply);
    EXPECT_EQ(evaluateObserverArmor(true, true, true, true, false), Action::Apply);
    EXPECT_EQ(evaluateObserverArmor(true, true, true, false, true), Action::Apply);

    EXPECT_EQ(evaluateObserverAttributes(false, true), Action::Restore);
    EXPECT_EQ(evaluateObserverAttributes(true, false), Action::Keep);
    EXPECT_EQ(evaluateObserverAttributes(true, true), Action::Apply);
    EXPECT_FALSE(shouldResetObserverAttributes(0, 42));
    EXPECT_FALSE(shouldResetObserverAttributes(42, 42));
    EXPECT_TRUE(shouldResetObserverAttributes(42, 43));
    EXPECT_TRUE(shouldResetObserverAttributes(42, 0));

    EXPECT_EQ(evaluateObserverOffhand(false, false), Action::Keep);
    EXPECT_EQ(evaluateObserverOffhand(true, false), Action::Keep);
    EXPECT_EQ(evaluateObserverOffhand(true, true), Action::Apply);
    EXPECT_EQ(evaluateObserverOffhand(false, true), Action::Restore);
}

TEST(ObserverPresentationContractTest, DimensionRetentionAndRestoreBudget) {
    auto const changed = evaluateObserverDimension(true, true, true, true, false, false);
    EXPECT_TRUE(changed.rebindGuard);
    EXPECT_TRUE(changed.discardPlayer);
    EXPECT_TRUE(changed.retainSessionBaselines);
    auto const unleased = evaluateObserverDimension(true, true, false, true, false, false);
    EXPECT_TRUE(unleased.rebindGuard);
    EXPECT_FALSE(unleased.discardPlayer);
    EXPECT_TRUE(unleased.retainSessionBaselines);
    for (auto const& stable : {
             evaluateObserverDimension(false, true, true, true, false, false),
             evaluateObserverDimension(true, false, true, true, false, false),
         }) {
        EXPECT_FALSE(stable.rebindGuard);
        EXPECT_FALSE(stable.discardPlayer);
        EXPECT_FALSE(stable.retainSessionBaselines);
    }
    EXPECT_FALSE(evaluateObserverDimension(true, true, true, false, false, false).retainSessionBaselines);
    EXPECT_FALSE(evaluateObserverDimension(true, true, true, true, true, false).retainSessionBaselines);
    EXPECT_FALSE(evaluateObserverDimension(true, true, true, true, false, true).retainSessionBaselines);

    EXPECT_EQ(kObserverRestoreBudget, 3u);
    auto const first = evaluateObserverRestore(0, true, true, false, true, true);
    EXPECT_EQ(first.attempts, 1u);
    EXPECT_TRUE(first.defer);
    EXPECT_FALSE(first.keepLease);
    EXPECT_FALSE(first.markExhausted);
    EXPECT_FALSE(first.keepGuard);
    auto const second = evaluateObserverRestore(first.attempts, true, true, false, true, true);
    EXPECT_EQ(second.attempts, 2u);
    EXPECT_TRUE(second.defer);
    auto const exhausted = evaluateObserverRestore(second.attempts, true, true, false, true, true);
    EXPECT_EQ(exhausted.attempts, 3u);
    EXPECT_FALSE(exhausted.defer);
    EXPECT_TRUE(exhausted.keepLease);
    EXPECT_TRUE(exhausted.markExhausted);
    EXPECT_TRUE(exhausted.keepGuard);

    auto const closing = evaluateObserverRestore(0, true, true, true, true, true);
    EXPECT_EQ(closing.attempts, 1u);
    EXPECT_FALSE(closing.defer);
    EXPECT_TRUE(closing.keepLease);
    EXPECT_FALSE(closing.markExhausted);
    EXPECT_TRUE(closing.keepGuard);
    auto const complete = evaluateObserverRestore(2, false, true, false, true, false);
    EXPECT_EQ(complete.attempts, 2u);
    EXPECT_FALSE(complete.defer);
    EXPECT_TRUE(complete.keepLease);
    EXPECT_FALSE(complete.markExhausted);
    EXPECT_FALSE(complete.keepGuard);
    for (auto const& released : {
             evaluateObserverRestore(0, true, false, false, true, true),
             evaluateObserverRestore(2, true, true, false, false, true),
         }) {
        EXPECT_FALSE(released.defer);
        EXPECT_FALSE(released.keepLease);
        EXPECT_FALSE(released.markExhausted);
        EXPECT_FALSE(released.keepGuard);
    }
}

TEST(ObserverPresentationContractTest, PartialRestoreAndRollbackOnce) {
    using Reuse  = ObserverMirrorReuseAction;
    using Action = ObserverPreApplyAction;
    EXPECT_EQ(evaluateObserverPreApply(false, Reuse::ReuseAndDiff), Action::ResetHudMode);
    EXPECT_EQ(evaluateObserverPreApply(false, Reuse::FullRestoreThenApply), Action::ResetHudMode);
    EXPECT_EQ(evaluateObserverPreApply(true, Reuse::ReuseAndDiff), Action::RestoreOverrides);
    EXPECT_EQ(evaluateObserverPreApply(true, Reuse::FullRestoreThenApply), Action::RestoreWorld);

    using Step = ObserverPresentationRestoreStep;
    constexpr std::array restore{
        Step::Preview, Step::Camera, Step::World, Step::Undo, Step::Perspective, Step::Hud,
        Step::Subject, Step::Visibility, Step::Environment, Step::Presentation, Step::Baseline,
    };
    EXPECT_EQ(kObserverPresentationRestoreOrder, restore);

    auto const plan = evaluatePresentationTransition({
        .restoreAndCancel  = true,
        .nativeFreeMode    = true,
        .hasActiveBaseline = true,
        .hasPreviousMirror = true,
    });
    EXPECT_TRUE(shouldReplayObserverRollback(plan, true, true, false));
    EXPECT_FALSE(shouldReplayObserverRollback(plan, false, true, false));
    EXPECT_FALSE(shouldReplayObserverRollback(plan, true, false, false));
    EXPECT_FALSE(shouldReplayObserverRollback(plan, true, true, true));
    EXPECT_FALSE(shouldReplayObserverRollback({}, true, true, false));
    EXPECT_TRUE(shouldCommitObserverCancel(plan, false));
    EXPECT_FALSE(shouldCommitObserverCancel(plan, true));
    EXPECT_FALSE(shouldCommitObserverCancel({}, false));
}

TEST(ObserverPresentationContractTest, ObserverVisualAndClockMatrix) {
    auto const firstPerson = evaluateObserverVisuals(true, false, false, false, true, false);
    EXPECT_TRUE(firstPerson.hideSubject);
    EXPECT_FALSE(firstPerson.hideHud);
    EXPECT_TRUE(firstPerson.driveHud);
    auto const thirdPerson = evaluateObserverVisuals(true, true, true, false, true, false);
    EXPECT_FALSE(thirdPerson.hideSubject);
    EXPECT_TRUE(thirdPerson.hideHud);
    EXPECT_FALSE(thirdPerson.driveHud);
    auto const baseline = evaluateObserverVisuals(false, false, false, true, true, true);
    EXPECT_FALSE(baseline.hideSubject);
    EXPECT_TRUE(baseline.hideHud);
    EXPECT_FALSE(baseline.driveHud);
    EXPECT_FALSE(evaluateObserverVisuals(true, false, false, false, false, false).driveHud);
    EXPECT_TRUE(evaluateObserverVisuals(false, false, true, false, true, false).driveHud);
    EXPECT_FALSE(evaluateObserverVisuals(false, false, false, false, true, true).driveHud);

    auto const fallback = evaluateObserverWorldClock(true, std::nullopt, 6000, false, std::nullopt);
    EXPECT_TRUE(fallback.publish);
    EXPECT_EQ(fallback.time, 6000);
    EXPECT_TRUE(fallback.running);
    EXPECT_FLOAT_EQ(fallback.partial, 0.f);
    auto const paused = evaluateObserverWorldClock(true, 0, 6000, true, 0.25f);
    EXPECT_TRUE(paused.publish);
    EXPECT_EQ(paused.time, 0);
    EXPECT_FALSE(paused.running);
    EXPECT_FLOAT_EQ(paused.partial, 0.25f);
    auto const inactive = evaluateObserverWorldClock(false, 12000, 6000, false, 0.5f);
    EXPECT_FALSE(inactive.publish);
    EXPECT_EQ(inactive.time, 12000);
    EXPECT_TRUE(inactive.running);
    EXPECT_FLOAT_EQ(inactive.partial, 0.5f);
}

TEST(ObserverPresentationContractTest, PresentationEmptyTargetIncludesHandPassAndEnvFields) {
    using Input = PresentationEmptyTargetInput;
    constexpr Input clean{.nativeFree = true};
    EXPECT_TRUE(isPresentationEmptyTarget(clean));
    for (auto field : {
             &Input::nativeFree,
             &Input::hasCameraPose,
             &Input::thirdPerson,
             &Input::hasObserverTarget,
             &Input::mirrorSkin,
             &Input::mirrorHud,
             &Input::hasSceneFilter,
             &Input::hasHiddenRuntimeIds,
             &Input::hideSubject,
             &Input::hideHud,
             &Input::firstPersonHandsVisible,
             &Input::pauseParticleAging,
             &Input::screenPreview,
             &Input::hasHandPass,
             &Input::needsEnvBaseline,
             &Input::hasSolidSky,
             &Input::disableFog,
             &Input::hasPartialTickOverride,
         }) {
        auto target   = clean;
        target.*field = !(clean.*field);
        EXPECT_FALSE(isPresentationEmptyTarget(target));
    }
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
