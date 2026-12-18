#include "playback/core/replay/WorldSync.h"

#include "playback/core/util/PathUtf8.h"
#include "playback/game/System.h"
#include "playback/ports/IReplaySession.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <system_error>
#include <utility>

namespace playback::core::replay {
namespace {

using PackStatus = ports::ServerResourcePackStatus;
using namespace std::chrono_literals;

constexpr float kLeaveSettleSec   = 0.4f;
constexpr float kLaunchSettleSec  = 0.5f;
constexpr float kDeleteGraceSec   = 1.0f;
constexpr float kLeaveTimeoutSec  = 30.0f;
constexpr float kLaunchTimeoutSec = 120.0f;
constexpr float kDeleteTimeoutSec = 30.0f;
constexpr float kMaxTickDtSec     = 0.25f;

bool sameSession(game::WorldGuard const& a, game::WorldGuard const& b) {
    return a.generation == b.generation && a.sessionId == b.sessionId;
}

bool outsideWorld(game::SessionState const& session) { return !session.inWorld && !session.inServer; }

bool canDelete(game::SessionState const& session) { return outsideWorld(session) && session.leaveDone; }

bool reject(std::string* error, std::string_view reason) {
    if (error) *error = reason;
    return false;
}

PackStatus packStatus(game::ReplayResourcePackStatusData const& data) {
    if (data.failedCount != 0) return PackStatus::Failed;
    if (data.disabledByUser) return PackStatus::Skipped;
    if (!data.error.empty()) return data.hasServerPacks ? PackStatus::Failed : PackStatus::Unavailable;
    if (data.loaded || data.mountedCount != 0) return PackStatus::Loaded;
    return data.hasServerPacks ? PackStatus::Failed : PackStatus::None;
}

} // namespace

WorldSync::WorldSync(game::Context& context) : mContext(context) {}

WorldSync::~WorldSync() {
    if (isDimensionTransitionPending()) resetDimensionTracking();
}

void WorldSync::report(game::Status const& status) const {
    if (auto const* error = game::errorOf(status)) {
        game::system::log(mContext, game::LogLevel::Warn, error->primitive + ": " + error->reason);
    }
}

WorldSync::Phase WorldSync::phase() const noexcept { return mPhase.load(); }

bool WorldSync::hasJoinedReplayWorld() const noexcept { return phase() == Phase::Active; }

void WorldSync::setPhase(Phase next) {
    mElapsed               = 0.0f;
    mSettled               = 0.0f;
    mIdentityWarningLogged = false;
    mDeleteDispatched      = false;
    mPhase                 = next;
    publishReplayIsolation();
}

void WorldSync::publishReplayIsolation() {
    bool const joined = hasJoinedReplayWorld();
    bool const active = joined || phase() == Phase::Launching;
    report(
        game::client::setReplayIsolationState(mContext, {active, joined, joined && !isDimensionTransitionPending()})
    );
}

bool WorldSync::matchesLaunch(game::SessionState const& session) const {
    return session.inWorld && !session.inServer && session.guard.generation == mPreviousGuard.generation
        && (!mPreviousGuard.sessionId || session.guard.sessionId != mPreviousGuard.sessionId)
        && (session.levelId.empty() || session.levelId == mLaunch.levelId)
        && (session.worldName.empty() || session.worldName == mLaunch.worldName);
}

bool WorldSync::matchesActive(game::SessionState const& session) const {
    return hasJoinedReplayWorld() && sameSession(session.guard, mJoinedGuard) && matchesLaunch(session);
}

game::WorldGuard WorldSync::activeGuard() const {
    auto const session = game::client::sessionState(mContext);
    return matchesActive(session) ? session.guard : game::WorldGuard{};
}

std::optional<std::int32_t> WorldSync::currentDimensionId() const {
    auto const session = game::client::sessionState(mContext);
    if (!matchesActive(session) || !session.playerAvailable || session.dimensionId < 0) return std::nullopt;
    return session.dimensionId;
}

ReplayWorldState WorldSync::worldState() const {
    auto const session = game::client::sessionState(mContext);
    auto const current = phase();
    bool const closing = current == Phase::Leaving || current == Phase::CleaningUp;

    ReplayWorldState state;
    state.active                     = current != Phase::Idle && current != Phase::Failed;
    state.joined                     = matchesActive(session);
    state.networkReady               = session.networkReady;
    state.failed                     = mSessionFailed || dimensionTransitionFailed() || current == Phase::Failed;
    state.ready                      = state.joined && state.networkReady && !state.failed;
    state.dimensionTransitionPending = isDimensionTransitionPending();
    state.transitioning              = state.active && (!state.ready || state.dimensionTransitionPending);
    if (current == Phase::Launching) state.statusBanner = "Opening replay world...";
    if (closing) state.statusBanner = "Closing replay world...";
    return state;
}

void WorldSync::onArchiveOpened(ReplayArchiveContext const& archive) {
    mArchivePath     = archive.filePath;
    mArchiveHasPacks = archive.hasServerResourcePacks;
    mPackStatus      = mArchiveHasPacks && !game::client::capabilitySnapshot(mContext).resourcePacks.available
                         ? PackStatus::Unavailable
                         : PackStatus::None;
}

PackStatus WorldSync::serverResourcePackStatus() const noexcept { return mPackStatus.load(); }

bool WorldSync::reloadReplayResourcePacks(std::filesystem::path const& replayFile, std::string* error) {
    if (error) error->clear();
    bool const supported = game::client::capabilitySnapshot(mContext).resourcePacks.available;
    bool const mount     = supported && !replayFile.empty();
    auto const result    = mount ? game::system::mountReplayArchivePacks(mContext, util::pathToUtf8(replayFile))
                                 : game::system::unmountResourcePacks(mContext);
    report(game::client::refreshCapabilities(mContext, game::RefreshReason::ResourcePackMount));
    auto const* failure = game::errorOf(result);
    if (!mount && (!failure || (!mPacksInUse && failure->code == game::ErrorCode::Unavailable))) {
        mPacksInUse = false;
        mPackStatus = !replayFile.empty() ? PackStatus::Unavailable
                    : mArchiveHasPacks    ? PackStatus::Skipped
                                          : PackStatus::None;
        return true;
    }
    auto const data = game::system::replayResourcePackStatus(mContext);
    mPacksInUse     = true;
    mPackStatus     = failure ? PackStatus::Failed : packStatus(data);
    if (serverResourcePackStatus() != PackStatus::Failed) return true;

    std::string reason = failure ? failure->reason : data.error;
    if (reason.empty())
        reason = mount ? "failed to mount replay resource packs" : "failed to unmount replay resource packs";
    game::system::log(mContext, game::LogLevel::Error, reason);
    if (mount) {
        auto const rollback = game::system::unmountResourcePacks(mContext);
        mPacksInUse         = !game::isOk(rollback);
        report(rollback);
        report(game::client::refreshCapabilities(mContext, game::RefreshReason::ResourcePackMount));
    }
    return reject(error, reason);
}

void WorldSync::releasePacks() {
    mArchivePath.clear();
    mArchiveHasPacks = false;
    if (mPacksInUse) (void)reloadReplayResourcePacks({});
    else mPackStatus = PackStatus::None;
}

void WorldSync::sweepOrphanWorldsIfIdle() {
    if (phase() != Phase::Idle || hasPendingReload() || !outsideWorld(game::client::sessionState(mContext))) return;
    auto const paths = game::system::storagePaths(mContext);
    if (!game::isOk(paths) || std::get<0>(paths).worldsRoot.empty()) return;
    auto const root  = util::utf8ToPath(std::get<0>(paths).worldsRoot);
    mOrphanSweepDone = true;
    for (auto const& id : findStaleReplayWorldIds(root)) {
        game::system::log(mContext, game::LogLevel::Info, "Sweeping stale replay world: " + id);
        auto const result = game::world::deleteReplayWorld(mContext, id);
        if (auto const* error = game::errorOf(result)) {
            if (error->code == game::ErrorCode::Busy) mOrphanSweepDone = false;
            else report(result);
        }
    }
}

bool WorldSync::enterReplayWorld(ReplayWorldSpec const& spec, std::string* error) {
    if (error) error->clear();
    if (phase() == Phase::Launching || phase() == Phase::Leaving || phase() == Phase::CleaningUp) {
        return reject(error, "replay world transition already in progress");
    }
    if (!game::client::capabilitySnapshot(mContext).worldLaunch.available) {
        return reject(error, "replay world launcher not ready");
    }
    auto const paths = game::system::storagePaths(mContext);
    if (!game::isOk(paths) || std::get<0>(paths).worldsRoot.empty()) {
        return reject(error, "replay worlds directory unavailable");
    }
    auto const session = game::client::sessionState(mContext);
    if (hasJoinedReplayWorld()) mDeleteId = std::move(mLaunch.levelId);
    mWorldsRoot      = util::utf8ToPath(std::get<0>(paths).worldsRoot);
    mSessionFailed   = false;
    mLeavingExisting = !outsideWorld(session);
    mPreviousGuard   = session.guard;
    if (!mLeavingExisting) mPreviousGuard.sessionId = 0;
    mLaunch = {
        .worldName                 = spec.levelName.empty() ? "Playback Replay" : spec.levelName,
        .levelId                   = createReplayWorldId(),
        .replayFilePath            = util::pathToUtf8(mArchivePath.empty() ? spec.replayFile : mArchivePath),
        .spawnX                    = spec.spawnX,
        .spawnY                    = spec.spawnY,
        .spawnZ                    = spec.spawnZ,
        .worldTime                 = static_cast<std::int32_t>(std::clamp<std::int64_t>(
            spec.timeOfDay,
            std::numeric_limits<std::int32_t>::min(),
            std::numeric_limits<std::int32_t>::max()
        )),
        .seed                      = spec.randomSeed,
        .voidGenerator             = spec.useVoidGenerator,
        .networkVersion            = spec.networkVersion,
        .enableServerResourcePacks = !spec.replayFile.empty(),
    };
    setPhase(Phase::Launching);
    resetDimensionTracking();
    if (!mLeavingExisting) return dispatchLaunch(error);
    if (session.inWorld) report(game::world::leaveReplayWorld(mContext, session.guard));
    return true;
}

bool WorldSync::dispatchLaunch(std::string* error) {
    mLeavingExisting = false;
    mElapsed         = 0.0f;
    mSettled         = 0.0f;
    if (!mDeleteId.empty()) {
        auto const result = game::world::deleteReplayWorld(mContext, mDeleteId);
        if (!game::isOk(result)) mOrphanSweepDone = false;
        mDeleteId.clear();
    }
    auto const path =
        mLaunch.enableServerResourcePacks ? util::utf8ToPath(mLaunch.replayFilePath) : std::filesystem::path{};
    if (!reloadReplayResourcePacks(path, error)) {
        mSessionFailed = true;
        setPhase(Phase::Failed);
        return false;
    }
    mLaunch.enableServerResourcePacks =
        mLaunch.enableServerResourcePacks && serverResourcePackStatus() == PackStatus::Loaded;
    auto const result = game::world::launchReplayWorld(mContext, mLaunch);
    if (auto const* failure = game::errorOf(result)) {
        report(result);
        mOrphanSweepDone = false;
        mSessionFailed   = true;
        releasePacks();
        setPhase(Phase::Failed);
        return reject(error, failure->reason.empty() ? "replay world launch failed" : failure->reason);
    }
    // Admission may allocate a different level ID. Pin it once, before observing any later session.
    auto const status = game::world::launchWorldStatus(mContext);
    if (!status.levelId.empty()) mLaunch.levelId = status.levelId;
    return true;
}

void WorldSync::startCleanup(game::SessionState const& session) {
    if (!mDeleteId.empty()) mOrphanSweepDone = false;
    mDeleteId = std::move(mLaunch.levelId);
    mLaunch   = {};
    setPhase(Phase::CleaningUp);
    if (canDelete(session) && !mDeleteId.empty()) {
        mDeleteDispatched = game::isOk(game::world::deleteReplayWorld(mContext, mDeleteId));
    }
}

void WorldSync::leaveReplayWorld() {
    if (phase() == Phase::Leaving || phase() == Phase::CleaningUp) return;
    auto const session   = game::client::sessionState(mContext);
    bool const launching = phase() == Phase::Launching;
    bool const leave     = matchesActive(session) || (launching && !mLeavingExisting && matchesLaunch(session));
    if (launching) report(game::world::cancelWorldLaunch(mContext));
    if (leave) {
        setPhase(Phase::Leaving);
        report(game::world::leaveReplayWorld(mContext, session.guard));
    } else if (launching || hasJoinedReplayWorld()) {
        startCleanup(session);
    } else {
        setPhase(Phase::Idle);
    }
    mLeavingExisting = false;
    resetDimensionTracking();
    releasePacks();
}

void WorldSync::onSessionFailure(std::string_view reason) {
    game::system::log(mContext, game::LogLevel::Error, reason);
    mSessionFailed = true;
    leaveReplayWorld();
}

void WorldSync::failLaunch(std::string reason, TickOutcome& outcome) {
    outcome.launchFailed  = true;
    outcome.failureReason = std::move(reason);
    game::system::log(mContext, game::LogLevel::Warn, outcome.failureReason);
    mSessionFailed     = true;
    auto const session = game::client::sessionState(mContext);
    if (!mLeavingExisting && matchesLaunch(session)) {
        leaveReplayWorld();
        return;
    }
    report(game::world::cancelWorldLaunch(mContext));
    if (canDelete(session)) {
        for (auto const* id : {&mDeleteId, &mLaunch.levelId}) {
            if (!id->empty() && !game::isOk(game::world::deleteReplayWorld(mContext, *id))) mOrphanSweepDone = false;
        }
    } else {
        mOrphanSweepDone = false;
    }
    mDeleteId.clear();
    mLaunch          = {};
    mLeavingExisting = false;
    releasePacks();
    setPhase(Phase::Failed);
}

void WorldSync::finishCleanup(bool deferred, TickOutcome& outcome) {
    if (deferred) {
        game::system::log(mContext, game::LogLevel::Warn, "Replay cleanup timed out; deferring to orphan sweep");
        mOrphanSweepDone = false;
    }
    mDeleteId.clear();
    mLaunch                     = {};
    outcome.justFinishedCleanup = true;
    if (mReload) mCleanupFinishedAt = now();
    setPhase(Phase::Idle);
}

WorldSync::TickOutcome WorldSync::tickWorldLifecycle(float dtSeconds) {
    TickOutcome outcome;
    float const dt = std::isfinite(dtSeconds) ? std::clamp(dtSeconds, 0.0f, kMaxTickDtSec) : 0.0f;
    if (phase() == Phase::Idle) {
        if (!mOrphanSweepDone) sweepOrphanWorldsIfIdle();
        if (mReload && mCleanupFinishedAt
            && now() - *mCleanupFinishedAt >= std::chrono::milliseconds(kPendingReloadTimeoutMs)) {
            game::system::log(mContext, game::LogLevel::Error, "Pending replay reload timed out");
            mReload.reset();
        }
        return outcome;
    }
    if (phase() == Phase::Failed) return outcome;
    auto const session  = game::client::sessionState(mContext);
    mElapsed           += dt;
    if (phase() == Phase::Launching && mLeavingExisting) {
        mSettled = canDelete(session) ? mSettled + dt : 0.0f;
        if (mSettled >= kLeaveSettleSec) {
            outcome.launchFailed = !dispatchLaunch(&outcome.failureReason);
        } else if (mElapsed >= kLeaveTimeoutSec) {
            failLaunch("timed out leaving existing world", outcome);
        }
    } else if (phase() == Phase::Launching) {
        auto const status  = game::world::launchWorldStatus(mContext);
        bool const current = status.levelId.empty() || status.levelId == mLaunch.levelId;
        bool const matches = current && matchesLaunch(session);
        if (session.inWorld && !matches && !mIdentityWarningLogged) {
            mIdentityWarningLogged = true;
            game::system::log(mContext, game::LogLevel::Warn, "Ignoring unrelated world: " + session.levelId);
        }
        if (current && status.outcome == game::world::LaunchWorldOutcome::Failed) {
            failLaunch(status.error.empty() ? "unknown error" : status.error, outcome);
            return outcome;
        }
        mSettled = matches && status.outcome == game::world::LaunchWorldOutcome::Ready ? mSettled + dt : 0.0f;
        if (mSettled >= kLaunchSettleSec) {
            mJoinedGuard                   = session.guard;
            outcome.justEnteredReplayWorld = true;
            setPhase(Phase::Active);
        } else if (mElapsed >= kLaunchTimeoutSec) {
            failLaunch("timed out launching replay world", outcome);
        }
    } else if (phase() == Phase::Active) {
        if (!matchesActive(session)) leaveReplayWorld();
        else outcome.dimension = pollDimensionTransition();
    } else if (phase() == Phase::Leaving) {
        if (canDelete(session)) startCleanup(session);
        else if (mElapsed >= kLeaveTimeoutSec) finishCleanup(true, outcome);
    } else if (phase() == Phase::CleaningUp) {
        if (canDelete(session) && !mDeleteDispatched && !mDeleteId.empty()) {
            mDeleteDispatched = game::isOk(game::world::deleteReplayWorld(mContext, mDeleteId));
        }
        mSettled = canDelete(session) && (mDeleteDispatched || mDeleteId.empty()) ? mSettled + dt : 0.0f;
        if (mSettled >= kDeleteGraceSec) {
            // Only a canonical generated directory is eligible for the delayed filesystem fallback.
            if (!mWorldsRoot.empty() && isReplayWorldId(mDeleteId)) {
                std::error_code ec;
                std::filesystem::remove_all(mWorldsRoot / util::utf8ToPath(mDeleteId), ec);
                if (ec) mOrphanSweepDone = false;
            }
            finishCleanup(false, outcome);
        } else if (mElapsed >= kDeleteTimeoutSec) {
            finishCleanup(true, outcome);
        }
    }
    return outcome;
}

bool WorldSync::hasPendingReload() const noexcept { return mReload.has_value(); }

bool WorldSync::schedulePendingReload(std::filesystem::path const& filePath, int restoreTick, std::string* error) {
    if (filePath.empty()) return reject(error, "Cannot schedule pending reload: replay file path is empty");
    mReload = PendingReload{filePath, std::max(0, restoreTick)};
    mLastPopAt.reset();
    mCleanupFinishedAt.reset();
    if (phase() == Phase::Idle) mCleanupFinishedAt = now();
    if (error) error->clear();
    return true;
}

std::optional<WorldSync::PendingReload>
WorldSync::takePendingReload(std::optional<PendingReloadInputs> menu, PendingReloadAction* action) {
    using namespace std::chrono;
    if (action) *action = PendingReloadAction::Wait;
    if (!mReload || phase() != Phase::Idle) return std::nullopt;
    auto const time = now();
    if (!mCleanupFinishedAt) mCleanupFinishedAt = time;
    auto const session = game::client::sessionState(mContext);
    auto inputs = menu.value_or(PendingReloadInputs{.onStartMenu = true, .screenModelReady = session.clientAvailable});
    inputs.showingBlockingScreen = inputs.showingBlockingScreen || session.loadingScreenVisible || !canDelete(session);
    inputs.popRateLimited =
        inputs.popRateLimited || (mLastPopAt && time - *mLastPopAt < milliseconds(kPendingReloadPopCooldownMs));
    inputs.elapsedMs    = duration_cast<milliseconds>(time - *mCleanupFinishedAt).count();
    auto const decision = evaluatePendingReload(inputs);
    if (action) *action = decision;
    if (decision == PendingReloadAction::PopToStartMenu) mLastPopAt = time;
    if (decision == PendingReloadAction::StartReplay) return std::exchange(mReload, std::nullopt);
    if (decision == PendingReloadAction::AbortTimeout) {
        game::system::log(mContext, game::LogLevel::Error, "Pending replay reload timed out");
        mReload.reset();
    }
    return std::nullopt;
}

WorldSync::TimePoint WorldSync::now() const { return mNowForTest.value_or(Clock::now()); }

void WorldSync::setNowForTest(std::optional<TimePoint> time) noexcept { mNowForTest = time; }

bool WorldSync::isDimensionTransitionPending() const noexcept { return mTracker.isPending(); }

bool WorldSync::dimensionTransitionFailed() const noexcept { return mDimensionFailed.load(); }

void WorldSync::clearDispatch() {
    mDispatchGuard      = {};
    mDispatchGeneration = 0;
    mLastAckAttempt.reset();
}

void WorldSync::cancelTransition(bool superseded) {
    if (isDimensionTransitionPending() && mDispatchGeneration != 0) {
        auto const status = game::world::dimensionChangeStatus(mContext);
        if (status.generation == mDispatchGeneration && status.targetDimensionId == mTracker.pendingDimensionId()
            && sameSession(game::client::sessionState(mContext).guard, mDispatchGuard)) {
            report(game::world::cancelDimensionChange(mContext));
        }
    }
    if (superseded) {
        mTracker.supersede();
        mTracker.mutablePendingSnapshotApply().reset();
    } else {
        mTracker.cancelActive();
    }
    clearDispatch();
}

void WorldSync::resetDimensionTracking() {
    cancelTransition(false);
    mTracker.reset();
    mDimensionFailed = false;
    publishReplayIsolation();
}

void WorldSync::failTransition(std::string_view reason) {
    game::system::log(mContext, game::LogLevel::Error, reason);
    cancelTransition(false);
    mDimensionFailed = true;
    publishReplayIsolation();
}

WorldSync::DimensionEnsureOutcome WorldSync::ensureDimension(
    std::int32_t                  targetDimensionId,
    std::optional<LivePoseSample> pose,
    TimePoint                     time,
    bool                          relocateWithinDimension,
    std::function<bool()>         beforeDispatch
) {
    if (targetDimensionId < 0) return DimensionEnsureOutcome::Ready;
    auto const session = game::client::sessionState(mContext);
    if (isDimensionTransitionPending()) {
        if (!relocateWithinDimension && mTracker.pendingDimensionId() == targetDimensionId) {
            return DimensionEnsureOutcome::Pending;
        }
        cancelTransition(true);
    } else if (!relocateWithinDimension && session.playerAvailable && session.dimensionId == targetDimensionId) {
        return DimensionEnsureOutcome::Ready;
    }
    if (!matchesActive(session) || !game::client::capabilitySnapshot(mContext).dimensionChange.available
        || (beforeDispatch && !beforeDispatch())) {
        failTransition("Dimension teleport preparation failed");
        return DimensionEnsureOutcome::Failed;
    }
    game::DimensionChangeRequest change{
        targetDimensionId,
        {0.0f, 70.0f, 0.0f}
    };
    if (pose && pose->positionValid()) change.spawnPos = {pose->x, pose->y, pose->z};
    auto const previous = game::world::dimensionChangeStatus(mContext).generation;
    mTracker.beginTransition(targetDimensionId, {}, mNowForTest.value_or(time));
    mDispatchGuard = session.guard;
    publishReplayIsolation();
    auto const result = game::world::changeDimension(mContext, session.guard, change);
    if (auto const* error = game::errorOf(result)) {
        failTransition(error->reason.empty() ? "Dimension teleport failed" : error->reason);
        return DimensionEnsureOutcome::Failed;
    }
    // The provider issues its own ticket; the local tracker counts only replay transitions.
    auto const status = game::world::dimensionChangeStatus(mContext);
    if (!status.generation || status.generation == previous || status.targetDimensionId != targetDimensionId) {
        failTransition("Dimension teleport returned an invalid generation or target");
        return DimensionEnsureOutcome::Failed;
    }
    mDispatchGeneration = status.generation;
    if (status.failed) {
        failTransition(status.error.empty() ? "Dimension teleport failed" : status.error);
        return DimensionEnsureOutcome::Failed;
    }
    return DimensionEnsureOutcome::Pending;
}

WorldSync::DimensionPollOutcome WorldSync::pollDimensionTransition(TimePoint time) {
    if (!isDimensionTransitionPending()) return DimensionPollOutcome::Idle;
    time               = mNowForTest.value_or(time);
    auto const elapsed = time - mTracker.startedAt();
    auto const request = mTracker.request();
    auto const target  = *mTracker.pendingDimensionId();
    auto const status  = game::world::dimensionChangeStatus(mContext);
    auto const session = game::client::sessionState(mContext);
    if (!matchesActive(session) || !sameSession(session.guard, mDispatchGuard)) {
        failTransition("Dimension teleport session expired");
        return DimensionPollOutcome::Failed;
    }
    if (elapsed >= 30s) {
        failTransition("Dimension transition timeout");
        return DimensionPollOutcome::Failed;
    }
    if (status.generation != mDispatchGeneration || status.targetDimensionId != target) {
        mTracker.setSettledUpdates(0);
        return DimensionPollOutcome::Pending;
    }
    if (status.failed) {
        failTransition(status.error.empty() ? "Dimension teleport failed" : status.error);
        return DimensionPollOutcome::Failed;
    }
    bool const waiting = session.waitingForDimensionAck || status.waitingForAck;
    bool const arrived = session.playerAvailable && session.dimensionId == target;
    // A provider can keep completion pending until the loading screen and ACK gates clear.
    if (arrived && waiting && !request->acknowledgmentFallbackQueued.load() && elapsed >= 1s
        && (!mLastAckAttempt || time - *mLastAckAttempt >= 1s)) {
        mLastAckAttempt = time;
        if (game::isOk(game::world::retryDimensionChangeAck(mContext, session.guard))) {
            request->acknowledgmentFallbackQueued = true;
        }
    }
    if (status.completed) request->status = DimensionTransitionStatus::Succeeded;
    bool const dispatched = request->status.load() == DimensionTransitionStatus::Succeeded;
    if (!arrived || !dispatched || !session.clientAvailable
        || (waiting && !request->acknowledgmentFallbackQueued.load())) {
        mTracker.setSettledUpdates(0);
        return DimensionPollOutcome::Pending;
    }
    mTracker.setSettledUpdates(mTracker.settledUpdates() + 1);
    if (mTracker.settledUpdates() < 2) return DimensionPollOutcome::Pending;
    mTracker.noteCompleted(request->generation);
    clearDispatch();
    publishReplayIsolation();
    return DimensionPollOutcome::Completed;
}

void WorldSync::reset() {
    if (phase() == Phase::Launching) report(game::world::cancelWorldLaunch(mContext));
    mLaunch          = {};
    mPreviousGuard   = {};
    mJoinedGuard     = {};
    mLeavingExisting = false;
    mOrphanSweepDone = false;
    mSessionFailed   = false;
    mDeleteId.clear();
    mWorldsRoot.clear();
    mReload.reset();
    mCleanupFinishedAt.reset();
    mLastPopAt.reset();
    setPhase(Phase::Idle);
    resetDimensionTracking();
    releasePacks();
}

} // namespace playback::core::replay
