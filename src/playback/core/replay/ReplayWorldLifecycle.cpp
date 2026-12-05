#include "playback/core/replay/ReplayWorldLifecycle.h"

#include "playback/core/util/PathUtf8.h"
#include "playback/ports/PlatformHost.h"

#include <algorithm>
#include <cmath>
#include <system_error>
#include <utility>
#include <vector>

namespace playback::core::replay {

namespace {

constexpr float kLeaveSettleSec   = 0.4f;
constexpr float kLaunchSettleSec  = 0.5f;
constexpr float kDeleteGraceSec   = 1.0f;
constexpr float kLeaveTimeoutSec  = 30.0f;
constexpr float kLaunchTimeoutSec = 120.0f;
constexpr float kDeleteTimeoutSec = 30.0f;
constexpr float kMaxTickDtSec     = 0.25f;

void removeWorldDirIfPresent(std::filesystem::path const& worldDir) {
    if (worldDir.empty()) {
        return;
    }
    std::error_code ec;
    if (std::filesystem::exists(worldDir, ec) && !ec) {
        std::filesystem::remove_all(worldDir, ec);
    }
}

} // namespace

void ReplayWorldLifecycle::clearActiveWorldLocked() noexcept {
    mActiveLevelId.clear();
    mActiveLevelName.clear();
    mActiveWorldDir.clear();
    mHasLaunchedReplayWorld.store(false, std::memory_order_release);
    mLaunchResult.reset();
}

void ReplayWorldLifecycle::resetTimersLocked() noexcept {
    mWorldPhaseElapsedSec  = 0.0f;
    mLeaveSettleSec        = 0.0f;
    mLaunchSettleSec       = 0.0f;
    mLeaveGraceSec         = 0.0f;
    mDeleteAsyncDispatched = false;
}

void ReplayWorldLifecycle::sweepOrphanWorldsIfIdle(ports::IGameRuntime& runtime) {
    if (mPhase.load(std::memory_order_acquire) != ReplayWorldPhase::Idle) {
        return;
    }
    if (runtime.isInWorld() || runtime.isInServer()) {
        return;
    }

    std::filesystem::path const worldsRoot = runtime.worldsRootPath();
    if (worldsRoot.empty()) {
        return;
    }

    auto const caps     = runtime.capabilities();
    auto const staleIds = findStaleReplayWorldIds(worldsRoot);
    for (auto const& staleId : staleIds) {
        ports::logInfo("ReplayWorldLifecycle: sweeping stale replay world id={}", staleId);
        if (caps.worldLaunch) {
            runtime.deleteWorldAsync(staleId, worldsRoot);
        } else {
            removeWorldDirIfPresent(worldsRoot / util::utf8ToPath(staleId));
        }
    }
    mOrphanSweepDone.store(true, std::memory_order_release);
}

ReplayWorldLifecycle::StartWorldOutcome
ReplayWorldLifecycle::beginReplayWorld(ports::IGameRuntime& runtime, ReplayWorldSpec const& spec) {
    if (isTransitioning()) {
        return {false, false, "replay world transition already in progress"};
    }

    auto const                  caps       = runtime.capabilities();
    std::filesystem::path const worldsRoot = runtime.worldsRootPath();
    bool const                  inWorld    = runtime.isInWorld();
    bool const                  inServer   = runtime.isInServer();

    if (caps.worldLaunch && !worldsRoot.empty()) {
        std::string const newWorldId = createReplayWorldId();
        std::string       worldErr;
        if (!createReplayWorldDirectory(worldsRoot, newWorldId, spec, worldErr)) {
            ports::logError("ReplayWorldLifecycle: failed to create replay world: {}", worldErr);
            return {
                false,
                false,
                worldErr.empty() ? std::string("failed to create replay world") : std::move(worldErr),
            };
        }

        std::string const             launchLevelName =
            spec.levelName.empty() ? std::string("Playback Replay") : spec.levelName;
        bool                          pendingLeaveExistingWorld = false;
        bool                          pendingLaunchWorld        = false;
        std::shared_ptr<LaunchResult> launchResult;
        std::vector<std::string>      immediateDeletes;

        {
            std::lock_guard lock(mMutex);
            if (isTransitioning()) {
                removeWorldDirIfPresent(worldsRoot / util::utf8ToPath(newWorldId));
                return {false, false, "replay world transition already in progress"};
            }

            if (mPhase.load(std::memory_order_acquire) == ReplayWorldPhase::InReplayWorld
                && mHasLaunchedReplayWorld.load(std::memory_order_acquire) && !mActiveLevelId.empty()) {
                if (!mPendingDeleteWorldId.empty()) {
                    if (!inWorld && !inServer) {
                        immediateDeletes.push_back(std::move(mPendingDeleteWorldId));
                    } else {
                        mOrphanSweepDone.store(false, std::memory_order_release);
                    }
                }
                if (!inWorld && !inServer) {
                    immediateDeletes.push_back(std::move(mActiveLevelId));
                    mPendingDeleteWorldId.clear();
                    mPendingDeleteWorldDir.clear();
                } else {
                    mPendingDeleteWorldId  = std::move(mActiveLevelId);
                    mPendingDeleteWorldDir = std::move(mActiveWorldDir);
                }
            }

            mActiveLevelId   = newWorldId;
            mActiveLevelName = launchLevelName;
            mActiveWorldDir  = worldsRoot / util::utf8ToPath(newWorldId);
            mHasLaunchedReplayWorld.store(true, std::memory_order_release);
            resetTimersLocked();

            if (inWorld || inServer) {
                mPhase.store(ReplayWorldPhase::LeavingExistingWorld, std::memory_order_release);
                mLaunchResult.reset();
                pendingLeaveExistingWorld = inWorld;
            } else {
                mPhase.store(ReplayWorldPhase::LaunchingWorld, std::memory_order_release);
                launchResult       = std::make_shared<LaunchResult>();
                mLaunchResult      = launchResult;
                pendingLaunchWorld = true;
            }
        }

        for (auto const& oldId : immediateDeletes) {
            runtime.deleteWorldAsync(oldId, worldsRoot);
        }
        runtime.setReplayIsolation(true, false, false);
        if (pendingLeaveExistingWorld) {
            runtime.requestLeaveWorldAsync();
        }
        if (pendingLaunchWorld) {
            runtime.launchWorldAsync(
                newWorldId,
                launchLevelName,
                [result = std::move(launchResult)](bool ok, std::string error) {
                    if (!result) {
                        return;
                    }
                    {
                        std::lock_guard lock(result->mutex);
                        result->ok    = ok;
                        result->error = std::move(error);
                    }
                    result->ready.store(true, std::memory_order_release);
                }
            );
        }
        return {true, false, {}};
    }

    if (inWorld) {
        std::lock_guard lock(mMutex);
        clearActiveWorldLocked();
        mPendingDeleteWorldId.clear();
        mPendingDeleteWorldDir.clear();
        resetTimersLocked();
        mPhase.store(ReplayWorldPhase::InReplayWorld, std::memory_order_release);
        return {true, true, {}};
    }

    ports::logWarn("ReplayWorldLifecycle: replay world launcher not ready and not in world");
    return {false, false, "replay world launcher not ready and not in world"};
}

void ReplayWorldLifecycle::beginStop(ports::IGameRuntime& runtime) {
    bool const                  inWorld    = runtime.isInWorld();
    bool const                  inServer   = runtime.isInServer();
    bool const                  leaveDone  = runtime.isLeaveWorldDone();
    std::filesystem::path const worldsRoot = runtime.worldsRootPath();

    bool                     shouldRequestLeave   = false;
    bool                     shouldClearIsolation = false;
    bool                     shouldDeleteAsync    = false;
    std::string              deleteAsyncWorldId;
    std::vector<std::string> extraWorldIdsToDelete;

    {
        std::lock_guard        lock(mMutex);
        ReplayWorldPhase const currentPhase = mPhase.load(std::memory_order_acquire);
        bool const             launched     = mHasLaunchedReplayWorld.load(std::memory_order_acquire);

        if ((currentPhase == ReplayWorldPhase::InReplayWorld || currentPhase == ReplayWorldPhase::LaunchingWorld
             || currentPhase == ReplayWorldPhase::LeavingExistingWorld)
            && launched && !mActiveLevelId.empty()) {
            if (!mPendingDeleteWorldId.empty()) {
                if (!inWorld && !inServer) {
                    extraWorldIdsToDelete.push_back(std::move(mPendingDeleteWorldId));
                } else {
                    mOrphanSweepDone.store(false, std::memory_order_release);
                }
                mPendingDeleteWorldId.clear();
                mPendingDeleteWorldDir.clear();
            }

            mPendingDeleteWorldId  = std::move(mActiveLevelId);
            mPendingDeleteWorldDir = std::move(mActiveWorldDir);
            clearActiveWorldLocked();
            resetTimersLocked();
            shouldClearIsolation = true;

            if (!inWorld && !inServer) {
                mPhase.store(ReplayWorldPhase::DeletingWorld, std::memory_order_release);
                if (leaveDone && !mPendingDeleteWorldId.empty() && !worldsRoot.empty()) {
                    shouldDeleteAsync      = true;
                    deleteAsyncWorldId     = mPendingDeleteWorldId;
                    mDeleteAsyncDispatched = true;
                }
            } else {
                mPhase.store(ReplayWorldPhase::LeavingReplayWorld, std::memory_order_release);
                shouldRequestLeave = true;
            }
        } else if (currentPhase != ReplayWorldPhase::LeavingReplayWorld
                   && currentPhase != ReplayWorldPhase::DeletingWorld) {
            clearActiveWorldLocked();
            resetTimersLocked();
            mPhase.store(ReplayWorldPhase::Idle, std::memory_order_release);
            shouldClearIsolation = true;
        } else {
            shouldClearIsolation = true;
        }
    }

    if (shouldClearIsolation) {
        runtime.setReplayIsolation(false, false, false);
    }
    if (!worldsRoot.empty()) {
        for (auto const& worldId : extraWorldIdsToDelete) {
            runtime.deleteWorldAsync(worldId, worldsRoot);
        }
    }
    if (shouldRequestLeave) {
        runtime.requestLeaveWorldAsync();
    }
    if (shouldDeleteAsync && !deleteAsyncWorldId.empty() && !worldsRoot.empty()) {
        runtime.deleteWorldAsync(deleteAsyncWorldId, worldsRoot);
    }
}

ReplayWorldLifecycle::TickOutcome ReplayWorldLifecycle::tick(ports::IGameRuntime& runtime, float dtSeconds) {
    float const dt = std::isfinite(dtSeconds) ? std::clamp(dtSeconds, 0.0f, kMaxTickDtSec) : 0.0f;

    if (!mOrphanSweepDone.load(std::memory_order_acquire)
        && mPhase.load(std::memory_order_acquire) == ReplayWorldPhase::Idle) {
        sweepOrphanWorldsIfIdle(runtime);
    }

    bool const                  inWorld    = runtime.isInWorld();
    bool const                  inServer   = runtime.isInServer();
    bool const                  leaveDone  = runtime.isLeaveWorldDone();
    std::filesystem::path const worldsRoot = runtime.worldsRootPath();

    TickOutcome                   outcome{};
    std::vector<std::string>      worldIdsToDelete;
    bool                          shouldRequestLeave         = false;
    bool                          shouldLaunchWorld          = false;
    bool                          shouldArmReplayIsolation   = false;
    bool                          shouldJoinReplayIsolation  = false;
    bool                          shouldClearReplayIsolation = false;
    bool                          shouldCallDeleteAsync      = false;
    std::string                   deleteAsyncWorldId;
    std::string                   launchWorldId;
    std::string                   launchLevelName;
    std::shared_ptr<LaunchResult> newLaunchResult;
    bool                          checkFallbackRemoveAll = false;
    std::filesystem::path         fallbackRemoveDir;

    {
        std::lock_guard lock(mMutex);

        switch (mPhase.load(std::memory_order_acquire)) {
        case ReplayWorldPhase::Idle:
            break;

        case ReplayWorldPhase::LeavingExistingWorld: {
            mWorldPhaseElapsedSec += dt;
            if (!inWorld && !inServer && leaveDone) {
                mLeaveSettleSec += dt;
                if (mLeaveSettleSec >= kLeaveSettleSec) {
                    if (!mPendingDeleteWorldId.empty()) {
                        worldIdsToDelete.push_back(std::move(mPendingDeleteWorldId));
                        mPendingDeleteWorldId.clear();
                        mPendingDeleteWorldDir.clear();
                    }
                    mPhase.store(ReplayWorldPhase::LaunchingWorld, std::memory_order_release);
                    resetTimersLocked();
                    newLaunchResult          = std::make_shared<LaunchResult>();
                    mLaunchResult            = newLaunchResult;
                    shouldLaunchWorld        = true;
                    shouldArmReplayIsolation = true;
                    launchWorldId            = mActiveLevelId;
                    launchLevelName          = mActiveLevelName;
                }
            } else {
                mLeaveSettleSec = 0.0f;
            }

            if (!shouldLaunchWorld && mWorldPhaseElapsedSec >= kLeaveTimeoutSec) {
                if (!mActiveLevelId.empty()) {
                    worldIdsToDelete.push_back(std::move(mActiveLevelId));
                }
                if (!mPendingDeleteWorldId.empty()) {
                    if (!inWorld && !inServer) {
                        worldIdsToDelete.push_back(std::move(mPendingDeleteWorldId));
                    } else {
                        mOrphanSweepDone.store(false, std::memory_order_release);
                    }
                    mPendingDeleteWorldId.clear();
                    mPendingDeleteWorldDir.clear();
                }
                clearActiveWorldLocked();
                resetTimersLocked();
                shouldClearReplayIsolation = true;
                mPhase.store(ReplayWorldPhase::Idle, std::memory_order_release);
                outcome.launchFailed  = true;
                outcome.failureReason = "timed out leaving existing world";
                ports::logWarn("ReplayWorldLifecycle: timed out leaving existing world");
            }
            break;
        }

        case ReplayWorldPhase::LaunchingWorld: {
            mWorldPhaseElapsedSec += dt;

            bool        launchResultReady = false;
            bool        launchResultOk    = false;
            std::string launchResultError;
            if (mLaunchResult && mLaunchResult->ready.load(std::memory_order_acquire)) {
                launchResultReady = true;
                std::lock_guard resLock(mLaunchResult->mutex);
                launchResultOk    = mLaunchResult->ok;
                launchResultError = mLaunchResult->error;
            }

            if (launchResultReady && !launchResultOk) {
                if (!mActiveLevelId.empty()) {
                    if (!inWorld && !inServer) {
                        worldIdsToDelete.push_back(std::move(mActiveLevelId));
                    } else {
                        mOrphanSweepDone.store(false, std::memory_order_release);
                    }
                }
                clearActiveWorldLocked();
                resetTimersLocked();
                shouldClearReplayIsolation = true;
                mPhase.store(ReplayWorldPhase::Idle, std::memory_order_release);

                std::string const reason =
                    launchResultError.empty() ? std::string("unknown error") : std::move(launchResultError);
                outcome.launchFailed  = true;
                outcome.failureReason = reason;
                ports::logWarn("ReplayWorldLifecycle: replay world launch failed: {}", reason);
            } else if (inWorld) {
                mLaunchSettleSec += dt;
                if (mLaunchSettleSec >= kLaunchSettleSec) {
                    ports::logInfo(
                        "ReplayWorldLifecycle: entered replay world id={} elapsed={:.1f}s",
                        mActiveLevelId,
                        mWorldPhaseElapsedSec
                    );
                    mPhase.store(ReplayWorldPhase::InReplayWorld, std::memory_order_release);
                    resetTimersLocked();
                    shouldJoinReplayIsolation      = true;
                    outcome.justEnteredReplayWorld = true;
                }
            } else {
                mLaunchSettleSec = 0.0f;
            }

            if (mPhase.load(std::memory_order_acquire) == ReplayWorldPhase::LaunchingWorld
                && mWorldPhaseElapsedSec >= kLaunchTimeoutSec) {
                std::string           failedId  = std::move(mActiveLevelId);
                std::filesystem::path failedDir = std::move(mActiveWorldDir);
                clearActiveWorldLocked();
                resetTimersLocked();
                shouldClearReplayIsolation = true;
                ports::logWarn(
                    "ReplayWorldLifecycle: timed out launching replay world id={} inWorld={} inServer={}",
                    failedId,
                    inWorld,
                    inServer
                );
                outcome.launchFailed  = true;
                outcome.failureReason = "timed out launching replay world";

                if ((inWorld || inServer) && !failedId.empty()) {
                    mPendingDeleteWorldId  = std::move(failedId);
                    mPendingDeleteWorldDir = std::move(failedDir);
                    mPhase.store(ReplayWorldPhase::LeavingReplayWorld, std::memory_order_release);
                    shouldRequestLeave = true;
                } else {
                    if (!failedId.empty()) {
                        worldIdsToDelete.push_back(std::move(failedId));
                    }
                    mPhase.store(ReplayWorldPhase::Idle, std::memory_order_release);
                }
            }
            break;
        }

        case ReplayWorldPhase::InReplayWorld:
            if (!inWorld && !inServer) {
                bool const launched = mHasLaunchedReplayWorld.load(std::memory_order_acquire);
                if (launched && !mActiveLevelId.empty()) {
                    ports::logInfo("ReplayWorldLifecycle: left replay world externally id={}", mActiveLevelId);
                    shouldClearReplayIsolation = true;
                    mPendingDeleteWorldId      = std::move(mActiveLevelId);
                    mPendingDeleteWorldDir     = std::move(mActiveWorldDir);
                    clearActiveWorldLocked();
                    resetTimersLocked();
                    mPhase.store(ReplayWorldPhase::DeletingWorld, std::memory_order_release);
                    if (leaveDone && !worldsRoot.empty()) {
                        shouldCallDeleteAsync  = true;
                        deleteAsyncWorldId     = mPendingDeleteWorldId;
                        mDeleteAsyncDispatched = true;
                    }
                } else {
                    clearActiveWorldLocked();
                    resetTimersLocked();
                    mPhase.store(ReplayWorldPhase::Idle, std::memory_order_release);
                    outcome.justFinishedCleanup = true;
                }
            }
            break;

        case ReplayWorldPhase::LeavingReplayWorld: {
            mWorldPhaseElapsedSec += dt;
            if (!inWorld && !inServer && leaveDone) {
                mPhase.store(ReplayWorldPhase::DeletingWorld, std::memory_order_release);
                resetTimersLocked();
                if (!mPendingDeleteWorldId.empty() && !worldsRoot.empty()) {
                    shouldCallDeleteAsync  = true;
                    deleteAsyncWorldId     = mPendingDeleteWorldId;
                    mDeleteAsyncDispatched = true;
                }
            } else if (mWorldPhaseElapsedSec >= kLeaveTimeoutSec) {
                ports::logWarn(
                    "ReplayWorldLifecycle: leaving replay world timed out id={} inWorld={} inServer={} "
                    "leaveDone={}; deferring cleanup to orphan sweep",
                    mPendingDeleteWorldId,
                    inWorld,
                    inServer,
                    leaveDone
                );
                mPendingDeleteWorldId.clear();
                mPendingDeleteWorldDir.clear();
                clearActiveWorldLocked();
                resetTimersLocked();
                mOrphanSweepDone.store(false, std::memory_order_release);
                shouldClearReplayIsolation = true;
                mPhase.store(ReplayWorldPhase::Idle, std::memory_order_release);
                outcome.justFinishedCleanup = true;
            }
            break;
        }

        case ReplayWorldPhase::DeletingWorld: {
            mWorldPhaseElapsedSec += dt;
            bool const readyToDelete = (!inWorld && !inServer && leaveDone);
            if (readyToDelete) {
                if (!mDeleteAsyncDispatched && !mPendingDeleteWorldId.empty() && !worldsRoot.empty()) {
                    shouldCallDeleteAsync  = true;
                    deleteAsyncWorldId     = mPendingDeleteWorldId;
                    mDeleteAsyncDispatched = true;
                }
                mLeaveGraceSec += dt;
            } else {
                mLeaveGraceSec = 0.0f;
            }

            if (readyToDelete && mLeaveGraceSec >= kDeleteGraceSec) {
                if (!mPendingDeleteWorldId.empty()) {
                    ports::logInfo(
                        "ReplayWorldLifecycle: finishing cleanup of replay world id={}",
                        mPendingDeleteWorldId
                    );
                }
                if (!mPendingDeleteWorldDir.empty()) {
                    checkFallbackRemoveAll = true;
                    fallbackRemoveDir      = std::move(mPendingDeleteWorldDir);
                } else if (!mPendingDeleteWorldId.empty() && !worldsRoot.empty()) {
                    checkFallbackRemoveAll = true;
                    fallbackRemoveDir      = worldsRoot / util::utf8ToPath(mPendingDeleteWorldId);
                }
                mPendingDeleteWorldId.clear();
                mPendingDeleteWorldDir.clear();
                clearActiveWorldLocked();
                resetTimersLocked();
                shouldClearReplayIsolation = true;
                mPhase.store(ReplayWorldPhase::Idle, std::memory_order_release);
                outcome.justFinishedCleanup = true;
            } else if (mWorldPhaseElapsedSec >= kDeleteTimeoutSec) {
                ports::logWarn(
                    "ReplayWorldLifecycle: deleting replay world timed out id={} inWorld={} inServer={} "
                    "leaveDone={}; deferring cleanup to orphan sweep",
                    mPendingDeleteWorldId,
                    inWorld,
                    inServer,
                    leaveDone
                );
                mPendingDeleteWorldId.clear();
                mPendingDeleteWorldDir.clear();
                clearActiveWorldLocked();
                resetTimersLocked();
                mOrphanSweepDone.store(false, std::memory_order_release);
                shouldClearReplayIsolation = true;
                mPhase.store(ReplayWorldPhase::Idle, std::memory_order_release);
                outcome.justFinishedCleanup = true;
            }
            break;
        }
        }
    }

    if (shouldClearReplayIsolation) {
        runtime.setReplayIsolation(false, false, false);
    }
    if (shouldArmReplayIsolation) {
        runtime.setReplayIsolation(true, false, false);
    }
    if (shouldJoinReplayIsolation) {
        runtime.setReplayIsolation(true, true, true);
    }
    if (!worldsRoot.empty()) {
        for (auto const& worldId : worldIdsToDelete) {
            runtime.deleteWorldAsync(worldId, worldsRoot);
        }
    }
    if (shouldCallDeleteAsync && !deleteAsyncWorldId.empty() && !worldsRoot.empty()) {
        runtime.deleteWorldAsync(deleteAsyncWorldId, worldsRoot);
    }
    if (checkFallbackRemoveAll) {
        removeWorldDirIfPresent(fallbackRemoveDir);
    }
    if (shouldRequestLeave) {
        runtime.requestLeaveWorldAsync();
    }
    if (shouldLaunchWorld && !launchWorldId.empty()) {
        runtime.launchWorldAsync(
            launchWorldId,
            launchLevelName,
            [result = std::move(newLaunchResult)](bool ok, std::string error) {
                if (!result) {
                    return;
                }
                {
                    std::lock_guard lock(result->mutex);
                    result->ok    = ok;
                    result->error = std::move(error);
                }
                result->ready.store(true, std::memory_order_release);
            }
        );
    }

    return outcome;
}

ReplayWorldPhase ReplayWorldLifecycle::phase() const noexcept {
    return mPhase.load(std::memory_order_acquire);
}

bool ReplayWorldLifecycle::hasJoinedReplayWorld() const noexcept {
    return phase() == ReplayWorldPhase::InReplayWorld;
}

bool ReplayWorldLifecycle::hasLaunchedReplayWorld() const noexcept {
    return mHasLaunchedReplayWorld.load(std::memory_order_acquire);
}

bool ReplayWorldLifecycle::isTransitioning() const noexcept {
    ReplayWorldPhase const currentPhase = mPhase.load(std::memory_order_acquire);
    return currentPhase == ReplayWorldPhase::LeavingExistingWorld
        || currentPhase == ReplayWorldPhase::LaunchingWorld
        || currentPhase == ReplayWorldPhase::LeavingReplayWorld
        || currentPhase == ReplayWorldPhase::DeletingWorld;
}

std::string ReplayWorldLifecycle::statusBanner() const {
    switch (mPhase.load(std::memory_order_acquire)) {
    case ReplayWorldPhase::LeavingExistingWorld:
    case ReplayWorldPhase::LaunchingWorld:
        return "Opening replay world...";
    case ReplayWorldPhase::LeavingReplayWorld:
    case ReplayWorldPhase::DeletingWorld:
        return "Closing replay world...";
    case ReplayWorldPhase::Idle:
    case ReplayWorldPhase::InReplayWorld:
    default:
        return {};
    }
}

std::string ReplayWorldLifecycle::activeLevelId() const {
    std::lock_guard lock(mMutex);
    return mActiveLevelId;
}

std::filesystem::path ReplayWorldLifecycle::activeWorldDir() const {
    std::lock_guard lock(mMutex);
    return mActiveWorldDir;
}

void ReplayWorldLifecycle::reset() noexcept {
    std::lock_guard lock(mMutex);
    mPhase.store(ReplayWorldPhase::Idle, std::memory_order_release);
    mOrphanSweepDone.store(false, std::memory_order_release);
    mPendingDeleteWorldId.clear();
    mPendingDeleteWorldDir.clear();
    clearActiveWorldLocked();
    resetTimersLocked();
}

} // namespace playback::core::replay
