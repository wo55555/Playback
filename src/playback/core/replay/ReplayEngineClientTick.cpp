#include "playback/core/replay/ReplayEngine.h"

#include "playback/core/replay/ReplayPacketPolicy.h"
#include "playback/keyframe/FreezeTimelineEvaluator.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <exception>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace playback::core::replay {

namespace {

using namespace std::chrono_literals;

constexpr auto kSeekFrameBudget           = 100ms;
constexpr auto kSeekCatchUpBudget         = 2000ms;
constexpr auto kOuterChunkInjectionBudget = 4ms;

} // namespace

int ReplayEngine::previewWorldTargetTickLocked(int playheadTick) const noexcept {
    int const totalTicks      = std::max(0, mClock.totalTicks());
    int const clampedPlayhead = std::clamp(playheadTick, 0, totalTicks);
    if (mExport.phase() != ReplayExportTimelinePhase::Inactive
        || !keyframe::hasActiveFreezeTrack(mClock.freezeTrack())) {
        return clampedPlayhead;
    }
    auto const eval = keyframe::evaluateFreezeAt(mClock.freezeTrack(), static_cast<long double>(clampedPlayhead));
    if (!eval.frozen) {
        return clampedPlayhead;
    }
    auto const worldTick = static_cast<int64_t>(std::floor(eval.clientTick));
    return static_cast<int>(std::clamp<int64_t>(worldTick, 0, totalTicks));
}

bool ReplayEngine::beginClientTickSeek(
    int          targetTick,
    bool         exportSeek,
    bool         forceSnapshot,
    bool&        outStartedSnapshot,
    std::string* error
) {
    outStartedSnapshot = false;

    auto const world          = mBackend.worldState();
    bool const injectionHolds = mBackend.chunkInjectionHoldsReplay();

    bool noOpLanding        = false;
    bool resumeAfterNoOp    = false;
    bool hadBulkCatchUp     = false;
    bool needSnapshotReload = false;
    int  targetChunkIndex   = 0;
    int  clampedTarget      = 0;

    {
        std::lock_guard lock(mMutex);
        if (!mDispatch->isOpen()) {
            return true;
        }
        int const totalTicks = std::max(0, mClock.totalTicks());
        clampedTarget        = std::clamp(targetTick, 0, totalTicks);

        if (!exportSeek && !forceSnapshot && mExport.phase() == ReplayExportTimelinePhase::Inactive
            && mActiveSeekTarget < 0 && !world.dimensionTransitionPending && !injectionHolds
            && !mDispatch->hasDeferredSnapshot() && !mDispatch->hasPendingChunkBoundary()
            && clampedTarget == mDispatch->currentTick()) {
            resumeAfterNoOp = std::exchange(mResumeAfterFreezeSeek, false);
            mClock.setPaused(!resumeAfterNoOp);
            mClientTickClock.resetAccumulator();
            if (mClock.isPaused()) {
                mClientTickClock.freezePartial(0.0f);
            }
            if (mExport.phase() != ReplayExportTimelinePhase::Inactive) {
                mPreviewPlayheadTick = clampedTarget;
            }
            mSeekPending.store(false, std::memory_order_release);
            syncAtomicsLocked();
            noOpLanding = true;
        } else {
            mClock.setPaused(true);
            mClientTickClock.resetAccumulator();
            mActiveSeekTarget            = clampedTarget;
            mClientTickSeekWindowEntered = false;
            hadBulkCatchUp               = std::exchange(mClientTickBulkCatchUpActive, false);

            auto const currentChunkIdx = static_cast<std::size_t>(std::max(0, mDispatch->currentChunkIndex()));
            SeekPlan   plan            = mDispatch->schedule()
                                .planSeek(currentChunkIdx, mDispatch->currentTick(), clampedTarget, mSnapshotPrimed);
            if (forceSnapshot
                && (plan.strategy == SeekStrategy::NoOp || plan.strategy == SeekStrategy::InPlaceForward)) {
                plan.strategy = SeekStrategy::ReloadChunkSnapshot;
            }
            if (plan.strategy == SeekStrategy::ReloadChunkSnapshot) {
                needSnapshotReload = true;
                targetChunkIndex   = static_cast<int>(plan.targetChunkIndex);
            }
        }
    }

    if (noOpLanding) {
        mBackend.onSeekFinished(clampedTarget, resumeAfterNoOp);
        return true;
    }

    mDispatch->clearRecordedPosesForSeek();
    mDispatch->clearCoalescedSeekMoves();
    publishDispatch();
    if (hadBulkCatchUp) {
        mBackend.setBulkSeekMode(false);
    }

    if (needSnapshotReload) {
        if (!mutateDispatch([&](auto& dispatch) {
                return dispatch.beginChunkSnapshot(targetChunkIndex, mBackend, error);
            })) {
            std::lock_guard lock(mMutex);
            mActiveSeekTarget = -1;
            mSeekPending.store(false, std::memory_order_release);
            syncAtomicsLocked();
            return false;
        }
        outStartedSnapshot = true;
        {
            std::lock_guard lock(mMutex);
            mClock.setCurrentAndAppliedTick(mDispatch->appliedTick());
            mSeekPending.store(true, std::memory_order_release);
            syncAtomicsLocked();
        }
        mBackend.publishCompatSnapshot();
    } else {
        std::lock_guard lock(mMutex);
        mSeekPending.store(true, std::memory_order_release);
        syncAtomicsLocked();
    }

    return true;
}

void ReplayEngine::finishClientTickSeek() {
    mDispatch->flushCoalescedSeekMoves(mBackend);

    bool clearBulk = false;
    {
        std::lock_guard lock(mMutex);
        clearBulk = std::exchange(mClientTickBulkCatchUpActive, false);
    }
    if (clearBulk) {
        mBackend.setBulkSeekMode(false);
    }

    int  landedTick      = 0;
    bool resumeAfterSeek = false;
    {
        std::lock_guard lock(mMutex);
        mActiveSeekTarget = -1;
        mExport.clearSeekRequested();
        mSeekPending.store(false, std::memory_order_release);
        landedTick = mDispatch->appliedTick();
        mClock.setCurrentAndAppliedTick(landedTick);
        if (mExport.phase() != ReplayExportTimelinePhase::Inactive) {
            mPreviewPlayheadTick = landedTick;
        }
        mClientTickClock.markTickAdvanced(std::chrono::steady_clock::now());
        resumeAfterSeek = std::exchange(mResumeAfterFreezeSeek, false);
        if (resumeAfterSeek && mExport.phase() == ReplayExportTimelinePhase::Inactive) {
            mClock.setPaused(false);
        } else if (mClock.isPaused()) {
            mClientTickClock.freezePartial(0.0f);
        }
        syncAtomicsLocked();
    }

    mBackend.onSeekFinished(landedTick, resumeAfterSeek);
    mBackend.syncPreviewAfterSeek();
}

bool ReplayEngine::tryRedirectClientTickSeek(bool duringChunkInjection) {
    int pendingRawSnapshot = -1;
    int candidateTarget    = 0;
    {
        std::lock_guard lock(mMutex);
        if (mExport.seekRequested() || mExport.phase() != ReplayExportTimelinePhase::Inactive || mActiveSeekTarget < 0
            || !mPendingSeekTick.has_value() || !mDispatch->isOpen() || mDispatch->hasDeferredSnapshot()) {
            return false;
        }

        pendingRawSnapshot        = *mPendingSeekTick;
        int const totalTicks      = std::max(0, mClock.totalTicks());
        int const clampedPlayhead = std::clamp(pendingRawSnapshot, 0, totalTicks);
        candidateTarget           = previewWorldTargetTickLocked(clampedPlayhead);
        int const currentTick     = mDispatch->currentTick();
        if (candidateTarget < currentTick) {
            return false;
        }

        auto const& schedule     = mDispatch->schedule();
        auto const  loc          = schedule.locateTick(candidateTarget);
        int const   currentChunk = mDispatch->currentChunkIndex();
        if (!loc.valid || currentChunk < 0) {
            return false;
        }
        auto const  curChunkIdx = static_cast<std::size_t>(currentChunk);
        auto const& contexts    = mDispatch->snapshotContexts();
        if (curChunkIdx >= contexts.size() || loc.chunkIndex >= contexts.size()) {
            return false;
        }
        if (contexts[curChunkIdx].dimensionId != contexts[loc.chunkIndex].dimensionId) {
            return false;
        }
        if (loc.chunkIndex != curChunkIdx) {
            std::size_t const first = std::min(loc.chunkIndex, curChunkIdx);
            std::size_t const last  = std::max(loc.chunkIndex, curChunkIdx);
            for (std::size_t idx = first + 1; idx <= last; ++idx) {
                if (schedule.chunkForcesSnapshot(idx)) {
                    return false;
                }
            }
        }
    }

    if (mBackend.worldState().dimensionTransitionPending) {
        return false;
    }
    if (!mBackend.canRedirectSeekInPlace(candidateTarget, duringChunkInjection)) {
        return false;
    }

    int newTargetTick = 0;
    {
        std::lock_guard lock(mMutex);
        if (mExport.seekRequested() || mExport.phase() != ReplayExportTimelinePhase::Inactive || mActiveSeekTarget < 0
            || !mPendingSeekTick.has_value() || *mPendingSeekTick != pendingRawSnapshot) {
            return false;
        }
        int const totalTicks      = std::max(0, mClock.totalTicks());
        int const clampedPlayhead = std::clamp(pendingRawSnapshot, 0, totalTicks);
        newTargetTick             = previewWorldTargetTickLocked(clampedPlayhead);
        mPendingSeekTick.reset();
        mTickBeforePendingSeek.reset();
        mExportForceSnapshot   = false;
        mResumeAfterFreezeSeek = false;
        mPreviewPlayheadTick   = clampedPlayhead;
        mActiveSeekTarget      = newTargetTick;
        if (mDispatch->currentTick() < mActiveSeekTarget - kSeekParticleWindowTicks) {
            mClientTickSeekWindowEntered = false;
        }
        syncAtomicsLocked();
    }

    mBackend.onSeekRedirectedInPlace(newTargetTick, duringChunkInjection);
    return true;
}

void ReplayEngine::tickClientTick() {
    std::lock_guard owner(mArchiveOwnerMutex);
    if (!mActive.load(std::memory_order_acquire)) {
        return;
    }
    if (!mBackend.beginClientTick()) {
        return;
    }

    struct ClientTickGuard {
        ports::IReplayBackend& backend;
        bool                   freezeLevel{false};
        ~ClientTickGuard() { backend.endClientTick(freezeLevel); }
    } guard{mBackend, false};

    auto failSession = [&](std::string_view reason) {
        {
            std::lock_guard lock(mMutex);
            mExportFailed = true;
            syncAtomicsLocked();
        }
        mBackend.onSessionFailure(reason);
    };

    try {
        auto world = mBackend.worldState();
        if (world.failed) {
            failSession("Replay world failed");
            return;
        }

        bool hasDeferred = false;
        {
            std::lock_guard lock(mMutex);
            hasDeferred = mDispatch->hasDeferredSnapshot();
        }
        if (hasDeferred) {
            if (world.dimensionTransitionPending) {
                return;
            }
            auto const gate = mBackend.prepareMutationForSnapshot();
            if (gate == ports::MutationGateStatus::Failed) {
                failSession("Backend failed to prepare mutation for snapshot");
                return;
            }
            if (gate == ports::MutationGateStatus::Wait) {
                return;
            }
            std::string snapErr;
            if (!mutateDispatch([&](auto& dispatch) { return dispatch.flushDeferredSnapshot(mBackend, &snapErr); })) {
                failSession(snapErr.empty() ? "Failed to flush deferred snapshot" : snapErr);
                return;
            }
            {
                std::lock_guard lock(mMutex);
                mClock.setCurrentAndAppliedTick(mDispatch->appliedTick());
                if (mExport.phase() != ReplayExportTimelinePhase::Inactive) {
                    mPreviewPlayheadTick = mDispatch->appliedTick();
                }
                syncAtomicsLocked();
            }
            return;
        }

        if (world.dimensionTransitionPending || !world.ready) {
            return;
        }

        bool needWorldReady = false;
        bool needPrime      = false;
        {
            std::lock_guard lock(mMutex);
            if (!mClientTickWorldReadyNotified) {
                mClientTickWorldReadyNotified = true;
                needWorldReady                = true;
            }
            if (mDispatch->isOpen() && !mSnapshotPrimed) {
                mSnapshotPrimed = true;
                needPrime       = true;
            }
        }
        if (needWorldReady) {
            mBackend.onWorldReady();
        }
        if (needPrime) {
            std::string snapErr;
            if (!mutateDispatch([&](auto& dispatch) { return dispatch.primeInitialSnapshot(mBackend, &snapErr); })) {
                failSession(snapErr.empty() ? "Failed to prime initial snapshot" : snapErr);
                return;
            }
            {
                std::lock_guard lock(mMutex);
                mClock.setCurrentAndAppliedTick(mDispatch->appliedTick());
                mPreviewPlayheadTick = mClock.currentTick();
                mClientTickClock.markTickAdvanced(std::chrono::steady_clock::now());
                syncAtomicsLocked();
            }
            if (isPaused()) {
                mBackend.setSimulationPaused(true);
            }
        }
        if (needWorldReady) {
            return;
        }

        bool isExportSeek   = false;
        bool isExportActive = false;
        bool hasActiveSeek  = false;
        bool hasPendingSeek = false;
        {
            std::lock_guard lock(mMutex);
            isExportSeek   = mExport.seekRequested();
            isExportActive = mExport.phase() != ReplayExportTimelinePhase::Inactive;
            hasActiveSeek  = mActiveSeekTarget >= 0;
            hasPendingSeek = mPendingSeekTick.has_value();
        }

        std::optional<std::chrono::steady_clock::time_point> seekFrameDeadline;
        auto const injectionDeadline = [&]() -> std::optional<std::chrono::steady_clock::time_point> {
            if (isExportSeek || isExportActive || !hasActiveSeek) {
                return std::nullopt;
            }
            if (!seekFrameDeadline) {
                seekFrameDeadline = std::chrono::steady_clock::now() + kSeekFrameBudget;
            }
            return seekFrameDeadline;
        };

        if (!isExportSeek && !isExportActive && hasActiveSeek && hasPendingSeek) {
            (void)tryRedirectClientTickSeek(true);
        }

        {
            auto const drainStatus = mBackend.drainPendingInjection(injectionDeadline(), isExportSeek);
            if (drainStatus == ports::InjectionDrainStatus::Failed) {
                failSession("Chunk injection failed");
                return;
            }
            if (drainStatus == ports::InjectionDrainStatus::HoldsReplay
                || drainStatus == ports::InjectionDrainStatus::CompletedYieldOneTick) {
                return;
            }
        }

        {
            std::lock_guard lock(mMutex);
            isExportSeek   = mExport.seekRequested();
            isExportActive = mExport.phase() != ReplayExportTimelinePhase::Inactive;
            hasActiveSeek  = mActiveSeekTarget >= 0;
            hasPendingSeek = mPendingSeekTick.has_value();
        }

        if (!isExportSeek && !isExportActive && hasActiveSeek && hasPendingSeek) {
            (void)tryRedirectClientTickSeek(false);
        }

        if (!mBackend.chunkInjectionHoldsReplay()) {
            bool needBoundarySnapshotGate = false;
            {
                std::lock_guard lock(mMutex);
                if (!mPendingSeekTick.has_value() && mDispatch->hasPendingChunkBoundary()
                    && mDispatch->nextChunkForcesSnapshot()) {
                    needBoundarySnapshotGate = true;
                }
            }
            if (needBoundarySnapshotGate) {
                auto const snapGate = mBackend.prepareMutationForSnapshot();
                if (snapGate == ports::MutationGateStatus::Failed) {
                    failSession("Backend failed to prepare mutation for chunk boundary snapshot");
                    return;
                }
                if (snapGate == ports::MutationGateStatus::Wait) {
                    return;
                }
            }

            bool needDequeueSeek  = false;
            int  gateTargetTick   = 0;
            bool gateFastForward  = false;
            bool gateExportSeek   = false;
            bool gateExportActive = false;
            {
                std::lock_guard lock(mMutex);
                if (mPendingSeekTick.has_value()) {
                    needDequeueSeek  = true;
                    gateExportSeek   = mExport.seekRequested();
                    gateExportActive = mExport.phase() != ReplayExportTimelinePhase::Inactive;
                    int const total  = std::max(0, mClock.totalTicks());
                    int const raw    = *mPendingSeekTick;
                    gateTargetTick   = (!gateExportSeek && !gateExportActive)
                                         ? previewWorldTargetTickLocked(std::clamp(raw, 0, total))
                                         : std::clamp(raw, 0, total);
                    gateFastForward  = gateTargetTick >= mDispatch->currentTick();
                }
            }
            if (needDequeueSeek) {
                auto const seekGate = mBackend.prepareMutationForSeek(gateTargetTick, gateFastForward);
                if (seekGate == ports::MutationGateStatus::Failed) {
                    failSession("Backend failed to prepare mutation for seek");
                    return;
                }
                if (seekGate == ports::MutationGateStatus::Wait) {
                    return;
                }

                int  targetTick        = -1;
                bool pendingExportSeek = false;
                bool pendingForceSnap  = false;
                {
                    std::lock_guard lock(mMutex);
                    if (mPendingSeekTick.has_value()) {
                        int const rawSeek    = *mPendingSeekTick;
                        int const totalTicks = std::max(0, mClock.totalTicks());
                        mPendingSeekTick.reset();
                        mTickBeforePendingSeek.reset();
                        pendingForceSnap       = std::exchange(mExportForceSnapshot, false);
                        pendingExportSeek      = mExport.seekRequested();
                        bool const exportAct   = mExport.phase() != ReplayExportTimelinePhase::Inactive;
                        mResumeAfterFreezeSeek = false;
                        if (!pendingExportSeek && !exportAct) {
                            mPreviewPlayheadTick = std::clamp(rawSeek, 0, totalTicks);
                            targetTick           = previewWorldTargetTickLocked(mPreviewPlayheadTick);
                        } else {
                            targetTick = std::clamp(rawSeek, 0, totalTicks);
                        }
                        syncAtomicsLocked();
                    }
                }
                if (targetTick >= 0) {
                    bool        startedSnapshot = false;
                    std::string seekErr;
                    if (!beginClientTickSeek(
                            targetTick,
                            pendingExportSeek,
                            pendingForceSnap,
                            startedSnapshot,
                            &seekErr
                        )) {
                        failSession(seekErr.empty() ? "Failed to begin seek" : seekErr);
                        return;
                    }
                    if (startedSnapshot) {
                        bool hasDef = false;
                        {
                            std::lock_guard lock(mMutex);
                            hasDef = mDispatch->hasDeferredSnapshot();
                        }
                        if (hasDef || mBackend.worldState().dimensionTransitionPending) {
                            return;
                        }
                    }
                }
            }
        }

        if (mBackend.chunkInjectionHoldsReplay()) {
            {
                std::lock_guard lock(mMutex);
                isExportSeek   = mExport.seekRequested();
                isExportActive = mExport.phase() != ReplayExportTimelinePhase::Inactive;
                hasActiveSeek  = mActiveSeekTarget >= 0;
            }
            auto const status = mBackend.drainPendingInjection(injectionDeadline(), isExportSeek);
            if (status == ports::InjectionDrainStatus::Failed) {
                failSession("Chunk injection failed");
                return;
            }
            if (status == ports::InjectionDrainStatus::HoldsReplay
                || status == ports::InjectionDrainStatus::CompletedYieldOneTick) {
                return;
            }
        }

        int activeSeekTarget = -1;
        {
            std::lock_guard lock(mMutex);
            activeSeekTarget = mActiveSeekTarget;
            isExportSeek     = mExport.seekRequested();
            isExportActive   = mExport.phase() != ReplayExportTimelinePhase::Inactive;
        }

        if (activeSeekTarget >= 0) {
            auto const catchUpStart = std::chrono::steady_clock::now();
            auto const budget       = isExportSeek ? kSeekCatchUpBudget : kSeekFrameBudget;
            auto const deadline     = catchUpStart + budget;

            while (true) {
                int  currentTick    = 0;
                bool windowEntered  = false;
                bool bulkActive     = false;
                bool pendingSeekNow = false;
                {
                    std::lock_guard lock(mMutex);
                    activeSeekTarget = mActiveSeekTarget;
                    isExportSeek     = mExport.seekRequested();
                    isExportActive   = mExport.phase() != ReplayExportTimelinePhase::Inactive;
                    currentTick      = mDispatch->currentTick();
                    windowEntered    = mClientTickSeekWindowEntered;
                    bulkActive       = mClientTickBulkCatchUpActive;
                    pendingSeekNow   = mPendingSeekTick.has_value();
                }
                if (activeSeekTarget < 0 || currentTick >= activeSeekTarget) {
                    break;
                }
                if (!isExportSeek && !isExportActive && pendingSeekNow) {
                    if (tryRedirectClientTickSeek(false)) {
                        std::lock_guard lock(mMutex);
                        activeSeekTarget = mActiveSeekTarget;
                        if (currentTick >= activeSeekTarget) {
                            break;
                        }
                    }
                }

                {
                    auto const injectDeadline =
                        isExportSeek
                            ? deadline
                            : std::min(deadline, std::chrono::steady_clock::now() + kOuterChunkInjectionBudget * 4);
                    auto const status = mBackend.drainPendingInjection(injectDeadline, isExportSeek);
                    if (status == ports::InjectionDrainStatus::Failed) {
                        failSession("Chunk injection failed during seek");
                        return;
                    }
                    if (status == ports::InjectionDrainStatus::HoldsReplay
                        || status == ports::InjectionDrainStatus::CompletedYieldOneTick) {
                        break;
                    }
                }

                if (mBackend.worldState().dimensionTransitionPending) {
                    break;
                }
                {
                    std::lock_guard lock(mMutex);
                    if (mDispatch->hasDeferredSnapshot()) {
                        break;
                    }
                }

                if (!windowEntered && currentTick >= activeSeekTarget - kSeekParticleWindowTicks) {
                    {
                        std::lock_guard lock(mMutex);
                        mClientTickSeekWindowEntered = true;
                    }
                    if (mBackend.onSeekWindowEntered(currentTick, activeSeekTarget, isExportSeek)) {
                        break;
                    }
                }

                bool const wantBulkCatchUp = !isExportSeek && !mBackend.chunkInjectionHoldsReplay()
                                          && currentTick < activeSeekTarget - kSeekParticleWindowTicks;
                if (wantBulkCatchUp != bulkActive) {
                    if (!wantBulkCatchUp) {
                        mDispatch->flushCoalescedSeekMoves(mBackend);
                    }
                    {
                        std::lock_guard lock(mMutex);
                        mClientTickBulkCatchUpActive = wantBulkCatchUp;
                    }
                    mBackend.setBulkSeekMode(wantBulkCatchUp);
                } else if (!wantBulkCatchUp) {
                    mDispatch->flushCoalescedSeekMoves(mBackend);
                }

                mBackend.beforeSeekCatchUpTick(currentTick, activeSeekTarget, isExportSeek, wantBulkCatchUp);

                bool        reachedEnd = false;
                std::string stepErr;
                if (!mutateDispatch([&](auto& dispatch) {
                        return dispatch.stepOneTick(mBackend, wantBulkCatchUp, reachedEnd, &stepErr);
                    })) {
                    failSession(stepErr.empty() ? "Failed to step tick during seek" : stepErr);
                    return;
                }
                if (reachedEnd) {
                    if (!mBackend.flushSeekLandingChunks()) {
                        failSession("Failed to flush seek landing chunks at end of replay");
                        return;
                    }
                    if (mBackend.chunkInjectionHoldsReplay()) {
                        std::lock_guard lock(mMutex);
                        mActiveSeekTarget = mDispatch->currentTick();
                        mClock.setCurrentAndAppliedTick(mDispatch->appliedTick());
                        syncAtomicsLocked();
                        return;
                    }
                    finishClientTickSeek();
                    return;
                }

                bool interrupted = false;
                {
                    std::lock_guard lock(mMutex);
                    interrupted = mDispatch->hasInterruptedTick();
                    if (!interrupted) {
                        mClock.setCurrentAndAppliedTick(mDispatch->appliedTick());
                        syncAtomicsLocked();
                    }
                }
                if (interrupted) {
                    break;
                }
                mBackend.afterReplayTickAdvanced(wantBulkCatchUp);

                if (std::chrono::steady_clock::now() >= deadline) {
                    break;
                }
            }

            int finalTick = 0;
            {
                std::lock_guard lock(mMutex);
                finalTick        = mDispatch->currentTick();
                activeSeekTarget = mActiveSeekTarget;
            }
            if (activeSeekTarget >= 0 && finalTick >= activeSeekTarget) {
                if (!mBackend.flushSeekLandingChunks()) {
                    failSession("Failed to flush seek landing chunks");
                    return;
                }
                if (mBackend.chunkInjectionHoldsReplay()) {
                    return;
                }
                finishClientTickSeek();
                std::lock_guard lock(mMutex);
                guard.freezeLevel = mClock.isPaused() && mExport.phase() == ReplayExportTimelinePhase::Inactive;
            }
            return;
        }

        if (isExportActive) {
            bool isContinuous      = false;
            int  exportPhaseTarget = -1;
            int  currentTick       = 0;
            {
                std::lock_guard lock(mMutex);
                isContinuous      = mExport.phase() == ReplayExportTimelinePhase::Continuous;
                exportPhaseTarget = mExport.targetTick();
                currentTick       = mDispatch->currentTick();
            }
            if (isContinuous) {
                if (currentTick > exportPhaseTarget) {
                    failSession("Continuous export replay tick moved past its frame target");
                    return;
                }
                if (currentTick < exportPhaseTarget) {
                    bool        reachedEnd = false;
                    std::string stepErr;
                    if (!mutateDispatch([&](auto& dispatch) {
                            return dispatch.stepOneTick(mBackend, false, reachedEnd, &stepErr);
                        })) {
                        failSession(stepErr.empty() ? "Failed to step continuous export tick" : stepErr);
                        return;
                    }
                    if (reachedEnd) {
                        failSession("Replay ended before the continuous export frame target");
                        return;
                    }
                    bool interrupted = false;
                    {
                        std::lock_guard lock(mMutex);
                        interrupted = mDispatch->hasInterruptedTick();
                        if (!interrupted) {
                            mClock.setCurrentAndAppliedTick(mDispatch->appliedTick());
                            mPreviewPlayheadTick = mDispatch->appliedTick();
                            syncAtomicsLocked();
                        }
                    }
                    if (interrupted) {
                        return;
                    }
                    mBackend.afterReplayTickAdvanced(false);
                }
            }
            return;
        }

        {
            int  desiredWorldTick = 0;
            int  currentTick      = 0;
            bool hasDef           = false;
            bool paused           = false;
            {
                std::lock_guard lock(mMutex);
                desiredWorldTick = previewWorldTargetTickLocked(mPreviewPlayheadTick);
                currentTick      = mDispatch->currentTick();
                hasDef           = mDispatch->hasDeferredSnapshot();
                paused           = mClock.isPaused();
            }
            if (currentTick != desiredWorldTick && !mBackend.chunkInjectionHoldsReplay()
                && !mBackend.worldState().dimensionTransitionPending && !hasDef) {
                {
                    std::lock_guard lock(mMutex);
                    mResumeAfterFreezeSeek = !paused;
                }
                bool        startedSnapshot = false;
                std::string seekErr;
                if (!beginClientTickSeek(desiredWorldTick, false, false, startedSnapshot, &seekErr)) {
                    failSession(seekErr.empty() ? "Failed to begin freeze-track seek" : seekErr);
                }
                return;
            }
            if (paused) {
                guard.freezeLevel = !mBackend.chunkInjectionHoldsReplay();
                mBackend.holdItemUseBetweenTicks();
                return;
            }
        }

        int                                ticksToAdvance = 0;
        state::editing::model::FreezeTrack freezeTrack{};
        bool                               hasFreeze = false;
        {
            std::lock_guard lock(mMutex);
            ticksToAdvance = mClientTickClock.accumulateClientTick();
            freezeTrack    = mClock.freezeTrack();
            hasFreeze      = keyframe::hasActiveFreezeTrack(freezeTrack);
        }

        if (!hasFreeze) {
            if (ticksToAdvance == 0) {
                mBackend.holdItemUseBetweenTicks();
            }
            for (int tick = 0; tick < ticksToAdvance; ++tick) {
                if (mBackend.chunkInjectionHoldsReplay() || mBackend.worldState().dimensionTransitionPending) {
                    break;
                }
                int before = 0;
                {
                    std::lock_guard lock(mMutex);
                    if (mDispatch->hasDeferredSnapshot()) {
                        break;
                    }
                    before = mDispatch->currentTick();
                }
                mBackend.beforePreviewTickAdvance(before + 1);
                bool        reachedEnd = false;
                std::string stepErr;
                if (!mutateDispatch([&](auto& dispatch) {
                        return dispatch.stepOneTick(mBackend, false, reachedEnd, &stepErr);
                    })) {
                    failSession(stepErr.empty() ? "Failed to advance preview tick" : stepErr);
                    return;
                }
                if (reachedEnd) {
                    std::lock_guard lock(mMutex);
                    mClock.setPaused(true);
                    mClientTickClock.resetAccumulator();
                    mClientTickClock.freezePartial(0.0f);
                    syncAtomicsLocked();
                    break;
                }
                bool interrupted = false;
                {
                    std::lock_guard lock(mMutex);
                    interrupted = mDispatch->hasInterruptedTick();
                    if (!interrupted) {
                        int const after = mDispatch->appliedTick();
                        mClock.setCurrentAndAppliedTick(after);
                        if (after != before) {
                            mPreviewPlayheadTick = after;
                            mClientTickClock.markTickAdvanced(std::chrono::steady_clock::now());
                        }
                        syncAtomicsLocked();
                    }
                }
                if (interrupted) {
                    break;
                }
                mBackend.afterReplayTickAdvanced(false);
            }
            bool nextWillAdvance = false;
            bool hasDef          = false;
            bool isPausedNow     = false;
            {
                std::lock_guard lock(mMutex);
                nextWillAdvance = mClientTickClock.nextClientTickWillAdvance();
                hasDef          = mDispatch->hasDeferredSnapshot();
                isPausedNow     = mClock.isPaused();
            }
            bool const settled =
                !mBackend.chunkInjectionHoldsReplay() && !mBackend.worldState().dimensionTransitionPending && !hasDef;
            guard.freezeLevel = settled && (isPausedNow || !nextWillAdvance);
        } else {
            bool worldAdvanced = false;
            for (int tick = 0; tick < ticksToAdvance; ++tick) {
                if (mBackend.chunkInjectionHoldsReplay() || mBackend.worldState().dimensionTransitionPending) {
                    break;
                }
                int  playheadNow   = 0;
                int  totalTicks    = 0;
                int  currentTick   = 0;
                int  nextPlayhead  = 0;
                int  nextWorldTick = 0;
                bool hitEnd        = false;
                bool hasDef        = false;
                {
                    std::lock_guard lock(mMutex);
                    if (mDispatch->hasDeferredSnapshot()) {
                        hasDef = true;
                    } else {
                        playheadNow = mPreviewPlayheadTick;
                        totalTicks  = std::max(0, mClock.totalTicks());
                        currentTick = mDispatch->currentTick();
                        if (playheadNow >= totalTicks && previewWorldTargetTickLocked(playheadNow) == currentTick) {
                            mClock.setPaused(true);
                            mClientTickClock.resetAccumulator();
                            mClientTickClock.freezePartial(0.0f);
                            syncAtomicsLocked();
                            hitEnd = true;
                        } else {
                            nextPlayhead  = playheadNow + 1;
                            nextWorldTick = previewWorldTargetTickLocked(nextPlayhead);
                        }
                    }
                }
                if (hasDef || hitEnd) {
                    break;
                }
                mBackend.beforePreviewTickAdvance(nextPlayhead);
                if (nextWorldTick == currentTick) {
                    std::lock_guard lock(mMutex);
                    mPreviewPlayheadTick = nextPlayhead;
                    mClientTickClock.markTickAdvanced(std::chrono::steady_clock::now());
                    syncAtomicsLocked();
                    continue;
                }
                if (nextWorldTick == currentTick + 1) {
                    bool        reachedEnd = false;
                    std::string stepErr;
                    if (!mutateDispatch([&](auto& dispatch) {
                            return dispatch.stepOneTick(mBackend, false, reachedEnd, &stepErr);
                        })) {
                        failSession(stepErr.empty() ? "Failed to advance freeze-track preview tick" : stepErr);
                        return;
                    }
                    if (reachedEnd) {
                        std::lock_guard lock(mMutex);
                        mClock.setPaused(true);
                        mClientTickClock.resetAccumulator();
                        mClientTickClock.freezePartial(0.0f);
                        syncAtomicsLocked();
                        break;
                    }
                    bool interrupted = false;
                    {
                        std::lock_guard lock(mMutex);
                        interrupted = mDispatch->hasInterruptedTick();
                        if (!interrupted) {
                            int const after = mDispatch->appliedTick();
                            mClock.setCurrentAndAppliedTick(after);
                            if (after != currentTick) {
                                mPreviewPlayheadTick = nextPlayhead;
                                mClientTickClock.markTickAdvanced(std::chrono::steady_clock::now());
                                worldAdvanced = true;
                            }
                            syncAtomicsLocked();
                        }
                    }
                    if (interrupted) {
                        break;
                    }
                    mBackend.afterReplayTickAdvanced(false);
                    continue;
                }
                if (mBackend.chunkInjectionHoldsReplay()) {
                    break;
                }
                {
                    std::lock_guard lock(mMutex);
                    mPreviewPlayheadTick   = nextPlayhead;
                    mResumeAfterFreezeSeek = true;
                    syncAtomicsLocked();
                }
                bool        startedSnapshot = false;
                std::string seekErr;
                if (!beginClientTickSeek(nextWorldTick, false, false, startedSnapshot, &seekErr)) {
                    failSession(seekErr.empty() ? "Failed to begin freeze-track jump seek" : seekErr);
                    return;
                }
                if (mBackend.worldState().dimensionTransitionPending) {
                    return;
                }
                break;
            }
            if (!worldAdvanced) {
                mBackend.holdItemUseBetweenTicks();
            }
            int  playheadForFreeze = 0;
            bool nextWillAdvance   = false;
            bool hasDef            = false;
            bool isPausedNow       = false;
            {
                std::lock_guard lock(mMutex);
                playheadForFreeze = mPreviewPlayheadTick;
                nextWillAdvance   = mClientTickClock.nextClientTickWillAdvance();
                hasDef            = mDispatch->hasDeferredSnapshot();
                isPausedNow       = mClock.isPaused();
            }
            auto const freezeNow = keyframe::evaluateFreezeAt(freezeTrack, static_cast<long double>(playheadForFreeze));
            bool const settled =
                !mBackend.chunkInjectionHoldsReplay() && !mBackend.worldState().dimensionTransitionPending && !hasDef;
            guard.freezeLevel =
                settled && (isPausedNow || freezeNow.worldFrozen || (!worldAdvanced && !nextWillAdvance));
        }
    } catch (std::exception const& e) {
        failSession(e.what());
    } catch (...) {
        failSession("Unknown exception in ReplayEngine::tickClientTick");
    }
}

} // namespace playback::core::replay
