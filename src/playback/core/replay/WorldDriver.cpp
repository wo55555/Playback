#include "playback/core/replay/WorldDriver.h"

#include "playback/audio/PreviewAudio.h"
#include "playback/core/protocol/BedrockWireCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/replay/ReplayMemorySoundCache.h"
#include "playback/core/replay/ReplayPacketPolicy.h"
#include "playback/core/replay/ReplayStartGameEnvironment.h"
#include "playback/core/replay/ReplayTypes.h"
#include "playback/game/Audio.h"
#include "playback/game/Client.h"
#include "playback/game/Render.h"
#include "playback/game/System.h"
#include "playback/game/View.h"
#include "playback/game/World.h"
#include "playback/integration/CompatClock.h"
#include "playback/integration/ModDataRegistry.h"
#include "playback/ports/PacketCodec.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <utility>

namespace playback::core::replay {
namespace {
void addDrops(uint32_t& total, std::size_t count) {
    total += static_cast<uint32_t>(std::min<std::size_t>(std::numeric_limits<uint32_t>::max() - total, count));
}

uint64_t discardRequests(game::Context& context) {
    auto const  requests = game::client::takeSubChunkRequests(context);
    auto const* batch    = std::get_if<game::SubChunkRequestBatch>(&requests);
    return batch ? batch->totalCount : 0;
}
} // namespace

WorldDriver::WorldDriver(game::Context& context) : mContext(context), mSync(context), mStreamer(context) {}

WorldDriver::~WorldDriver() {
    releaseSession();
    if (mSync.phase() == WorldSync::Phase::Launching || hasJoinedReplayWorld()) mSync.leaveReplayWorld();
}

void WorldDriver::report(game::Status const& status) const {
    if (auto const* error = game::errorOf(status)) {
        game::system::log(mContext, game::LogLevel::Warn, error->primitive + ": " + error->reason);
    }
}

ReplayCapabilities WorldDriver::capabilities() const noexcept {
    auto const caps = game::client::capabilitySnapshot(mContext);
    return {
        .supportsLiveWorld        = caps.worldLaunch.available,
        .supportsSeekFreeze       = caps.seekFreeze.available,
        .supportsDimensionChange  = caps.dimensionChange.available,
        .supportsPersistentChunks = caps.packetReplay.available && caps.packetCodec.available
                                 && caps.persistentBlocks.available && caps.persistentItems.available,
        .supportsResourcePacks = caps.resourcePacks.available,
        .supportsMemoryAudio   = caps.memoryAudio.available,
        // The channel registry is local to the replay core and needs no game binding.
        .supportsModData          = true,
        .supportsScreenPreview    = caps.screenPreview.available,
        .supportsBlockRaycast     = caps.blockRaycast.available,
        .supportsAsyncWorldReload = caps.worldLaunch.available,
        .supportsCameraRoll       = caps.cameraRoll.available,
        .supportsHideParticles    = caps.hideParticles.available,
        .supportsSolidSky         = caps.solidSky.available,
    };
}

ports::ServerResourcePackStatus WorldDriver::serverResourcePackStatus() const noexcept {
    return mSync.serverResourcePackStatus();
}

ReplayWorldState WorldDriver::worldState() const {
    auto state = mSync.worldState();
    if (mLiveSession) {
        auto const session = game::client::sessionState(mContext);
        state.active = state.joined = session.inWorld;
        state.ready                 = session.inWorld && session.worldReady;
    }
    state.failed                = state.failed || mSessionFailed;
    state.ready                 = state.ready && !state.failed;
    state.readerBoundaryPending = chunkInjectionHoldsReplay();
    return state;
}

bool WorldDriver::hasJoinedReplayWorld() const noexcept { return mSync.hasJoinedReplayWorld(); }

game::WorldGuard WorldDriver::activeGuard() const {
    return mLiveSession ? game::client::sessionState(mContext).guard : mSync.activeGuard();
}

void WorldDriver::resetWorldLifecycle() {
    releaseSession();
    mSync.reset();
    mSessionFailed = false;
}

void WorldDriver::setPacketCaptureEnabled(bool enabled) {
    report(game::client::setPacketCaptureEnabled(mContext, enabled));
}

void WorldDriver::setDimensionPollTime(std::optional<WorldSync::TimePoint> now) noexcept { mSync.setNowForTest(now); }

bool WorldDriver::dimensionTransitionFailed() const noexcept { return mSync.dimensionTransitionFailed(); }

bool WorldDriver::onArchiveOpened(ReplayArchiveContext const& archive, std::string* error) {
    if (error) error->clear();
    exitLiveSession();
    if (mStreamer.hasActiveStream()) clearPendingDispatches();
    mSync.onArchiveOpened(archive);
    mStreamer.configureArchive(archive);
    clearPendingPersistentOps();
    mCrossVersionMode      = archive.compatibilityReport.mode != format::ReplayCompatibilityMode::SameProtocol;
    mUsingPersistentChunks = archive.usingPersistentChunks;
    mTotalTicks            = archive.meta.totalTicks;
    mDroppedPackets = mDroppedFrames = mDroppedBlocks = mDroppedItems = 0;
    mEnvironment.reset();
    for (auto const& packet : archive.initialConfigPackets) {
        if (packet.packetId == protocol::PacketIds::StartGame) applyStartGameEnvironment(mEnvironment, packet.payload);
    }
    return true;
}

bool WorldDriver::hasPendingReload() const noexcept { return mSync.hasPendingReload(); }

bool WorldDriver::schedulePendingReload(std::filesystem::path const& path, int restoreTick, std::string* error) {
    return mSync.schedulePendingReload(path, restoreTick, error);
}

std::optional<WorldSync::PendingReload>
WorldDriver::takePendingReload(std::optional<PendingReloadInputs> menu, PendingReloadAction* action) {
    return mSync.takePendingReload(menu, action);
}

bool WorldDriver::reloadReplayResourcePacks(std::filesystem::path const& path, std::string* error) {
    return mSync.reloadReplayResourcePacks(path, error);
}

void WorldDriver::sweepOrphanWorldsIfIdle() { mSync.sweepOrphanWorldsIfIdle(); }

void WorldDriver::enterLiveSession() {
    resetWorldLifecycle();
    mLiveSession = true;
}

void WorldDriver::exitLiveSession() {
    if (mLiveSession) releaseSession();
}

bool WorldDriver::enterReplayWorld(ReplayWorldSpec const& spec, std::string* error) {
    exitLiveSession();
    if (!mSync.enterReplayWorld(spec, error)) {
        if (!mModSessionActive) mStreamer.endExternalStream();
        return false;
    }
    mSessionFailed = false;
    if (!mStreamer.hasActiveStream()) mStreamer.beginExternalStream();
    if (mModSessionActive) integration::ModDataRegistry::instance().endReplaySession();
    integration::ModDataRegistry::instance().beginReplaySession();
    mModSessionActive = true;
    return true;
}

void WorldDriver::releaseSession() {
    if (!mLiveSession && !mStreamer.hasActiveStream() && !mModSessionActive) return;
    clearPendingDispatches();
    mIsPaused           = false;
    mExportInitializing = false;
    if (std::exchange(mExportTimelineActive, false)) report(game::client::setExportTimelineActive(mContext, false));
    syncLevelSimPause(false);
    if (mScreenPreviewState.active()) closeScreenPreview();
    resetScreenPreview();
    resetNativeFollowPresentation();
    clearEntityVisibility();
    resetEnvironment();
    clearCameraOverride();
    if (mHudHidden) setHudHidden(false);
    mStreamer.endExternalStream();
    mScoreboardTracker.clear();
    setAudioListenerSample({});
    if (capabilities().supportsMemoryAudio) report(game::audio::clearMemorySoundCache(mContext));
    if (std::exchange(mModSessionActive, false)) {
        integration::ModDataRegistry::instance().endReplaySession();
        integration::clearCompatReplayClock();
        integration::clearCompatSessionSnapshot();
    }
    mLiveSession = false;
    mCurrentTick = mTotalTicks = 0;
    mPlaybackSpeed             = 1.0f;
    mLocalCameraOffset.reset();
    mLocalViewSamples.clear();
    mExportCameraSubject.reset();
    mExportCameraMode = model::CameraKeyframeMode::Interpolated;
}

void WorldDriver::leaveReplayWorld() {
    releaseSession();
    mSync.leaveReplayWorld();
}

void WorldDriver::requestStop() {
    setSimulationPaused(false);
    setSimulationTimeScale(1.0f);
    if (mLiveSession) exitLiveSession();
    else leaveReplayWorld();
}

void WorldDriver::onSessionFailure(std::string_view reason) {
    mSessionFailed = true;
    releaseSession();
    mSync.onSessionFailure(reason);
}

void WorldDriver::tickWorldLifecycle(float dtSeconds) {
    auto const outcome = mSync.tickWorldLifecycle(dtSeconds);
    if (outcome.launchFailed || outcome.justFinishedCleanup) {
        releaseSession();
        return;
    }
    if (!mStreamer.hasActiveStream() || !hasJoinedReplayWorld()) return;
    if (outcome.dimension == WorldSync::DimensionPollOutcome::Completed) {
        mStreamer.resetDimensionScopedState(discardRequests(mContext));
        mStreamer.clearAcceptedNativeEntities();
        invalidateEntityVisibility();
    }
    if (shouldInterruptCurrentTick() || !mSync.worldState().ready) return;
    if (outcome.justEnteredReplayWorld) (void)discardRequests(mContext);
    mStreamer.tickSubChunkWaves(dtSeconds);
    mStreamer.pumpOnGameThread(activeGuard());
    flushPendingPersistentOps();
    finishSeekDrainIfSettled();
}

bool WorldDriver::beginClientTick() {
    auto const state = worldState();
    if (!state.ready || state.dimensionTransitionPending) return false;
    enforceReplayWorldTime();
    return true;
}

void WorldDriver::endClientTick(bool freezeLevel) { syncLevelSimPause(freezeLevel); }

void WorldDriver::onWorldReady() {
    (void)discardRequests(mContext);
    publishCompatSnapshot();
}

void WorldDriver::resetDimensionState() {
    resetNativeFollowPresentation();
    if (capabilities().supportsScreenPreview) closeScreenPreview();
    discardQueuedDispatches();
    mStreamer.resetDimensionScopedState(discardRequests(mContext));
    invalidateEntityVisibility();
    setAudioListenerSample({});
}

WorldSync::DimensionEnsureOutcome
WorldDriver::ensureDimension(int32_t dimensionId, std::optional<LivePoseSample> pose) {
    return mSync.ensureDimension(dimensionId, pose, WorldSync::Clock::now(), false, [this] {
        resetDimensionState();
        return true;
    });
}

void WorldDriver::beginDimensionChange(int32_t dimensionId) { ensureDimension(dimensionId, std::nullopt); }

SnapshotPrepareResult WorldDriver::prepareSnapshot(int32_t, format::PlaybackSnapshotContext const& ctx) {
    LivePoseSample const pose{ctx.x, ctx.y, ctx.z, ctx.yaw, ctx.pitch, 70.0f, true};
    auto const           outcome = ensureDimension(ctx.dimensionId, pose);
    if (outcome == WorldSync::DimensionEnsureOutcome::Ready) return SnapshotPrepareResult::Ready;
    if (outcome == WorldSync::DimensionEnsureOutcome::Pending) return SnapshotPrepareResult::Deferred;
    return SnapshotPrepareResult::Failed;
}

bool WorldDriver::nativeChunksAvailable() const noexcept {
    return mStreamer.hasActiveStream() && game::client::capabilitySnapshot(mContext).chunkInjection.available;
}

InjectionDrainStatus
WorldDriver::drainPendingInjection(std::optional<WorldSync::TimePoint> deadline, bool isExportSeek) {
    if (mSessionFailed || dimensionTransitionFailed()) return InjectionDrainStatus::Failed;
    if (mSync.isDimensionTransitionPending()) return InjectionDrainStatus::HoldsReplay;
    if (!hasJoinedReplayWorld() || !mStreamer.hasActiveStream()) return InjectionDrainStatus::Idle;
    bool const hadWork = mStreamer.hasPendingWork() || !mPendingPersistentOps.empty();
    mStreamer.tickSubChunkWaves(0.0f);
    mStreamer.pumpOnGameThread(activeGuard());
    auto status = InjectionDrainStatus::Idle;
    if (nativeChunksAvailable()) {
        std::optional<int64_t> ns;
        if (deadline) ns = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline->time_since_epoch()).count();
        status = static_cast<InjectionDrainStatus>(game::world::drainNativeChunkInjection(mContext, ns, isExportSeek));
        if (status == InjectionDrainStatus::Failed || status == InjectionDrainStatus::HoldsReplay) return status;
    }
    flushPendingPersistentOps();
    finishSeekDrainIfSettled();
    if (chunkInjectionHoldsReplay()) return InjectionDrainStatus::HoldsReplay;
    if (status != InjectionDrainStatus::Idle) return status;
    if (!isReplaySettled()) return InjectionDrainStatus::StreamingContinue;
    return hadWork ? InjectionDrainStatus::Completed : InjectionDrainStatus::Idle;
}

bool WorldDriver::chunkInjectionHoldsReplay() const noexcept {
    return mStreamer.drainState().phase1Pending
        || (nativeChunksAvailable() && game::world::chunkInjectionHoldsReplay(mContext));
}

bool WorldDriver::isReplaySettled() const {
    return !shouldInterruptCurrentTick() && mStreamer.isSettled() && mPendingPersistentOps.empty()
        && (!nativeChunksAvailable() || game::world::isChunkInjectionSettled(mContext));
}

bool WorldDriver::flushSeekLandingChunks() {
    if (!nativeChunksAvailable()) return true;
    auto const status = game::world::flushNativeLandingChunks(mContext, activeGuard());
    report(status);
    return game::isOk(status);
}

bool WorldDriver::shouldInterruptCurrentTick() const noexcept {
    return mSessionFailed || dimensionTransitionFailed() || mSync.isDimensionTransitionPending();
}

void WorldDriver::discardQueuedDispatches() {
    if (nativeChunksAvailable()) report(game::world::cancelNativeChunkInjection(mContext));
    mNativeSnapshotPending = mInSnapshot = false;
    clearPendingPersistentOps();
    mStreamer.discardQueuedDispatches();
}

void WorldDriver::clearPendingDispatches() {
    discardQueuedDispatches();
    resetSeekState();
    mSeekDrainActive = false;
}

void WorldDriver::resetSeekState() {
    mSeekTargetTick = -1;
    mSeekIsExport = mSeekParticlesStale = false;
    if (std::exchange(mBulkSeekMode, false) && nativeChunksAvailable())
        report(game::world::setSeekBulkCatchUp(mContext, false));
}

void WorldDriver::finishSeekDrainIfSettled() {
    if (isSeekDrainPending() && mSeekTargetTick < 0 && !mBulkSeekMode && !mInSnapshot && isReplaySettled())
        mSeekDrainActive = false;
}

bool WorldDriver::isSeekDrainPending() const noexcept { return mSeekDrainActive.load(); }

void WorldDriver::cancelSeekDrain() noexcept {
    try {
        resetSeekState();
        finishSeekDrainIfSettled();
        syncLevelSimPause(shouldFreezeLevel());
    } catch (...) {
        mSessionFailed = true;
    }
}

void WorldDriver::setBulkSeekMode(bool active) {
    if (mBulkSeekMode != active && nativeChunksAvailable()) report(game::world::setSeekBulkCatchUp(mContext, active));
    mBulkSeekMode = active;
    if (active) mSeekDrainActive = true;
    else finishSeekDrainIfSettled();
    syncLevelSimPause(shouldFreezeLevel());
}

MutationGateStatus WorldDriver::prepareMutationForSnapshot() { return prepareMutationForSeek(0, false); }

MutationGateStatus WorldDriver::prepareMutationForSeek(int targetTick, bool fastForward) {
    if (mSessionFailed || dimensionTransitionFailed()) return MutationGateStatus::Failed;
    if (mSync.isDimensionTransitionPending()) return MutationGateStatus::Wait;
    // A cut must leave the outgoing frame intact until its capture receipt arrives.
    if (mExportTimelineActive && game::render::pendingCaptureCount(mContext) != 0) return MutationGateStatus::Wait;
    bool const keep = fastForward && mScreenPreviewState.activeMatchesLanding(targetTick);
    if (!keep && capabilities().supportsScreenPreview && closeScreenPreview()
        && mScreenPreviewState.tryBeginCloseWaitTick()) {
        mWaitingForScreenClose = true;
        return MutationGateStatus::Wait;
    }
    mScreenPreviewState.resetCloseWaitTicks();
    mWaitingForScreenClose = false;
    return MutationGateStatus::Ready;
}

bool WorldDriver::canRedirectSeekInPlace(int newTargetTick, bool duringChunkInjection) const {
    return mSeekTargetTick >= 0 && newTargetTick >= mCurrentTick && !mSeekIsExport && !mExportTimelineActive
        && !mInSnapshot && !shouldInterruptCurrentTick() && (!duringChunkInjection || !chunkInjectionHoldsReplay());
}

void WorldDriver::onSeekRedirectedInPlace(int newTargetTick, bool) { mSeekTargetTick = newTargetTick; }

bool WorldDriver::onSeekWindowEntered(int, int, bool) { return chunkInjectionHoldsReplay(); }

void WorldDriver::beforeSeekCatchUpTick(int currentTick, int targetTick, bool exportSeek, bool bulkCatchUp) {
    mSeekDrainActive = true;
    mCurrentTick     = currentTick;
    mSeekTargetTick  = targetTick;
    mSeekIsExport    = exportSeek;
    if (bulkCatchUp || !isInSeekParticleWindow(currentTick, targetTick, exportSeek)) {
        mSeekParticlesStale = true;
    } else if (std::exchange(mSeekParticlesStale, false)) {
        report(game::view::clearParticles(mContext, activeGuard()));
    }
}

void WorldDriver::beforePreviewTickAdvance(int nextTick) {
    integration::setCompatReplayClock(nextTick, false);
    mLocalViewSamples.clear();
}

void WorldDriver::onTickAdvanced(int32_t currentTick, bool bulkSeek) {
    mCurrentTick = currentTick;
    mStreamer.setExternalAppliedTick(currentTick);
    flushPendingPersistentOps();
    mEnvironment.advanceRecordedTime();
    if (!bulkSeek) enforceReplayWorldTime();
}

void WorldDriver::afterReplayTickAdvanced(bool bulkCatchUp) {
    if (bulkCatchUp) return;
    syncLevelSimPause(shouldFreezeLevel());
    if (!mBulkSeekMode && !mInSnapshot && capabilities().supportsScreenPreview) tickScreenPreview();
}

void WorldDriver::holdItemUseBetweenTicks() {
    if (game::client::capabilitySnapshot(mContext).observerSkinHud.available)
        report(game::world::holdItemUseBetweenTicks(mContext, activeGuard()));
}

bool WorldDriver::shouldFreezeLevel() const noexcept {
    return mIsPaused && !mExportTimelineActive && mSeekTargetTick < 0 && !mBulkSeekMode && !mInSnapshot
        && hasJoinedReplayWorld();
}

void WorldDriver::syncLevelSimPause(bool freeze) {
    if (mLevelSimFrozen == freeze) return;
    auto const status = game::client::setLevelSimPaused(mContext, freeze);
    if (game::isOk(status)) mLevelSimFrozen = freeze;
    else report(status);
}

void WorldDriver::setSimulationPaused(bool paused) { report(game::client::setSimulationPaused(mContext, paused)); }

void WorldDriver::setSimulationTimeScale(float scale) { report(game::client::setSimulationTimeScale(mContext, scale)); }

void WorldDriver::onPausedChanged(bool paused) {
    mIsPaused = paused;
    syncLevelSimPause(shouldFreezeLevel());
    enforceReplayWorldTime();
}

void WorldDriver::onPlaybackSpeedChanged(float speed) {
    mPlaybackSpeed = speed;
    publishCompatSnapshot();
}

void WorldDriver::onSeekRequested(int targetTick, bool exportSeek, bool forceSnapshot) {
    mSeekDrainActive = true;
    mSeekTargetTick  = targetTick;
    mSeekIsExport    = exportSeek;
    if (forceSnapshot) mSeekParticlesStale = true;
    syncLevelSimPause(false);
}

void WorldDriver::onSeekFinished(int landedTick, bool resumeAfterSeek) {
    if (mSeekParticlesStale || mSeekIsExport) report(game::view::clearParticles(mContext, activeGuard()));
    resetSeekState();
    mSeekDrainActive = mInSnapshot || !isReplaySettled();
    mCurrentTick     = landedTick;
    mIsPaused        = !resumeAfterSeek;
    integration::setCompatReplayClock(landedTick, true);
    syncLevelSimPause(shouldFreezeLevel());
    enforceReplayWorldTime();
}

void WorldDriver::onExportTimeline(bool active) {
    mExportInitializing = mExportTimelineActive = active;
    syncLevelSimPause(shouldFreezeLevel());
    report(game::client::setExportTimelineActive(mContext, active));
    if (active && capabilities().supportsScreenPreview) closeScreenPreview();
}

void WorldDriver::onExportInitFinished() {
    mExportInitializing = false;
    syncPreviewAfterSeek();
}

void WorldDriver::beginSnapshot(int32_t, format::PlaybackSnapshotContext const& ctx) {
    clearPendingPersistentOps();
    mSeekDrainActive            = true;
    mInSnapshot                 = true;
    mSnapshotLocalPlayerApplied = false;
    mNativeSnapshotPending      = nativeChunksAvailable();
    mLocalCameraOffset.reset();
    mLocalViewSamples.clear();
    if (mNativeFollow) resetNativeFollowPresentation();
    invalidateEntityVisibility();
    report(game::view::clearParticles(mContext, activeGuard()));
    if (mModSessionActive) integration::ModDataRegistry::instance().resetReplayChannels();
    mEnvironment.restoreInitialDaylightCycle();
    mStreamer.beginExternalSnapshot(discardRequests(mContext), ctx);
    for (auto const& payload : mScoreboardTracker.takeRemovalPayloads()) {
        mStreamer.injectGamePacket(protocol::PacketIds::RemoveObjective, payload);
    }
}

void WorldDriver::endSnapshot(int32_t) {
    // Even a terrain-free snapshot must retire the preceding native queue.
    if (std::exchange(mNativeSnapshotPending, false)) {
        auto const guard  = activeGuard();
        auto const status = game::world::enqueueNativeSubChunkInjection(mContext, guard, guard.dimensionId, {}, true);
        if (!game::isOk(status)) {
            report(status);
            mSessionFailed = true;
            discardQueuedDispatches();
            return;
        }
    }
    mInSnapshot = false;
    mStreamer.endExternalSnapshot();
    flushPendingPersistentOps();
    finishSeekDrainIfSettled();
}

void WorldDriver::injectConfigurationPackets(std::span<format::SerializedPacket const> packets) {
    for (auto const& packet : packets) applyConfigurationPacket(packet.packetId, packet.payload);
}

void WorldDriver::injectSnapshotPackets(
    format::PlaybackSnapshotContext const&    ctx,
    std::span<format::SerializedPacket const> packets,
    std::span<format::SerializedPacket const> configuration
) {
    beginSnapshot(0, ctx);
    injectConfigurationPackets(configuration);
    for (auto const& packet : packets) injectGamePacket(packet.packetId, packet.payload);
    endSnapshot(0);
}

void WorldDriver::applyConfigurationPacket(uint16_t packetId, std::string_view payload) {
    if (packetId == protocol::PacketIds::StartGame) {
        applyStartGameEnvironment(mEnvironment, payload);
        enforceReplayWorldTime();
    }
    mStreamer.enqueueTrackedPacket(packetId, payload, true);
}

void WorldDriver::applyGamePacket(uint16_t packetId, std::string_view payload) { injectGamePacket(packetId, payload); }

void WorldDriver::applyLocalPlayerPayload(std::string_view payload) {
    injectGamePacket(protocol::PacketIds::AddPlayer, payload, true);
}

void WorldDriver::injectGamePacket(uint16_t packetId, std::string_view payload, bool isLocalPlayer) {
    using namespace protocol::PacketIds;
    if (isLocalPlayer) {
        if (packetId != AddPlayer || (mInSnapshot && mSnapshotLocalPlayerApplied)
            || !ports::packetCodec().parseAddPlayerHeader(payload)) {
            addDrops(mDroppedPackets, 1);
            return;
        }
        if (mInSnapshot) mSnapshotLocalPlayerApplied = true;
    }
    if (isScreenPreviewPacket(packetId)) {
        if (capabilities().supportsScreenPreview) trackScreenPacket(packetId, payload);
        return;
    }
    if (packetId == RemoveActor && mScreenPreviewState.active()) {
        auto const actor = ports::packetCodec().parseRemoveActorUniqueId(payload);
        if (actor && mScreenPreviewState.shouldCloseForRemovedActor(*actor)) closeScreenPreview();
    }
    if (packetId == ChangeDimension) {
        if (auto const target = ports::packetCodec().parseChangeDimension(payload)) {
            auto pose = readLivePose();
            if (target->hasPosition) {
                pose.x           = target->x;
                pose.y           = target->y;
                pose.z           = target->z;
                pose.hasPosition = true;
            }
            ensureDimension(target->dimensionId, pose);
        } else addDrops(mDroppedPackets, 1);
        return;
    }
    if (PacketStreamer::isChunkPacketId(packetId) && !shouldInterruptCurrentTick() && nativeChunksAvailable()) {
        auto const                 guard = activeGuard();
        std::optional<std::string> adapted;
        if (mCrossVersionMode && packetId == FullChunkData) {
            adapted = protocol::adaptLevelChunkClientBiomeUpdate(
                payload,
                protocol::isGameVersionAtLeast(game::system::gameVersion(mContext), 60)
            );
        }
        std::vector<game::SerializedPacketData> batch;
        batch.push_back({packetId, adapted ? std::move(*adapted) : std::string(payload)});
        bool const first = std::exchange(mNativeSnapshotPending, false);
        auto const status =
            game::world::enqueueNativeSubChunkInjection(mContext, guard, guard.dimensionId, std::move(batch), first);
        if (game::isOk(status)) return;
        report(status);
        if (game::errorOf(status)->code == game::ErrorCode::StaleSession) {
            mSessionFailed = true;
            return;
        }
        if (first) report(game::world::cancelNativeChunkInjection(mContext));
        // A rejected single packet can still use request-driven delivery without replaying a partial batch.
    }
    bool const checkInjection = !mInSnapshot && (packetId == GameRulesChanged || packetId == LevelEvent);
    auto const observed =
        mEnvironmentObserver
            .observe(packetId, payload, mInSnapshot, checkInjection && chunkInjectionHoldsReplay(), false);
    if (observed.consumed) return;
    if (observed.rewritten) payload = *observed.rewritten;
    mScoreboardTracker.observePacket(packetId, payload);
    bool const allowParticles = mBulkSeekMode && isInSeekParticleWindow(mCurrentTick, mSeekTargetTick, mSeekIsExport);
    mStreamer.injectGamePacket(packetId, payload, isLocalPlayer, mBulkSeekMode, allowParticles);
}

void WorldDriver::supplyTerrainChunks(std::span<format::SerializedPacket const> packets) {
    for (auto const& packet : packets) {
        if (PacketStreamer::isChunkPacketId(packet.packetId)) injectGamePacket(packet.packetId, packet.payload);
    }
}

bool WorldDriver::supplyTerrainChunks(format::PersistentChunkColumn const& column) {
    if (!mUsingPersistentChunks || !mCrossVersionMode || !capabilities().supportsPersistentChunks) return false;
    auto const dimension = mSync.currentDimensionId();
    if (shouldInterruptCurrentTick() || !dimension || (column.dimensionId >= 0 && *dimension != column.dimensionId)) {
        addDrops(mDroppedFrames, 1);
        return false;
    }
    if (column.dimensionId >= 0) return mStreamer.supplyTerrainChunks(column);
    auto resolved        = column;
    resolved.dimensionId = *dimension;
    return mStreamer.supplyTerrainChunks(resolved);
}

bool WorldDriver::applyPersistentChunk(std::string_view payload) {
    auto const column = format::decodePersistentChunkColumn(payload);
    if (column) return supplyTerrainChunks(*column);
    addDrops(mDroppedFrames, 1);
    return false;
}

void WorldDriver::applyPersistentBlockUpdates(format::PersistentBlockUpdates const& batch) {
    if (!mCrossVersionMode || batch.entries.empty()) return;
    auto const guard = activeGuard();
    if (shouldInterruptCurrentTick() || !mSync.currentDimensionId()
        || (batch.dimensionId >= 0 && batch.dimensionId != guard.dimensionId)
        || !game::client::capabilitySnapshot(mContext).persistentBlocks.available) {
        addDrops(mDroppedBlocks, batch.entries.size());
        return;
    }
    std::vector<game::PersistentBlockUpdateData> blocks;
    blocks.reserve(batch.entries.size());
    for (auto const& e : batch.entries) blocks.push_back({e.x, e.y, e.z, e.layer, e.blockNbt});
    mPendingPersistentOps.push_back({guard, std::move(blocks)});
}

void WorldDriver::applyPersistentBlockUpdate(format::PersistentBlockUpdateEntry const& entry) {
    applyPersistentBlockUpdates({-1, {entry}});
}

void WorldDriver::applyPersistentItemUpdate(format::PersistentItemUpdateEntry const& entry) {
    if (!mCrossVersionMode) return;
    if (shouldInterruptCurrentTick() || !mSync.currentDimensionId()
        || !game::client::capabilitySnapshot(mContext).persistentItems.available) {
        addDrops(mDroppedItems, 1);
        return;
    }
    game::PersistentItemUpdateData item{
        entry.actorUniqueId,
        entry.actorRuntimeId,
        static_cast<game::PersistentItemSlotKind>(entry.slot),
        entry.wasNonEmpty,
        entry.itemNbt
    };
    mPendingPersistentOps.push_back({activeGuard(), std::move(item)});
}

void WorldDriver::clearPendingPersistentOps() { mPendingPersistentOps.clear(); }

void WorldDriver::flushPendingPersistentOps() {
    if (mPendingPersistentOps.empty() || !hasJoinedReplayWorld() || shouldInterruptCurrentTick()
        || !mStreamer.isSettled() || (nativeChunksAvailable() && !game::world::isChunkInjectionSettled(mContext)))
        return;
    // Preserve the admission guard and ordering even if a provider call changes the current session.
    auto const ops = std::exchange(mPendingPersistentOps, {});
    for (auto const& op : ops) {
        if (auto const* blocks = std::get_if<std::vector<game::PersistentBlockUpdateData>>(&op.data)) {
            auto const status =
                game::world::applyPersistentBlockUpdates(mContext, op.guard, op.guard.dimensionId, *blocks);
            if (!game::isOk(status)) addDrops(mDroppedBlocks, blocks->size());
            report(status);
        } else {
            auto const& item   = std::get<game::PersistentItemUpdateData>(op.data);
            auto const  status = game::world::applyPersistentItemUpdate(mContext, op.guard, op.guard.dimensionId, item);
            if (!game::isOk(status)) addDrops(mDroppedItems, 1);
            report(status);
        }
    }
}

void WorldDriver::applyEntityMoveSample(format::EntityMoveSample const& sample) { applyEntityMoves({&sample, 1}); }

void WorldDriver::applyEntityMoves(std::span<format::EntityMoveSample const> moves) {
    if (moves.empty() || shouldInterruptCurrentTick()) return;
    if (!game::client::capabilitySnapshot(mContext).entityInterpolation.available || mStreamer.hasPendingWork()) {
        mStreamer.pushExternalEntityMoves(moves, mCurrentTick, mBulkSeekMode);
        return;
    }
    auto const guard = activeGuard();
    while (!moves.empty()) {
        auto const& s      = moves.front();
        auto const  status = game::world::applyEntityMoveSample(
            mContext,
            guard,
            {s.actorUniqueId, s.x, s.y, s.z, s.pitch, s.yaw, s.headYaw, s.bodyYaw, s.onGround, s.isPlayer}
        );
        if (!game::isOk(status)) {
            // Keep the rest of this batch behind the first move that needed wire delivery.
            mStreamer.pushExternalEntityMoves(moves, mCurrentTick, mBulkSeekMode);
            break;
        }
        moves = moves.subspan(1);
    }
}

void WorldDriver::setAudioListenerSample(AudioListenerSample const& sample) {
    {
        std::lock_guard lock(mAudioListenerMutex);
        mAudioListenerSample = sample;
    }
    if (capabilities().supportsMemoryAudio)
        report(
            game::audio::setListener(mContext, {sample.x, sample.y, sample.z, sample.valid, sample.followingRecorder})
        );
}

bool WorldDriver::shouldDispatchMemorySounds() const noexcept {
    return capabilities().supportsMemoryAudio
        && shouldDispatchReplayMemorySounds({
            .seekPending          = mBulkSeekMode || mSeekTargetTick >= 0,
            .processingSnapshot   = mInSnapshot,
            .paused               = mIsPaused,
            .continuousExport     = mExportTimelineActive && !mExportInitializing,
            .dropNewPreviewSounds = audio::preview::shouldDropNewSounds(),
        });
}

void WorldDriver::dispatchMemorySound(ReplayMemorySoundEvent const& event) {
    if (!event.blob || event.blob->empty() || !shouldDispatchMemorySounds()) return;
    AudioListenerSample listener;
    {
        std::lock_guard lock(mAudioListenerMutex);
        listener = mAudioListenerSample;
    }
    bool const spatial = event.is3D && game::client::capabilitySnapshot(mContext).nativeSpatialAudio.available;
    bool const valid =
        listener.valid && std::isfinite(listener.x) && std::isfinite(listener.y) && std::isfinite(listener.z);
    bool const firstPerson = !event.is3D && mFollowingRecorderFirstPerson && (!valid || listener.followingRecorder);
    float      distance    = -1.0f;
    if (!spatial && !firstPerson) {
        if (!valid) {
            auto const pose = readLivePose();
            listener        = {pose.x, pose.y, pose.z, pose.positionValid()};
        }
        if (listener.valid) {
            for (auto const& actor : queryWorldEntities()) {
                if (!actor.recorder) continue;
                distance = std::hypot(listener.x - actor.x, listener.y - actor.y, listener.z - actor.z);
                break;
            }
        }
    }
    float volume = event.volume;
    if (event.is3D && !spatial && !event.useLegacyMaxDistance && std::isfinite(distance) && distance >= 0.0f) {
        float const nearDist = std::isfinite(event.minDistance) ? std::max(0.0f, event.minDistance) : 0.0f;
        float const farDist  = std::isfinite(event.maxDistance) && event.maxDistance > nearDist
                                 ? event.maxDistance
                                 : std::max(32.0f, nearDist + 1.0f);
        if (distance >= farDist) return;
        if (distance > nearDist) {
            float const gain  = (farDist - distance) / (farDist - nearDist);
            volume           *= gain * gain;
        }
        distance = -1.0f;
    }
    auto const effective =
        resolveMemorySoundEffectiveVolume(volume, firstPerson, spatial, event.minDistance, event.maxDistance, distance);
    if (!effective) return;
    report(
        game::audio::playMemorySound(
            mContext,
            {event.soundName,
             event.contentHash,
             event.is3D,
             event.minDistance,
             event.maxDistance,
             *effective,
             event.pitch,
             event.useLegacyMaxDistance,
             event.isTTS,
             *event.blob}
        )
    );
}

void WorldDriver::dispatchModRecord(ReplayModRecordEvent const& event) {
    if (!mModSessionActive) return;
    uint32_t flags = event.isBaseline ? PLAYBACK_RECORD_BASELINE : PLAYBACK_RECORD_NONE;
    if (event.catchUp || mBulkSeekMode) flags |= PLAYBACK_RECORD_CATCH_UP;
    integration::ModDataRegistry::instance().deliverModRecord(
        event.channelName,
        event.kind,
        event.version,
        event.tick,
        event.actorRuntimeId,
        flags,
        event.payload
    );
}

std::vector<WorldEntitySnapshot> WorldDriver::queryWorldEntities() const {
    auto const session = game::client::sessionState(mContext);
    if (!session.inWorld) return {};
    bool const replay = hasJoinedReplayWorld();
    auto const guard  = replay ? activeGuard() : session.guard;
    auto const result = game::world::enumerateLiveActors(mContext, guard);
    if (!game::isOk(result)) return {};
    auto const&                      actors = std::get<0>(result);
    auto const                       pose   = readLivePose();
    std::vector<WorldEntitySnapshot> entities;
    entities.reserve(actors.size());
    for (auto const& actor : actors) {
        if (actor.dimensionId != guard.dimensionId) continue;
        bool const local = (session.localActorId != 0 && actor.uniqueId == session.localActorId)
                        || (session.localRuntimeId != 0 && actor.runtimeId == session.localRuntimeId);
        if (replay && local) continue;
        bool const          recorder = replay ? actor.uniqueId == protocol::kRecordedPlayerUniqueId
                                           || actor.runtimeId == protocol::kRecordedPlayerRuntimeId
                                              : local;
        auto const&         pos      = actor.position;
        WorldEntitySnapshot entity;
        if (!recorder) entity.choice = makeEntityChoice(actor.uniqueId);
        entity.label = actor.displayName.empty() ? actor.typeId : actor.displayName;
        entity.filter =
            static_cast<uint8_t>(actor.isPlayer ? EntityFilterCategory::Players : EntityFilterCategory::Other);
        entity.x = pos.x;
        entity.y = pos.y;
        entity.z = pos.z;
        if (pose.positionValid()) entity.distance = std::hypot(pose.x - pos.x, pose.y - pos.y, pose.z - pos.z);
        entity.recorder = recorder;
        entity.player   = actor.isPlayer;
        entity.mob      = !actor.isPlayer;
        entities.push_back(std::move(entity));
    }
    return entities;
}

uint64_t WorldDriver::entityBindingRevision() const { return mStreamer.entityBindingRevision(); }

void WorldDriver::mergeCompatibilityStats(format::ReplayCompatibilityReport& report) const {
    mStreamer.mergeCompatibilityStats(report);
    addDrops(report.droppedPackets, mDroppedPackets);
    addDrops(report.droppedFrames, mDroppedFrames);
    addDrops(report.droppedBlocks, mDroppedBlocks);
    addDrops(report.droppedItems, mDroppedItems);
}

void WorldDriver::publishCompatSnapshot() const {
    integration::CompatSessionSnapshot snapshot{};
    if (mStreamer.hasActiveStream()) {
        snapshot.replayActive            = true;
        snapshot.previewing              = !mExportTimelineActive;
        snapshot.paused                  = mIsPaused && !mExportTimelineActive;
        snapshot.catchingUp              = mSeekTargetTick >= 0 || mBulkSeekMode;
        snapshot.firstPersonFollow       = mFollowingRecorderFirstPerson;
        snapshot.thirdPersonFollow       = mFollowingRecorder && !mFollowingRecorderFirstPerson;
        snapshot.wholeHudHidden          = mHudHidden;
        snapshot.currentTick             = mCurrentTick;
        snapshot.totalTicks              = mTotalTicks;
        snapshot.playbackSpeed           = mPlaybackSpeed;
        snapshot.replayTimeSeconds       = mCurrentTick / 20.0;
        snapshot.recordedPlayerRuntimeId = protocol::kRecordedPlayerRuntimeId;
        std::optional<int64_t> subject;
        if (mExportTimelineActive) {
            snapshot.firstPersonFollow = mExportCameraMode == model::CameraKeyframeMode::FirstPerson;
            snapshot.thirdPersonFollow = mExportCameraMode == model::CameraKeyframeMode::ThirdPerson;
            if (snapshot.firstPersonFollow || snapshot.thirdPersonFollow) {
                subject = mExportCameraSubject && !mExportCameraSubject->empty()
                            ? mStreamer.resolveSubjectRawId(*mExportCameraSubject)
                            : std::optional{protocol::kRecordedPlayerUniqueId};
            }
        } else if (mNativeFollow && mNativeFollow->followActive && mNativeFollow->subjectActorId) {
            subject                    = mNativeFollow->subjectActorId;
            snapshot.firstPersonFollow = !mNativeFollow->thirdPerson;
            snapshot.thirdPersonFollow = mNativeFollow->thirdPerson;
        } else if (mFollowingRecorder) {
            subject = protocol::kRecordedPlayerUniqueId;
        }
        if (subject) {
            snapshot.followedActorRuntimeId = *subject == protocol::kRecordedPlayerUniqueId
                                                ? protocol::kRecordedPlayerRuntimeId
                                                : mStreamer.roster().resolveRuntimeId(*subject).value_or(0);
        }
    }
    integration::publishCompatSessionSnapshot(snapshot);
}

} // namespace playback::core::replay
