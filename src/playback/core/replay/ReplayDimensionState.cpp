#include "playback/core/replay/ReplayDimensionState.h"

namespace playback::core::replay {

uint64_t ReplayDimensionTransitionTracker::beginTransition(
    int32_t                               targetDimensionId,
    PendingSnapshotApply                  snapshotApply,
    std::chrono::steady_clock::time_point now
) {
    if (mRequest) {
        mRequest->status.store(DimensionTransitionStatus::Cancelled, std::memory_order_release);
        mRequest.reset();
    }

    auto const generation = mGeneration.fetch_add(1, std::memory_order_acq_rel) + 1;
    auto       request    = std::make_shared<DimensionTransitionRequest>();
    request->generation   = generation;

    snapshotApply.dimensionGeneration = generation;
    mPendingDimensionId               = targetDimensionId;
    mPendingSnapshotApply             = snapshotApply;
    mRequest                          = std::move(request);
    mSettledUpdates                   = 0;
    mStartedAt                        = now;
    mTransitionPending.store(true, std::memory_order_release);
    return generation;
}

void ReplayDimensionTransitionTracker::cancelActive() noexcept {
    if (mRequest) {
        mRequest->status.store(DimensionTransitionStatus::Cancelled, std::memory_order_release);
        mRequest.reset();
    }
    mPendingDimensionId.reset();
    mPendingSnapshotApply.reset();
    mTransitionPending.store(false, std::memory_order_release);
    mSettledUpdates = 0;
}

void ReplayDimensionTransitionTracker::markCompleted(uint64_t generation) noexcept {
    mCompletedGeneration = generation;
    if (mRequest) {
        mRequest.reset();
    }
    mPendingDimensionId.reset();
    mPendingSnapshotApply.reset();
    mTransitionPending.store(false, std::memory_order_release);
    mSettledUpdates = 0;
    mStartedAt      = {};
}

void ReplayDimensionTransitionTracker::reset() noexcept {
    cancelActive();
    mCompletedGeneration = 0;
    mGeneration.store(0, std::memory_order_release);
    mStartedAt = {};
}

bool ReplayDimensionTransitionTracker::isPending() const noexcept {
    return mTransitionPending.load(std::memory_order_acquire);
}

std::optional<int32_t> ReplayDimensionTransitionTracker::pendingDimensionId() const noexcept {
    return mPendingDimensionId;
}

uint64_t ReplayDimensionTransitionTracker::generation() const noexcept {
    return mGeneration.load(std::memory_order_acquire);
}

uint64_t ReplayDimensionTransitionTracker::completedGeneration() const noexcept { return mCompletedGeneration; }

std::shared_ptr<DimensionTransitionRequest> ReplayDimensionTransitionTracker::request() const noexcept {
    return mRequest;
}

std::optional<PendingSnapshotApply> ReplayDimensionTransitionTracker::pendingSnapshotApply() const noexcept {
    return mPendingSnapshotApply;
}

std::optional<PendingSnapshotApply>& ReplayDimensionTransitionTracker::mutablePendingSnapshotApply() noexcept {
    return mPendingSnapshotApply;
}

int ReplayDimensionTransitionTracker::settledUpdates() const noexcept { return mSettledUpdates; }

void ReplayDimensionTransitionTracker::setSettledUpdates(int updates) noexcept { mSettledUpdates = updates; }

std::chrono::steady_clock::time_point ReplayDimensionTransitionTracker::startedAt() const noexcept {
    return mStartedAt;
}

int64_t ReplayDimensionTransitionTracker::elapsedMs(std::chrono::steady_clock::time_point now) const noexcept {
    if (mStartedAt == std::chrono::steady_clock::time_point{}) {
        return 0;
    }
    return std::chrono::duration_cast<std::chrono::milliseconds>(now - mStartedAt).count();
}

} // namespace playback::core::replay
