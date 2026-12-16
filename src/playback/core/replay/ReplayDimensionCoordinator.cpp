#include "playback/core/replay/ReplayDimensionCoordinator.h"

#include "playback/ports/PlatformHost.h"

namespace playback::core::replay {

DimensionEnsureOutcome ReplayDimensionCoordinator::ensure(
    int32_t                        targetDimensionId,
    std::optional<ports::LivePose> targetPose,
    bool                           relocateWithinDimension,
    TimePoint                      now,
    std::function<bool()>          beforeDispatch
) {
    if (targetDimensionId < 0) return DimensionEnsureOutcome::Ready;
    if (isPending()) {
        if (!relocateWithinDimension && pendingDimensionId() == targetDimensionId) {
            return DimensionEnsureOutcome::Pending;
        }
        if (mCancelFlag) mCancelFlag->store(true, std::memory_order_release);
        mTracker.supersede();
        mTracker.mutablePendingSnapshotApply().reset();
        clearDispatch();
    } else if (!relocateWithinDimension) {
        auto const snapshot = mRuntime.readDimensionTransitionSnapshot();
        if (snapshot.playerAvailable && snapshot.localDimensionId == targetDimensionId) {
            return DimensionEnsureOutcome::Ready;
        }
    }

    if (beforeDispatch && !beforeDispatch()) {
        mLastFailureReason = "Dimension teleport preparation failed";
        return DimensionEnsureOutcome::Failed;
    }

    mLastFailureReason.clear();
    auto const request    = mTracker.prepareTransition();
    auto const generation = request->generation;
    mCancelFlag           = std::make_shared<std::atomic<bool>>(false);
    mTracker.activate(request, targetDimensionId, {}, now);
    mRuntime.requestDimensionTeleport(
        {generation, targetDimensionId, targetPose, relocateWithinDimension, {mCancelFlag}},
        [request, generation, cancelFlag = mCancelFlag](ports::DimensionTeleportResult result) {
            if (result.generation != generation || cancelFlag->load(std::memory_order_acquire)) return;

            auto status = DimensionTransitionStatus::Failed;
            switch (result.status) {
            case ports::DimensionTeleportStatus::Succeeded:
                status = DimensionTransitionStatus::Succeeded;
                break;
            case ports::DimensionTeleportStatus::Cancelled:
                status = DimensionTransitionStatus::Cancelled;
                break;
            case ports::DimensionTeleportStatus::Failed:
                break;
            }
            auto expected = DimensionTransitionStatus::Pending;
            request->status.compare_exchange_strong(expected, status);
        }
    );
    auto const status = request->status.load(std::memory_order_acquire);
    if (status == DimensionTransitionStatus::Failed || status == DimensionTransitionStatus::Cancelled) {
        cancel();
        mLastFailureReason =
            status == DimensionTransitionStatus::Failed ? "Dimension teleport failed" : "Dimension teleport cancelled";
        return DimensionEnsureOutcome::Failed;
    }
    return DimensionEnsureOutcome::Pending;
}

DimensionPollOutcome ReplayDimensionCoordinator::poll(TimePoint now) {
    if (!isPending()) return DimensionPollOutcome::Idle;

    auto const request = mTracker.request();
    auto const status  = request->status.load(std::memory_order_acquire);
    if (status == DimensionTransitionStatus::Failed || status == DimensionTransitionStatus::Cancelled) {
        cancel();
        mLastFailureReason = status == DimensionTransitionStatus::Failed ? "Dimension teleport failed"
                                                                        : "Dimension teleport cancelled";
        return DimensionPollOutcome::Failed;
    }

    auto const target   = *pendingDimensionId();
    auto const elapsed  = now - mTracker.startedAt();
    auto const snapshot = mRuntime.readDimensionTransitionSnapshot();
    if (elapsed >= mConfig.timeout) {
        if (mCancelFlag) mCancelFlag->store(true, std::memory_order_release);
        ports::logError(
            "Dimension transition timeout generation={} target={} local={} elapsedMs={} timeoutMs={} status={} "
            "playerAvailable={} clientAvailable={} waitingForAck={} ackAttempted={} ackFallbackSent={} "
            "loadingScreenVisible={} readyToRender={} settledUpdates={}/{}",
            request->generation,
            target,
            snapshot.localDimensionId,
            std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(),
            mConfig.timeout.count(),
            static_cast<int>(status),
            snapshot.playerAvailable,
            snapshot.clientAvailable,
            snapshot.waitingForAck,
            mLastAckAttempt.has_value(),
            mAckFallbackSent,
            snapshot.loadingScreenVisible,
            snapshot.readyToRender,
            mTracker.settledUpdates(),
            mConfig.settleUpdates
        );
        cancel();
        mLastFailureReason = "Dimension transition timeout";
        return DimensionPollOutcome::Failed;
    }

    if (!snapshot.playerAvailable) {
        mTracker.setSettledUpdates(0);
        return DimensionPollOutcome::Pending;
    }
    bool const arrived = status == DimensionTransitionStatus::Succeeded && snapshot.localDimensionId == target;
    if (arrived && snapshot.waitingForAck && !mAckFallbackSent && elapsed >= mConfig.ackFallbackDelay
        && (!mLastAckAttempt || now - *mLastAckAttempt >= mConfig.ackRetryInterval)) {
        mLastAckAttempt = now;
        if (mRuntime.sendDimensionChangeAck()) {
            mAckFallbackSent = true;
            request->acknowledgmentFallbackQueued.store(true, std::memory_order_release);
        }
    }

    bool const ackGraceComplete = !snapshot.waitingForAck || mAckFallbackSent;
    if (!arrived || !ackGraceComplete || !snapshot.clientAvailable) {
        mTracker.setSettledUpdates(0);
        return DimensionPollOutcome::Pending;
    }
    if (mTracker.settledUpdates() == 0 && snapshot.loadingScreenVisible) {
        ports::logDebug(
            "Dimension settling with loading screen visible generation={} target={} readyToRender={}",
            request->generation,
            target,
            snapshot.readyToRender
        );
    }
    mTracker.setSettledUpdates(mTracker.settledUpdates() + 1);
    if (mTracker.settledUpdates() < mConfig.settleUpdates) return DimensionPollOutcome::Pending;

    mLastCompletedDimensionId = target;
    mTracker.noteCompleted(request->generation);
    clearDispatch();
    return DimensionPollOutcome::Completed;
}

void ReplayDimensionCoordinator::clearDispatch() noexcept {
    mCancelFlag.reset();
    mLastAckAttempt.reset();
    mAckFallbackSent = false;
}

void ReplayDimensionCoordinator::cancel() noexcept {
    if (mCancelFlag) mCancelFlag->store(true, std::memory_order_release);
    mTracker.cancelActive();
    clearDispatch();
}

void ReplayDimensionCoordinator::reset() noexcept {
    cancel();
    mTracker.reset();
    mLastCompletedDimensionId = -1;
    mLastFailureReason.clear();
}

} // namespace playback::core::replay
