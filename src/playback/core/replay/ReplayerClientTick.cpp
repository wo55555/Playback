#include "playback/core/replay/Replayer.h"

#include "playback/audio/PreviewAudio.h"
#include "playback/core/replay/ReplayPacketPolicy.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/keyframe/FreezeTimelineEvaluator.h"
#include "playback/utils/Log.h"
#include <format>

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

SeekPlan clientSeekPlan(ReplayArchiveDispatch const& dispatch, int target, bool primed, bool forceSnapshot) {
    auto const chunk = static_cast<std::size_t>(std::max(0, dispatch.currentChunkIndex()));
    auto plan = dispatch.schedule().planSeek(chunk, dispatch.currentTick(), target, primed, dispatch.snapshotContexts());
    if (forceSnapshot) plan.strategy = SeekStrategy::ReloadChunkSnapshot;
    return plan;
}

bool preservesPreview(SeekPlan const& plan) noexcept {
    return plan.strategy == SeekStrategy::NoOp || plan.strategy == SeekStrategy::InPlaceForward;
}

void invalidateSeekLandingLocked(
    ObserverRenderSnapshot&                     render,
    std::optional<keyframe::CameraRenderState>& pendingPark
) noexcept {
    keyframe::bumpPreviewPoseGeneration();
    keyframe::setPreviewCameraApplied(false);
    render.evaluatedCamera.reset();
    render.parkPending = false;
    pendingPark.reset();
}

} // namespace

int Replayer::previewWorldTargetTickLocked(int playheadTick) const noexcept {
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

bool Replayer::beginClientTickSeek(
    int          targetTick,
    bool         exportSeek,
    bool         forceSnapshot,
    bool&        outStartedSnapshot,
    std::string* error
) {
    outStartedSnapshot = false;

    auto const world          = mDriver.worldState();
    bool const injectionHolds = mDriver.chunkInjectionHoldsReplay();

    std::optional<bool> pauseNotify;
    bool                noOpLanding        = false;
    bool                resumeAfterNoOp    = false;
    bool                hadBulkCatchUp     = false;
    bool                needSnapshotReload = false;
    int                 targetChunkIndex   = 0;
    int                 clampedTarget      = 0;

    {
        std::lock_guard lock(mMutex);
        if (!mDispatch->isOpen()) {
            return true;
        }
        int const totalTicks = std::max(0, mClock.totalTicks());
        clampedTarget        = std::clamp(targetTick, 0, totalTicks);
        auto const plan      = clientSeekPlan(*mDispatch, clampedTarget, mSnapshotPrimed, forceSnapshot);

        if (!exportSeek && plan.strategy == SeekStrategy::NoOp && mExport.phase() == ReplayExportTimelinePhase::Inactive
            && mActiveSeekTarget < 0 && !world.dimensionTransitionPending && !injectionHolds
            && !mDispatch->hasDeferredSnapshot() && !mDispatch->hasPendingChunkBoundary()
            && clampedTarget == mDispatch->currentTick()) {
            resumeAfterNoOp = !mActivePauseOnLanding;
            mClock.setPaused(!resumeAfterNoOp);
            mClientTickClock.resetAccumulator();
            if (mClock.isPaused()) {
                mClientTickClock.freezePartial(0.0f);
            }
            invalidateSeekLandingLocked(mObserverRenderSnapshot, mPendingObserverPark);
            mSeekPending.store(mPendingSeekTick.has_value(), std::memory_order_release);
            syncAtomicsLocked();
            noOpLanding = true;
        } else {
            mClock.setPaused(true);
            mClientTickClock.resetAccumulator();
            mActiveSeekTarget            = clampedTarget;
            mClientTickSeekWindowEntered = false;
            hadBulkCatchUp               = std::exchange(mClientTickBulkCatchUpActive, false);

            if (plan.strategy == SeekStrategy::ReloadChunkSnapshot) {
                needSnapshotReload = true;
                targetChunkIndex   = static_cast<int>(plan.targetChunkIndex);
            }
        }
        pauseNotify = takePauseNotificationLocked();
    }

    if (pauseNotify) mDriver.onPausedChanged(*pauseNotify);
    if (noOpLanding) {
        mSeekFinishCount.fetch_add(1, std::memory_order_release);
        mDriver.onSeekFinished(clampedTarget, resumeAfterNoOp);
        mDriver.syncPreviewAfterSeek();
        return true;
    }

    mDispatch->clearRecordedPosesForSeek();
    mDispatch->clearCoalescedSeekMoves();
    publishDispatch();
    if (hadBulkCatchUp) {
        mDriver.setBulkSeekMode(false);
    }

    if (needSnapshotReload) {
        if (!mutateDispatch([&](auto& dispatch) {
                return dispatch.beginChunkSnapshot(targetChunkIndex, mDriver, error);
            })) {
            return false;
        }
        outStartedSnapshot = true;
        {
            std::lock_guard lock(mMutex);
            mClock.setCurrentAndAppliedTick(mDispatch->appliedTick());
            mSeekPending.store(true, std::memory_order_release);
            syncAtomicsLocked();
        }
        mDriver.publishCompatSnapshot();
    } else {
        std::lock_guard lock(mMutex);
        mSeekPending.store(true, std::memory_order_release);
        syncAtomicsLocked();
    }

    return true;
}

void Replayer::finishClientTickSeek() {
    mDispatch->flushCoalescedSeekMoves(mDriver);

    bool clearBulk = false;
    {
        std::lock_guard lock(mMutex);
        clearBulk = std::exchange(mClientTickBulkCatchUpActive, false);
    }
    if (clearBulk) {
        mDriver.setBulkSeekMode(false);
    }

    std::optional<bool> pauseNotify;
    int                 landedTick      = 0;
    bool                resumeAfterSeek = false;
    {
        std::lock_guard lock(mMutex);
        mActiveSeekTarget = -1;
        mExport.clearSeekRequested();
        invalidateSeekLandingLocked(mObserverRenderSnapshot, mPendingObserverPark);
        mSeekPending.store(mPendingSeekTick.has_value(), std::memory_order_release);
        landedTick = mDispatch->appliedTick();
        mClock.setCurrentAndAppliedTick(landedTick);
        if (mExport.phase() != ReplayExportTimelinePhase::Inactive) {
            mPreviewPlayheadTick = landedTick;
        }
        mClientTickClock.markTickAdvanced(std::chrono::steady_clock::now());
        resumeAfterSeek = !mActivePauseOnLanding && mExport.phase() == ReplayExportTimelinePhase::Inactive;
        mClock.setPaused(!resumeAfterSeek);
        pauseNotify = takePauseNotificationLocked();
        if (mClock.isPaused()) {
            mClientTickClock.freezePartial(0.0f);
        }
        syncAtomicsLocked();
    }

    if (pauseNotify) mDriver.onPausedChanged(*pauseNotify);
    mSeekFinishCount.fetch_add(1, std::memory_order_release);
    mDriver.onSeekFinished(landedTick, resumeAfterSeek);
    mDriver.syncPreviewAfterSeek();
}

bool Replayer::tryRedirectClientTickSeek(bool duringChunkInjection) {
    int pendingRawSnapshot = -1;
    int candidateTarget    = 0;
    bool inPlacePlan       = false;
    {
        std::lock_guard lock(mMutex);
        if (mExport.seekRequested() || mExport.phase() != ReplayExportTimelinePhase::Inactive || mActiveSeekTarget < 0
            || !mPendingSeekTick.has_value() || !mDispatch->isOpen() || mDispatch->hasDeferredSnapshot()
            || mExportForceSnapshot) {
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
        inPlacePlan = preservesPreview(clientSeekPlan(*mDispatch, candidateTarget, mSnapshotPrimed, false));
        if (!inPlacePlan) return false;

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

    if (mDriver.worldState().dimensionTransitionPending) {
        return false;
    }
    if (!mDriver.canRedirectSeekInPlace(candidateTarget, duringChunkInjection, inPlacePlan)) {
        return false;
    }

    int newTargetTick = 0;
    {
        std::lock_guard lock(mMutex);
        if (mExport.seekRequested() || mExport.phase() != ReplayExportTimelinePhase::Inactive || mActiveSeekTarget < 0
            || !mPendingSeekTick.has_value() || *mPendingSeekTick != pendingRawSnapshot
            || mPendingSeekSeq != mLastNotifiedSeekSeq) {
            return false;
        }
        int const totalTicks      = std::max(0, mClock.totalTicks());
        int const clampedPlayhead = std::clamp(pendingRawSnapshot, 0, totalTicks);
        newTargetTick             = previewWorldTargetTickLocked(clampedPlayhead);
        mPendingSeekTick.reset();
        mExportForceSnapshot  = false;
        mActivePauseOnLanding = mPendingPauseOnLanding;
        mPreviewPlayheadTick  = clampedPlayhead;
        mActiveSeekTarget     = newTargetTick;
        if (mDispatch->currentTick() < mActiveSeekTarget - kSeekParticleWindowTicks) {
            mClientTickSeekWindowEntered = false;
        }
        syncAtomicsLocked();
    }

    mDriver.onSeekRedirectedInPlace(newTargetTick);
    return true;
}

void Replayer::onTick(game::TickSample const& sample) {
    std::unique_lock owner(mArchiveOwnerMutex);
    if (!isActive() || mShuttingDown || sample.guard != mHost.clientSession().sessionState().guard) return;
    if (!checkWorldLifecycleOwned(mDriver.worldState())) return;
    if (mPreExportPresentation && exportPhase() == ReplayExportTimelinePhase::Inactive) restorePresentationOwned();
    tickClientTickOwned();
    // Publish after endClientTick, including paused ticks, mutation gates and seek landings.
    evaluateCameraPresentationOwned();
    owner.unlock();
    audio::preview::update(
        isActive(),
        isPaused(),
        isSeekPending(),
        exportPhase() != ReplayExportTimelinePhase::Inactive
    );
}

void Replayer::tickClientTickOwned() {
    notifyPendingSeekOwned();
    if (!mDriver.beginClientTick()) {
        return;
    }

    struct ClientTickGuard {
        WorldDriver& driver;
        bool         freezeLevel{false};
        ~ClientTickGuard() { driver.endClientTick(freezeLevel); }
    } guard{mDriver, false};

    auto pauseAtEnd = [&] {
        std::optional<keyframe::CameraRenderState> displayed;
        std::optional<bool> pauseNotify;
        {
            std::lock_guard lock(mMutex);
            mClock.setPaused(true);
            mClientTickClock.resetAccumulator();
            mClientTickClock.freezePartial(0.0f);
            displayed = parkPausedPreviewLocked();
            syncAtomicsLocked();
            pauseNotify = takePauseNotificationLocked();
        }
        if (displayed) presentPausedPreview(*displayed, 0.0f);
        if (pauseNotify) mDriver.onPausedChanged(*pauseNotify);
    };

    try {
        auto const world = mDriver.worldState();
        if (world.failed) {
            failReplaySession("Replay world failed");
            return;
        }

        if (!world.ready || world.dimensionTransitionPending) return;
        if (!mPublishedSnapshot->isOpen) {
            // Live and legacy sessions have no archive cursor or injection queue.
            std::optional<keyframe::CameraRenderState> displayed;
            std::optional<bool> pauseNotify;
            {
                std::lock_guard lock(mMutex);
                if (mPendingSeekTick) {
                    mPreviewPlayheadTick = *mPendingSeekTick;
                    mPendingSeekTick.reset();
                    mExport.clearSeekRequested();
                    mClock.setCurrentAndAppliedTick(mPreviewPlayheadTick);
                    mClientTickClock.markTickAdvanced(std::chrono::steady_clock::now());
                    if (mClock.isPaused()) mClientTickClock.freezePartial(0.0f);
                    if (auto const pose = sampleEntityAnchorLocked(ReplaySampleTime{mPreviewPlayheadTick, 1}, {})) {
                        mCamera.seedFreeCamera(pose->x, pose->y, pose->z, pose->yaw, pose->pitch, pose->fov);
                    }
                    invalidateSeekLandingLocked(mObserverRenderSnapshot, mPendingObserverPark);
                    mSeekPending.store(false, std::memory_order_release);
                    syncAtomicsLocked();
                } else if (mExport.phase() == ReplayExportTimelinePhase::Continuous) {
                    if (mPreviewPlayheadTick < mExport.targetTick()) {
                        mClock.setCurrentAndAppliedTick(++mPreviewPlayheadTick);
                        syncAtomicsLocked();
                    }
                } else if (!mClock.isPaused() && !mDriver.isSeekDrainPending()) {
                    int const count       = mClientTickClock.accumulateClientTick();
                    int const remaining   = std::max(0, mClock.totalTicks() - mPreviewPlayheadTick);
                    mPreviewPlayheadTick += std::min(count, remaining);
                    mClock.setCurrentAndAppliedTick(previewWorldTargetTickLocked(mPreviewPlayheadTick));
                    if (count > 0) mClientTickClock.markTickAdvanced(std::chrono::steady_clock::now());
                    if (remaining <= count) {
                        mClock.setPaused(true);
                        mClientTickClock.resetAccumulator();
                        mClientTickClock.freezePartial(0.0f);
                        displayed = parkPausedPreviewLocked();
                        pauseNotify = takePauseNotificationLocked();
                    }
                    syncAtomicsLocked();
                }
                guard.freezeLevel = mClock.isPaused() && !mFullscreenNativeControl
                                 && mExport.phase() == ReplayExportTimelinePhase::Inactive;
            }
            if (displayed) presentPausedPreview(*displayed, 0.0f);
            if (pauseNotify) mDriver.onPausedChanged(*pauseNotify);
            return;
        }

        if (!drainRequests(mDriver.sync().activeGuard())) return;
        if (mDispatch->hasDeferredSnapshot()) {
            if (gateSnapshotMutation("Driver failed to prepare mutation for snapshot") != MutationGateStatus::Ready) {
                return;
            }
            std::string snapErr;
            if (!mutateDispatch([&](auto& dispatch) { return dispatch.flushDeferredSnapshot(mDriver, &snapErr); })) {
                failReplaySession(snapErr.empty() ? "Failed to flush deferred snapshot" : snapErr);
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

        bool needWorldReady = false;
        bool needPrime      = false;
        {
            std::lock_guard lock(mMutex);
            if (!mClientTickWorldReadyNotified) {
                mClientTickWorldReadyNotified = true;
                needWorldReady                = true;
            }
            if (!mSnapshotPrimed) {
                needPrime = true;
            }
        }
        if (needWorldReady) {
            mDriver.onWorldReady();
            log::info(
                mHost.context(),
                std::format("Replay ready at tick {} ({})", getCurrentTick(), isPaused() ? "paused" : "playing")
            );
        }
        if (needPrime) {
            if (gateSnapshotMutation("Failed to prepare initial snapshot") != MutationGateStatus::Ready) return;
            std::string snapErr;
            if (!mutateDispatch([&](auto& dispatch) { return dispatch.primeInitialSnapshot(mDriver, &snapErr); })) {
                failReplaySession(snapErr.empty() ? "Failed to prime initial snapshot" : snapErr);
                return;
            }
            {
                std::lock_guard lock(mMutex);
                mSnapshotPrimed = true;
                mClock.setCurrentAndAppliedTick(mDispatch->appliedTick());
                mPreviewPlayheadTick = mClock.currentTick();
                mClientTickClock.markTickAdvanced(std::chrono::steady_clock::now());
                if (mClock.isPaused()) mClientTickClock.freezePartial(0.0f);
                if (auto const pose = sampleEntityAnchorLocked(ReplaySampleTime{0, 1}, {})) {
                    mCamera.seedFreeCamera(pose->x, pose->y, pose->z, pose->yaw, pose->pitch, pose->fov);
                }
                syncAtomicsLocked();
            }
            bool const paused = isPaused();
            mDriver.onPausedChanged(paused);
            guard.freezeLevel = paused && !isSeekPending() && !mDriver.chunkInjectionHoldsReplay()
                             && !mDriver.shouldInterruptCurrentTick();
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
            auto const drainStatus = mDriver.drainPendingInjection(injectionDeadline(), isExportSeek);
            if (drainStatus == ChunkDrainStatus::Failed) {
                failReplaySession("Chunk injection failed");
                return;
            }
            if (drainStatus == ChunkDrainStatus::HoldsReplay
                || drainStatus == ChunkDrainStatus::CompletedYieldOneTick) {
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

        if (!mDriver.chunkInjectionHoldsReplay()) {
            if (gatePendingChunkBoundarySnapshot() != MutationGateStatus::Ready) return;

            bool needDequeueSeek  = false;
            int  gateTargetTick   = 0;
            bool gateInPlace      = false;
            bool gateExportSeek   = false;
            bool gateExportActive = false;
            {
                std::lock_guard lock(mMutex);
                if (mPendingSeekTick.has_value()) {
                    // A request published during this tick must be notified before it can be consumed.
                    if (mPendingSeekSeq != mLastNotifiedSeekSeq) return;
                    needDequeueSeek  = true;
                    gateExportSeek   = mExport.seekRequested();
                    gateExportActive = mExport.phase() != ReplayExportTimelinePhase::Inactive;
                    int const total  = std::max(0, mClock.totalTicks());
                    int const raw    = *mPendingSeekTick;
                    gateTargetTick   = (!gateExportSeek && !gateExportActive)
                                         ? previewWorldTargetTickLocked(std::clamp(raw, 0, total))
                                         : std::clamp(raw, 0, total);
                    gateInPlace = preservesPreview(
                        clientSeekPlan(*mDispatch, gateTargetTick, mSnapshotPrimed, mExportForceSnapshot)
                    );
                }
            }
            if (needDequeueSeek) {
                auto const seekGate = mDriver.prepareMutationForSeek(gateTargetTick, gateInPlace);
                if (seekGate == MutationGateStatus::Failed) {
                    failReplaySession("Driver failed to prepare mutation for seek");
                    return;
                }
                if (seekGate == MutationGateStatus::Wait) {
                    return;
                }

                int  targetTick        = -1;
                bool pendingExportSeek = false;
                bool pendingForceSnap  = false;
                {
                    std::lock_guard lock(mMutex);
                    if (mPendingSeekTick.has_value()) {
                        if (mPendingSeekSeq != mLastNotifiedSeekSeq) return;
                        int const rawSeek    = *mPendingSeekTick;
                        int const totalTicks = std::max(0, mClock.totalTicks());
                        mPendingSeekTick.reset();
                        pendingForceSnap      = std::exchange(mExportForceSnapshot, false);
                        pendingExportSeek     = mExport.seekRequested();
                        bool const exportAct  = mExport.phase() != ReplayExportTimelinePhase::Inactive;
                        mActivePauseOnLanding = pendingExportSeek || exportAct || mPendingPauseOnLanding;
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
                        failReplaySession(seekErr.empty() ? "Failed to begin seek" : seekErr);
                        return;
                    }
                    if (activeSeekTarget() < 0) {
                        guard.freezeLevel = isPaused() && !mDriver.isSeekDrainPending();
                        return;
                    }
                    if (startedSnapshot) {
                        bool hasDef = false;
                        {
                            std::lock_guard lock(mMutex);
                            hasDef = mDispatch->hasDeferredSnapshot();
                        }
                        if (hasDef || mDriver.worldState().dimensionTransitionPending) {
                            return;
                        }
                    }
                }
            }
        }

        if (mDriver.chunkInjectionHoldsReplay()) {
            {
                std::lock_guard lock(mMutex);
                isExportSeek   = mExport.seekRequested();
                isExportActive = mExport.phase() != ReplayExportTimelinePhase::Inactive;
                hasActiveSeek  = mActiveSeekTarget >= 0;
            }
            auto const status = mDriver.drainPendingInjection(injectionDeadline(), isExportSeek);
            if (status == ChunkDrainStatus::Failed) {
                failReplaySession("Chunk injection failed");
                return;
            }
            if (status == ChunkDrainStatus::HoldsReplay || status == ChunkDrainStatus::CompletedYieldOneTick) {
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
                    auto const status = mDriver.drainPendingInjection(injectDeadline, isExportSeek);
                    if (status == ChunkDrainStatus::Failed) {
                        failReplaySession("Chunk injection failed during seek");
                        return;
                    }
                    if (status == ChunkDrainStatus::HoldsReplay || status == ChunkDrainStatus::CompletedYieldOneTick) {
                        break;
                    }
                }

                if (mDriver.worldState().dimensionTransitionPending) {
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
                    if (mDriver.chunkInjectionHoldsReplay()) {
                        break;
                    }
                }

                bool const wantBulkCatchUp = !isExportSeek && !mDriver.chunkInjectionHoldsReplay()
                                          && currentTick < activeSeekTarget - kSeekParticleWindowTicks;
                if (wantBulkCatchUp != bulkActive) {
                    if (!wantBulkCatchUp) {
                        mDispatch->flushCoalescedSeekMoves(mDriver);
                    }
                    {
                        std::lock_guard lock(mMutex);
                        mClientTickBulkCatchUpActive = wantBulkCatchUp;
                    }
                    mDriver.setBulkSeekMode(wantBulkCatchUp);
                } else if (!wantBulkCatchUp) {
                    mDispatch->flushCoalescedSeekMoves(mDriver);
                }

                mDriver.beforeSeekCatchUpTick(currentTick, activeSeekTarget, isExportSeek, wantBulkCatchUp);

                bool        reachedEnd = false;
                std::string stepErr;
                if (!mutateDispatch([&](auto& dispatch) {
                        return dispatch.stepOneTick(mDriver, wantBulkCatchUp, reachedEnd, &stepErr);
                    })) {
                    failReplaySession(stepErr.empty() ? "Failed to step tick during seek" : stepErr);
                    return;
                }
                if (reachedEnd) {
                    if (!mDriver.flushSeekLandingChunks()) {
                        failReplaySession("Failed to flush seek landing chunks at end of replay");
                        return;
                    }
                    if (mDriver.chunkInjectionHoldsReplay()) {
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
                mDriver.afterReplayTickAdvanced(wantBulkCatchUp);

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
                if (!mDriver.flushSeekLandingChunks()) {
                    failReplaySession("Failed to flush seek landing chunks");
                    return;
                }
                if (mDriver.chunkInjectionHoldsReplay()) {
                    return;
                }
                finishClientTickSeek();
                std::lock_guard lock(mMutex);
                guard.freezeLevel = mClock.isPaused() && !mDriver.isSeekDrainPending()
                                 && mExport.phase() == ReplayExportTimelinePhase::Inactive;
            }
            return;
        }

        // An active seek drives its own drain. Once landed, no preview or export tick may overtake it.
        if (mDriver.isSeekDrainPending()) return;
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
                    failReplaySession("Continuous export replay tick moved past its frame target");
                    return;
                }
                if (currentTick < exportPhaseTarget) {
                    if (!mDriver.isReplaySettled() || mDriver.isWaitingForScreenClose()) return;
                    bool        reachedEnd = false;
                    std::string stepErr;
                    if (!mutateDispatch([&](auto& dispatch) {
                            return dispatch.stepOneTick(mDriver, false, reachedEnd, &stepErr);
                        })) {
                        failReplaySession(stepErr.empty() ? "Failed to step continuous export tick" : stepErr);
                        return;
                    }
                    if (reachedEnd) {
                        failReplaySession("Replay ended before the continuous export frame target");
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
                    mDriver.afterReplayTickAdvanced(false);
                }
            }
            return;
        }

        auto const prepareFreezeSeek = [&](int target) {
            bool inPlace;
            {
                std::lock_guard lock(mMutex);
                inPlace = preservesPreview(clientSeekPlan(*mDispatch, target, mSnapshotPrimed, false));
            }
            auto const gate = mDriver.prepareMutationForSeek(target, inPlace);
            if (gate == MutationGateStatus::Failed) failReplaySession("Driver failed to prepare freeze-track seek");
            if (gate != MutationGateStatus::Ready) return false;
            mDriver.onSeekRequested(target, false, false);
            return true;
        };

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
            if (currentTick != desiredWorldTick && !mDriver.chunkInjectionHoldsReplay()
                && !mDriver.worldState().dimensionTransitionPending && !hasDef) {
                if (!prepareFreezeSeek(desiredWorldTick)) return;
                {
                    std::lock_guard lock(mMutex);
                    mActivePauseOnLanding = mClock.isPaused();
                }
                bool        startedSnapshot = false;
                std::string seekErr;
                if (!beginClientTickSeek(desiredWorldTick, false, false, startedSnapshot, &seekErr)) {
                    failReplaySession(seekErr.empty() ? "Failed to begin freeze-track seek" : seekErr);
                }
                return;
            }
            if (paused) {
                guard.freezeLevel = !mDriver.chunkInjectionHoldsReplay();
                mDriver.holdItemUseBetweenTicks();
                return;
            }
        }

        int  ticksToAdvance = 0;
        bool hasFreeze      = false;
        {
            std::lock_guard lock(mMutex);
            ticksToAdvance = mClientTickClock.accumulateClientTick();
            hasFreeze      = keyframe::hasActiveFreezeTrack(mClock.freezeTrack());
        }

        if (!hasFreeze) {
            if (ticksToAdvance == 0) {
                mDriver.holdItemUseBetweenTicks();
            }
            for (int tick = 0; tick < ticksToAdvance; ++tick) {
                if (mDriver.isSeekDrainPending() || mDriver.chunkInjectionHoldsReplay()
                    || mDriver.worldState().dimensionTransitionPending) {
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
                mDriver.beforePreviewTickAdvance(before + 1);
                bool        reachedEnd = false;
                std::string stepErr;
                if (!mutateDispatch([&](auto& dispatch) {
                        return dispatch.stepOneTick(mDriver, false, reachedEnd, &stepErr);
                    })) {
                    failReplaySession(stepErr.empty() ? "Failed to advance preview tick" : stepErr);
                    return;
                }
                if (reachedEnd) {
                    pauseAtEnd();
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
                mDriver.afterReplayTickAdvanced(false);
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
                !mDriver.chunkInjectionHoldsReplay() && !mDriver.worldState().dimensionTransitionPending && !hasDef;
            guard.freezeLevel = settled && (isPausedNow || !nextWillAdvance);
        } else {
            bool worldAdvanced = false;
            for (int tick = 0; tick < ticksToAdvance; ++tick) {
                if (mDriver.isSeekDrainPending() || mDriver.chunkInjectionHoldsReplay()
                    || mDriver.worldState().dimensionTransitionPending) {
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
                            hitEnd = true;
                        } else {
                            nextPlayhead  = playheadNow + 1;
                            nextWorldTick = previewWorldTargetTickLocked(nextPlayhead);
                        }
                    }
                }
                if (hitEnd) pauseAtEnd();
                if (hasDef || hitEnd) {
                    break;
                }
                mDriver.beforePreviewTickAdvance(nextPlayhead);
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
                            return dispatch.stepOneTick(mDriver, false, reachedEnd, &stepErr);
                        })) {
                        failReplaySession(stepErr.empty() ? "Failed to advance freeze-track preview tick" : stepErr);
                        return;
                    }
                    if (reachedEnd) {
                        pauseAtEnd();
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
                    mDriver.afterReplayTickAdvanced(false);
                    continue;
                }
                if (mDriver.chunkInjectionHoldsReplay()) {
                    break;
                }
                if (!prepareFreezeSeek(nextWorldTick)) return;
                {
                    std::lock_guard lock(mMutex);
                    mPreviewPlayheadTick  = nextPlayhead;
                    mActivePauseOnLanding = mClock.isPaused();
                    syncAtomicsLocked();
                }
                bool        startedSnapshot = false;
                std::string seekErr;
                if (!beginClientTickSeek(nextWorldTick, false, false, startedSnapshot, &seekErr)) {
                    failReplaySession(seekErr.empty() ? "Failed to begin freeze-track jump seek" : seekErr);
                    return;
                }
                if (mDriver.worldState().dimensionTransitionPending) {
                    return;
                }
                break;
            }
            if (!worldAdvanced) {
                mDriver.holdItemUseBetweenTicks();
            }
            bool worldFrozen     = false;
            bool nextWillAdvance = false;
            bool hasDef          = false;
            bool isPausedNow     = false;
            {
                std::lock_guard lock(mMutex);
                worldFrozen     = mPreviewFreeze.load(std::memory_order_relaxed) == PreviewFreeze::Frozen;
                nextWillAdvance = mClientTickClock.nextClientTickWillAdvance();
                hasDef          = mDispatch->hasDeferredSnapshot();
                isPausedNow     = mClock.isPaused();
            }
            bool const settled =
                !mDriver.chunkInjectionHoldsReplay() && !mDriver.worldState().dimensionTransitionPending && !hasDef;
            guard.freezeLevel = settled && (isPausedNow || worldFrozen || (!worldAdvanced && !nextWillAdvance));
        }
    } catch (std::exception const& e) {
        failReplaySession(e.what());
    } catch (...) {
        failReplaySession("Unknown exception in Replayer::onTick");
    }
}

} // namespace playback::core::replay
