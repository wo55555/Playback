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

void ReplayWorldLifecycle::dispatchLaunch(ports::IGameRuntime& runtime, uint64_t generation) {
    std::lock_guard             dispatchLock(mLaunchDispatchMutex);
    std::weak_ptr<LaunchResult> pending;
    std::string                 levelId;
    ReplayWorldSpec             spec;
    {
        std::lock_guard lock(mMutex);
        // A phase-change callback may have stopped or replaced this launch.
        if (phase() != ReplayWorldPhase::LaunchingWorld || generation != mLaunchGeneration) {
            return;
        }
        mLaunchResult = std::make_shared<LaunchResult>(generation);
        pending       = mLaunchResult;
        levelId       = mActiveLevelId;
        spec          = mActiveSpec;
    }
    runtime.launchWorldAsync(std::move(levelId), std::move(spec), [pending](bool ok, std::string error) {
        if (auto result = pending.lock()) {
            std::lock_guard lock(result->mutex);
            result->ok    = ok;
            result->error = std::move(error);
            result->ready.store(true, std::memory_order_release);
        }
    });
}

bool ReplayWorldLifecycle::matchesLaunchLocked(ports::ActiveWorldIdentity const& identity, bool inServer) const {
    return !inServer && !identity.isRemoteServer
        && (mPreLaunchWorldSessionId == 0 || identity.worldSessionId != mPreLaunchWorldSessionId)
        && (identity.levelId.empty() || mActiveLevelId.empty() || identity.levelId == mActiveLevelId)
        && (identity.worldName.empty() || mExpectedWorldName.empty() || identity.worldName == mExpectedWorldName);
}

void ReplayWorldLifecycle::clearActiveWorldLocked() noexcept {
    mActiveLevelId.clear();
    mExpectedWorldName.clear();
    mPreLaunchWorldSessionId = 0;
    mActiveWorldDir.clear();
    mActiveSpec = {};
    mHasLaunchedReplayWorld.store(false, std::memory_order_release);
    mLaunchResult.reset();
}

void ReplayWorldLifecycle::resetTimersLocked() noexcept {
    mWorldPhaseElapsedSec  = 0.0f;
    mLeaveSettleSec        = 0.0f;
    mLaunchSettleSec       = 0.0f;
    mLeaveGraceSec         = 0.0f;
    mDeleteAsyncDispatched = false;
    mIdentityWarningLogged = false;
}

void ReplayWorldLifecycle::setPhaseChangeCallback(std::function<void()> callback) {
    std::lock_guard lock(mMutex);
    mPhaseChangeCallback = std::move(callback);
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
        return {false, "replay world transition already in progress"};
    }

    auto const                  caps       = runtime.capabilities();
    std::filesystem::path const worldsRoot = runtime.worldsRootPath();
    if (!caps.worldLaunch) {
        ports::logWarn("ReplayWorldLifecycle: replay world launcher not ready");
        return {false, "replay world launcher not ready"};
    }
    if (worldsRoot.empty()) {
        ports::logWarn("ReplayWorldLifecycle: replay worlds directory unavailable");
        return {false, "replay worlds directory unavailable"};
    }

    bool const     inWorld  = runtime.isInWorld();
    bool const     inServer = runtime.isInServer();
    uint64_t const session  = runtime.worldSessionId();

    std::string const newWorldId = createReplayWorldId();
    ReplayWorldSpec   launchSpec = spec;
    if (launchSpec.levelName.empty()) {
        launchSpec.levelName = "Playback Replay";
    }
    bool                     pendingLeaveExistingWorld = false;
    uint64_t                 launchGeneration          = 0;
    std::vector<std::string> immediateDeletes;
    std::function<void()>    phaseChangeCallback;

    {
        std::lock_guard lock(mMutex);
        if (isTransitioning()) {
            return {false, "replay world transition already in progress"};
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

        ++mLaunchGeneration;
        mLaunchResult.reset();
        mActiveLevelId           = newWorldId;
        mExpectedWorldName       = launchSpec.levelName;
        mPreLaunchWorldSessionId = (inWorld || inServer) ? session : 0;
        mActiveSpec              = std::move(launchSpec);
        mActiveWorldDir          = worldsRoot / util::utf8ToPath(newWorldId);
        mHasLaunchedReplayWorld.store(true, std::memory_order_release);
        resetTimersLocked();

        if (inWorld || inServer) {
            mPhase.store(ReplayWorldPhase::LeavingExistingWorld, std::memory_order_release);
            pendingLeaveExistingWorld = inWorld;
        } else {
            mPhase.store(ReplayWorldPhase::LaunchingWorld, std::memory_order_release);
            launchGeneration = mLaunchGeneration;
        }
        phaseChangeCallback = mPhaseChangeCallback;
    }

    if (phaseChangeCallback) {
        phaseChangeCallback();
    }
    for (auto const& oldId : immediateDeletes) {
        runtime.deleteWorldAsync(oldId, worldsRoot);
    }
    if (pendingLeaveExistingWorld) {
        runtime.requestLeaveWorldAsync();
    }
    if (launchGeneration != 0) {
        dispatchLaunch(runtime, launchGeneration);
    }
    return {true, {}};
}

void ReplayWorldLifecycle::beginStop(ports::IGameRuntime& runtime) {
    std::unique_lock            dispatchLock(mLaunchDispatchMutex);
    bool const                  inWorld    = runtime.isInWorld();
    bool const                  inServer   = runtime.isInServer();
    bool const                  leaveDone  = runtime.isLeaveWorldDone();
    std::filesystem::path const worldsRoot = runtime.worldsRootPath();

    auto const  identity     = inWorld && phase() == ReplayWorldPhase::LaunchingWorld ? runtime.activeWorldIdentity()
                                                                                      : ports::ActiveWorldIdentity{};
    bool        cancelLaunch = false;
    bool        shouldRequestLeave = false;
    bool        shouldDeleteAsync  = false;
    std::string deleteAsyncWorldId;
    std::vector<std::string> extraWorldIdsToDelete;
    std::function<void()>    phaseChangeCallback;

    {
        std::lock_guard        lock(mMutex);
        ReplayWorldPhase const currentPhase = mPhase.load(std::memory_order_acquire);
        bool const             launched     = mHasLaunchedReplayWorld.load(std::memory_order_acquire);

        cancelLaunch =
            currentPhase == ReplayWorldPhase::LaunchingWorld || currentPhase == ReplayWorldPhase::LeavingExistingWorld;
        if ((currentPhase == ReplayWorldPhase::InReplayWorld || cancelLaunch) && launched && !mActiveLevelId.empty()) {
            bool const unrelated = currentPhase == ReplayWorldPhase::LaunchingWorld && (inWorld || inServer)
                                && !matchesLaunchLocked(identity, inServer);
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

            if (unrelated || (!inWorld && !inServer)) {
                mPhase.store(ReplayWorldPhase::DeletingWorld, std::memory_order_release);
                if (!unrelated && leaveDone && !mPendingDeleteWorldId.empty() && !worldsRoot.empty()) {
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
        }
        phaseChangeCallback = mPhaseChangeCallback;
    }

    if (cancelLaunch) {
        runtime.cancelPendingWorldLaunch();
    }
    dispatchLock.unlock();
    if (phaseChangeCallback) {
        phaseChangeCallback();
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

    auto const  identity = inWorld && phase() == ReplayWorldPhase::LaunchingWorld ? runtime.activeWorldIdentity()
                                                                                  : ports::ActiveWorldIdentity{};
    TickOutcome outcome{};
    std::vector<std::string> worldIdsToDelete;
    bool                     shouldRequestLeave    = false;
    uint64_t                 launchGeneration      = 0;
    uint64_t                 timedOutGeneration    = 0;
    bool                     shouldCallDeleteAsync = false;
    std::string              deleteAsyncWorldId;
    bool                     checkFallbackRemoveAll = false;
    std::filesystem::path    fallbackRemoveDir;
    std::function<void()>    phaseChangeCallback;

    {
        std::lock_guard        lock(mMutex);
        ReplayWorldPhase const phaseBefore = mPhase.load(std::memory_order_acquire);

        switch (phaseBefore) {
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
                    launchGeneration = mLaunchGeneration;
                }
            } else {
                mLeaveSettleSec = 0.0f;
            }

            if (launchGeneration == 0 && mWorldPhaseElapsedSec >= kLeaveTimeoutSec) {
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
            if (mLaunchResult && mLaunchResult->generation == mLaunchGeneration
                && mLaunchResult->ready.load(std::memory_order_acquire)) {
                launchResultReady = true;
                std::lock_guard resLock(mLaunchResult->mutex);
                launchResultOk    = mLaunchResult->ok;
                launchResultError = mLaunchResult->error;
            }

            bool const matches = matchesLaunchLocked(identity, inServer);
            if (inWorld && !matches && !mIdentityWarningLogged) {
                mIdentityWarningLogged = true;
                ports::logWarn(
                    "ReplayWorldLifecycle: ignoring unrelated world expectedId={} actualId={} session={} remote={}",
                    mActiveLevelId,
                    identity.levelId,
                    identity.worldSessionId,
                    inServer || identity.isRemoteServer
                );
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
                mPhase.store(ReplayWorldPhase::Idle, std::memory_order_release);

                std::string const reason =
                    launchResultError.empty() ? std::string("unknown error") : std::move(launchResultError);
                outcome.launchFailed  = true;
                outcome.failureReason = reason;
                ports::logWarn("ReplayWorldLifecycle: replay world launch failed: {}", reason);
            } else if (launchResultReady && launchResultOk && inWorld && matches) {
                mLaunchSettleSec += dt;
                if (mLaunchSettleSec >= kLaunchSettleSec) {
                    ports::logInfo(
                        "ReplayWorldLifecycle: entered replay world id={} elapsed={:.1f}s",
                        mActiveLevelId,
                        mWorldPhaseElapsedSec
                    );
                    mPhase.store(ReplayWorldPhase::InReplayWorld, std::memory_order_release);
                    resetTimersLocked();
                    outcome.justEnteredReplayWorld = true;
                }
            } else {
                mLaunchSettleSec = 0.0f;
            }

            if (mPhase.load(std::memory_order_acquire) == ReplayWorldPhase::LaunchingWorld
                && mWorldPhaseElapsedSec >= kLaunchTimeoutSec) {
                timedOutGeneration              = mLaunchGeneration;
                std::string           failedId  = std::move(mActiveLevelId);
                std::filesystem::path failedDir = std::move(mActiveWorldDir);
                clearActiveWorldLocked();
                resetTimersLocked();
                ports::logWarn(
                    "ReplayWorldLifecycle: timed out launching replay world id={} inWorld={} inServer={}",
                    failedId,
                    inWorld,
                    inServer
                );
                outcome.launchFailed  = true;
                outcome.failureReason = "timed out launching replay world";

                if ((inWorld || inServer) && !matches) {
                    mOrphanSweepDone.store(false, std::memory_order_release);
                    mPhase.store(ReplayWorldPhase::Idle, std::memory_order_release);
                } else if (inWorld && !failedId.empty()) {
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
                    mPendingDeleteWorldId  = std::move(mActiveLevelId);
                    mPendingDeleteWorldDir = std::move(mActiveWorldDir);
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
                mPhase.store(ReplayWorldPhase::Idle, std::memory_order_release);
                outcome.justFinishedCleanup = true;
            }
            break;
        }

        case ReplayWorldPhase::DeletingWorld: {
            mWorldPhaseElapsedSec    += dt;
            bool const readyToDelete  = (!inWorld && !inServer && leaveDone);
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
                mPhase.store(ReplayWorldPhase::Idle, std::memory_order_release);
                outcome.justFinishedCleanup = true;
            }
            break;
        }
        }

        if (mPhase.load(std::memory_order_acquire) != phaseBefore) {
            phaseChangeCallback = mPhaseChangeCallback;
        }
    }

    if (timedOutGeneration != 0) {
        std::lock_guard  dispatchLock(mLaunchDispatchMutex);
        std::unique_lock lock(mMutex);
        if (timedOutGeneration == mLaunchGeneration) {
            lock.unlock();
            runtime.cancelPendingWorldLaunch();
        }
    }
    if (phaseChangeCallback) {
        phaseChangeCallback();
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
    if (launchGeneration != 0) {
        dispatchLaunch(runtime, launchGeneration);
    }

    return outcome;
}

ReplayWorldPhase ReplayWorldLifecycle::phase() const noexcept { return mPhase.load(std::memory_order_acquire); }

bool ReplayWorldLifecycle::hasJoinedReplayWorld() const noexcept { return phase() == ReplayWorldPhase::InReplayWorld; }

bool ReplayWorldLifecycle::hasLaunchedReplayWorld() const noexcept {
    return mHasLaunchedReplayWorld.load(std::memory_order_acquire);
}

bool ReplayWorldLifecycle::isTransitioning() const noexcept {
    ReplayWorldPhase const currentPhase = mPhase.load(std::memory_order_acquire);
    return currentPhase == ReplayWorldPhase::LeavingExistingWorld || currentPhase == ReplayWorldPhase::LaunchingWorld
        || currentPhase == ReplayWorldPhase::LeavingReplayWorld || currentPhase == ReplayWorldPhase::DeletingWorld;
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

std::string ReplayWorldLifecycle::expectedWorldName() const {
    std::lock_guard lock(mMutex);
    return mExpectedWorldName;
}

std::filesystem::path ReplayWorldLifecycle::activeWorldDir() const {
    std::lock_guard lock(mMutex);
    return mActiveWorldDir;
}

void ReplayWorldLifecycle::reset(ports::IGameRuntime* runtime) noexcept {
    std::lock_guard dispatchLock(mLaunchDispatchMutex);
    {
        std::lock_guard lock(mMutex);
        mPhase.store(ReplayWorldPhase::Idle, std::memory_order_release);
        mOrphanSweepDone.store(false, std::memory_order_release);
        mPendingDeleteWorldId.clear();
        mPendingDeleteWorldDir.clear();
        clearActiveWorldLocked();
        resetTimersLocked();
    }
    if (runtime) {
        runtime->cancelPendingWorldLaunch();
    }
}

} // namespace playback::core::replay
