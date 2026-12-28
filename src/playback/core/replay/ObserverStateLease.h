#pragma once

#include <array>
#include <cstdint>
#include <optional>

namespace playback::core::replay {

struct ObserverOwnerIdentity {
    uint64_t  sessionId{};
    int32_t   dimensionId{};
    uint64_t  localRuntimeId{};
    uintptr_t playerToken{};

    [[nodiscard]] constexpr bool valid() const noexcept {
        return sessionId != 0 && localRuntimeId != 0 && playerToken != 0;
    }

    [[nodiscard]] constexpr bool matches(ObserverOwnerIdentity const& other) const noexcept {
        return valid() && sessionId == other.sessionId && dimensionId == other.dimensionId
            && localRuntimeId == other.localRuntimeId && playerToken == other.playerToken;
    }
};

class ObserverModeLease {
public:
    [[nodiscard]] constexpr bool hasAnyLease() const noexcept {
        return mHudActive || handActive() || mHandRestorePending;
    }
    [[nodiscard]] constexpr ObserverOwnerIdentity const& owner() const noexcept { return mOwner; }
    [[nodiscard]] constexpr bool hudActive() const noexcept { return mHudActive; }
    [[nodiscard]] constexpr bool handActive() const noexcept { return mHandDepth != 0; }
    [[nodiscard]] constexpr bool handRestorePending() const noexcept { return mHandRestorePending; }
    [[nodiscard]] constexpr bool restoreExhausted() const noexcept { return mRestoreExhausted; }

    constexpr void reset() noexcept { *this = {}; }

    constexpr bool discardIfOwnerChanged(ObserverOwnerIdentity const& current) noexcept {
        if (!hasAnyLease() || mOwner.matches(current)) return false;
        reset();
        return true;
    }

    constexpr bool beginHud(ObserverOwnerIdentity const& owner, int32_t rawMode) noexcept {
        discardIfOwnerChanged(owner);
        if (!owner.valid()) return false;
        if (!mHudActive) {
            mOwner       = owner;
            mHudBaseline = hasAnyLease() ? mHandBaseline : rawMode;
            mHudActive   = true;
        }
        return true;
    }

    constexpr void endHud(bool restoredOk = true) noexcept {
        if (!mHudActive) return;
        if (!restoredOk) {
            markRestoreExhausted();
            return;
        }
        mHudActive   = false;
        mHudBaseline = -1;
        if (!hasAnyLease()) reset();
    }

    // Publish the outer baseline before the native setter can re-enter session readback.
    constexpr bool beginHand(ObserverOwnerIdentity const& owner, int32_t rawMode) noexcept {
        discardIfOwnerChanged(owner);
        if (!owner.valid()) return false;
        mOwner = owner;
        if (!handActive() && !mHandRestorePending) mHandBaseline = mHudActive ? mHudBaseline : rawMode;
        ++mHandDepth;
        return true;
    }

    constexpr void endHand(bool restoredOk) noexcept {
        if (!handActive() || --mHandDepth != 0) return;
        if (restoredOk) markHandRestored();
        else mHandRestorePending = true;
    }

    constexpr void markHandRestored() noexcept {
        mHandRestorePending = false;
        if (!handActive()) mHandBaseline = -1;
        if (!hasAnyLease()) reset();
    }

    constexpr void markRestoreExhausted() noexcept { mRestoreExhausted = hasAnyLease(); }

    [[nodiscard]] constexpr std::optional<int32_t> logicalBaseline(ObserverOwnerIdentity const& current) const noexcept {
        if (!hasAnyLease() || !mOwner.matches(current)) return std::nullopt;
        return mHudActive ? mHudBaseline : mHandBaseline;
    }

private:
    ObserverOwnerIdentity mOwner{};
    bool                  mHudActive{};
    int32_t               mHudBaseline{-1};
    unsigned              mHandDepth{};
    int32_t               mHandBaseline{-1};
    bool                  mHandRestorePending{};
    bool                  mRestoreExhausted{};
};

enum class RestoreRetryAction { Complete, Retry, KeepLeaseAfterExhaustion };

[[nodiscard]] constexpr RestoreRetryAction evaluateRestoreRetry(
    unsigned attempts, unsigned maxAttempts, bool succeeded
) noexcept {
    if (succeeded) return RestoreRetryAction::Complete;
    return attempts < maxAttempts ? RestoreRetryAction::Retry : RestoreRetryAction::KeepLeaseAfterExhaustion;
}

struct ObserverDimensionPlan {
    bool rebindGuard{};
    bool discardPlayer{};
    bool retainSessionBaselines{};
};

[[nodiscard]] constexpr ObserverDimensionPlan evaluateObserverDimension(
    bool sameLiveSession, bool dimensionChanged, bool leaseActive, bool dimensionOnly, bool pending, bool closing
) noexcept {
    bool const changed = sameLiveSession && dimensionChanged;
    return {changed, changed && leaseActive, changed && dimensionOnly && !pending && !closing};
}

inline constexpr unsigned kObserverRestoreBudget = 3;

struct ObserverRestorePlan {
    unsigned attempts{};
    bool     defer{};
    bool     keepLease{};
    bool     markExhausted{};
    bool     keepGuard{};
};

[[nodiscard]] constexpr ObserverRestorePlan evaluateObserverRestore(
    unsigned attempts, bool pending, bool live, bool closing, bool lease, bool player
) noexcept {
    if (pending) ++attempts;
    auto const retry = evaluateRestoreRetry(attempts, kObserverRestoreBudget, !pending);
    if (retry == RestoreRetryAction::Retry && live && !closing) return {.attempts = attempts, .defer = true};
    bool const keepLease = live && lease;
    return {
        .attempts      = attempts,
        .keepLease     = keepLease,
        .markExhausted = keepLease && retry == RestoreRetryAction::KeepLeaseAfterExhaustion,
        .keepGuard     = keepLease && player,
    };
}

enum class ObserverEquipmentAction : std::uint8_t { Keep, Apply, Restore };

[[nodiscard]] constexpr ObserverEquipmentAction evaluateObserverArmor(
    bool hasPayload, bool changed, bool hasNativeInventory, bool hasOwnPayload, bool hasBaseline
) noexcept {
    if (!hasPayload) return ObserverEquipmentAction::Restore;
    if (changed && (!hasNativeInventory || hasOwnPayload || hasBaseline)) return ObserverEquipmentAction::Apply;
    return ObserverEquipmentAction::Keep;
}

[[nodiscard]] constexpr ObserverEquipmentAction evaluateObserverAttributes(bool hasRewritten, bool changed) noexcept {
    if (!hasRewritten) return ObserverEquipmentAction::Restore;
    return changed ? ObserverEquipmentAction::Apply : ObserverEquipmentAction::Keep;
}

[[nodiscard]] constexpr bool shouldResetObserverAttributes(std::uint64_t previous, std::uint64_t next) noexcept {
    return previous != 0 && previous != next;
}

[[nodiscard]] constexpr ObserverEquipmentAction evaluateObserverOffhand(bool hasTarget, bool hasBaseline) noexcept {
    if (!hasBaseline) return ObserverEquipmentAction::Keep;
    return hasTarget ? ObserverEquipmentAction::Apply : ObserverEquipmentAction::Restore;
}

enum class ObserverHudAttributeWriteMode : std::uint8_t { LiveMirror, RestoreBaseline };

[[nodiscard]] constexpr float clampObserverHudAttributeValue(
    bool isHealth, float value, ObserverHudAttributeWriteMode mode
) noexcept {
    if (!isHealth || mode != ObserverHudAttributeWriteMode::LiveMirror) return value;
    return value >= 1.0f ? value : 1.0f;
}

enum class ObserverHudStep : std::uint8_t { Mode, Skin, Offhand, Air, HotbarAndSelection, Armor, Attributes };

inline constexpr std::array<ObserverHudStep, 7> kObserverHudApplyOrder{
    ObserverHudStep::Mode,
    ObserverHudStep::Skin,
    ObserverHudStep::Offhand,
    ObserverHudStep::Air,
    ObserverHudStep::HotbarAndSelection,
    ObserverHudStep::Armor,
    ObserverHudStep::Attributes,
};

inline constexpr std::array<ObserverHudStep, 7> kObserverHudRestoreOrder{
    ObserverHudStep::Mode,
    ObserverHudStep::Air,
    ObserverHudStep::HotbarAndSelection,
    ObserverHudStep::Offhand,
    ObserverHudStep::Armor,
    ObserverHudStep::Attributes,
    ObserverHudStep::Skin,
};

enum class ObserverPresentationRestoreStep : std::uint8_t {
    Preview, Camera, World, Undo, Perspective, Hud, Subject, Visibility, Environment, Presentation, Baseline,
};

inline constexpr std::array<ObserverPresentationRestoreStep, 11> kObserverPresentationRestoreOrder{
    ObserverPresentationRestoreStep::Preview,
    ObserverPresentationRestoreStep::Camera,
    ObserverPresentationRestoreStep::World,
    ObserverPresentationRestoreStep::Undo,
    ObserverPresentationRestoreStep::Perspective,
    ObserverPresentationRestoreStep::Hud,
    ObserverPresentationRestoreStep::Subject,
    ObserverPresentationRestoreStep::Visibility,
    ObserverPresentationRestoreStep::Environment,
    ObserverPresentationRestoreStep::Presentation,
    ObserverPresentationRestoreStep::Baseline,
};

struct ObserverMirrorReuseInput {
    bool ownerMatches{};
    bool subjectMatches{};
    bool recorderMatches{};
    bool skinFlagMatches{};
    bool hudFlagMatches{};
};

enum class ObserverMirrorReuseAction : std::uint8_t { ReuseAndDiff, FullRestoreThenApply };

[[nodiscard]] constexpr ObserverMirrorReuseAction
evaluateObserverMirrorReuse(ObserverMirrorReuseInput const& in) noexcept {
    if (in.ownerMatches && in.subjectMatches && in.recorderMatches && in.skinFlagMatches && in.hudFlagMatches)
        return ObserverMirrorReuseAction::ReuseAndDiff;
    return ObserverMirrorReuseAction::FullRestoreThenApply;
}

enum class ObserverPreApplyAction : std::uint8_t { ResetHudMode, RestoreOverrides, RestoreWorld };

[[nodiscard]] constexpr ObserverPreApplyAction evaluateObserverPreApply(
    bool restoreBeforeApply, ObserverMirrorReuseAction reuse
) noexcept {
    if (!restoreBeforeApply) return ObserverPreApplyAction::ResetHudMode;
    return reuse == ObserverMirrorReuseAction::ReuseAndDiff ? ObserverPreApplyAction::RestoreOverrides
                                                           : ObserverPreApplyAction::RestoreWorld;
}

struct ObserverBaselineDiscardInput {
    bool livePlayerPresent{};
    bool hasSavedPlayer{};
    bool savedPlayerTokenMatches{};
    bool hasSavedHud{};
    bool savedHudLocalIdMatches{};
    bool leaseActive{};
    bool leaseOwnerMatches{};
};

[[nodiscard]] constexpr bool shouldDiscardObserverBaseline(ObserverBaselineDiscardInput const& in) noexcept {
    return !in.livePlayerPresent || (in.hasSavedPlayer && !in.savedPlayerTokenMatches)
        || (in.hasSavedHud && !in.savedHudLocalIdMatches) || (in.leaseActive && !in.leaseOwnerMatches);
}

struct PresentationEmptyTargetInput {
    bool nativeFree{};
    bool hasCameraPose{};
    bool thirdPerson{};
    bool hasObserverTarget{};
    bool mirrorSkin{};
    bool mirrorHud{};
    bool hasSceneFilter{};
    bool hasHiddenRuntimeIds{};
    bool hideSubject{};
    bool hideHud{};
    bool firstPersonHandsVisible{true};
    bool pauseParticleAging{};
    bool screenPreview{};
    bool hasHandPass{};
    bool needsEnvBaseline{};
    bool hasSolidSky{};
    bool disableFog{};
    bool hasPartialTickOverride{};
};

[[nodiscard]] constexpr bool isPresentationEmptyTarget(PresentationEmptyTargetInput const& in) noexcept {
    return in.nativeFree && !in.hasCameraPose && !in.thirdPerson && !in.hasObserverTarget && !in.mirrorSkin
        && !in.mirrorHud && !in.hasSceneFilter && !in.hasHiddenRuntimeIds && !in.hideSubject && !in.hideHud
        && in.firstPersonHandsVisible && !in.pauseParticleAging && !in.screenPreview && !in.hasHandPass
        && !in.needsEnvBaseline && !in.hasSolidSky && !in.disableFog && !in.hasPartialTickOverride;
}

struct PresentationTransitionInput {
    bool emptyTarget{};
    bool restoreAndCancel{};
    bool nativeFreeMode{};
    bool hasActiveBaseline{};
    bool hasPreviousMirror{};
};

struct PresentationTransitionPlan {
    bool clearCameraUndoBeforeRestore{};
    bool restoreBeforeApply{};
    bool cancelServerObserverBeforeApply{};
    bool cancelServerObserverOnCommit{};
    bool rollbackReplaysPrevious{};
};

[[nodiscard]] constexpr PresentationTransitionPlan evaluatePresentationTransition(
    PresentationTransitionInput const& in
) noexcept {
    if (in.emptyTarget) {
        return {
            .clearCameraUndoBeforeRestore    = !in.restoreAndCancel,
            .restoreBeforeApply              = true,
            .cancelServerObserverBeforeApply = in.restoreAndCancel,
        };
    }
    return {
        .restoreBeforeApply           = in.hasActiveBaseline,
        .cancelServerObserverOnCommit = in.nativeFreeMode && in.restoreAndCancel,
        .rollbackReplaysPrevious      = in.hasPreviousMirror,
    };
}

[[nodiscard]] constexpr bool shouldReplayObserverRollback(
    PresentationTransitionPlan const& plan, bool hasPrevious, bool ownerMatches, bool replayingPrevious
) noexcept {
    return plan.rollbackReplaysPrevious && hasPrevious && ownerMatches && !replayingPrevious;
}

[[nodiscard]] constexpr bool shouldCommitObserverCancel(
    PresentationTransitionPlan const& plan, bool replayingPrevious
) noexcept {
    return plan.cancelServerObserverOnCommit && !replayingPrevious;
}

struct ObserverVisualPlan {
    bool hideSubject{};
    bool hideHud{};
    bool driveHud{};
};

[[nodiscard]] constexpr ObserverVisualPlan evaluateObserverVisuals(
    bool requestedHide,
    bool thirdPerson,
    bool requestedHudHide,
    bool baselineHud,
    bool followingPlayer,
    bool wholeHudHidden
) noexcept {
    return {
        requestedHide && !thirdPerson,
        requestedHudHide || baselineHud,
        followingPlayer && !thirdPerson && !wholeHudHidden,
    };
}

struct ObserverWorldClockPlan {
    bool         publish{};
    std::int32_t time{};
    bool         running{};
    float        partial{};
};

[[nodiscard]] constexpr ObserverWorldClockPlan evaluateObserverWorldClock(
    bool active, std::optional<std::int32_t> time, std::int32_t baseline, bool stopped, std::optional<float> partial
) noexcept {
    return {active, time.value_or(baseline), !stopped, partial.value_or(0.f)};
}

} // namespace playback::core::replay
