#pragma once

namespace playback::core::replay {

enum class RestoreRetryAction { Complete, Retry, KeepLeaseAfterExhaustion };

[[nodiscard]] constexpr RestoreRetryAction evaluateRestoreRetry(
    unsigned attempts, unsigned maxAttempts, bool succeeded
) noexcept {
    if (succeeded) return RestoreRetryAction::Complete;
    return attempts < maxAttempts ? RestoreRetryAction::Retry : RestoreRetryAction::KeepLeaseAfterExhaustion;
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

} // namespace playback::core::replay
