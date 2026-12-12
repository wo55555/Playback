#include "playback/core/replay/GameRuntimeReplayBackend.h"

#include "playback/CompatApi.h"
#include "playback/core/format/ByteBuffer.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/replay/ReplayMemorySoundCache.h"
#include "playback/core/replay/ReplayStartGameEnvironment.h"
#include "playback/integration/ModDataRegistry.h"
#include "playback/ports/PlatformHost.h"

#include <cmath>
#include <optional>
#include <string>
#include <vector>

namespace playback::core::replay {

namespace {

// ChangeDimension payload starts with a zigzag varint dimension id (protocol packet 61).
// A short or truncated payload is not a dimension change; the runtime still receives the bytes as-is.
[[nodiscard]] std::optional<int32_t> readChangeDimensionId(std::string_view payload) {
    format::ByteBuffer buf(payload);
    auto const         dimension = buf.getVarInt();
    if (!dimension) {
        return std::nullopt;
    }
    return dimension.value();
}

} // namespace

GameRuntimeReplayBackend::GameRuntimeReplayBackend(ports::IGameRuntime& runtime) : mRuntime(runtime) {
    mStreamer.setTargetGameVersion(ports::platformHost().currentGameVersion());
}

GameRuntimeReplayBackend::~GameRuntimeReplayBackend() {
    if (mModSessionActive) {
        mModSessionActive = false;
        integration::ModDataRegistry::instance().endReplaySession();
    }
    mEntityVisibility.invalidate();
    mRuntime.clearEntityVisibility();
    mRuntime.setExportTimelineActive(false);
    mRuntime.unmountReplayResourcePacks();
    mRuntime.setWorldEnvActive(false);
}

void GameRuntimeReplayBackend::setWorldPlatformId(int32_t platformId) noexcept {
    mWorldPlatformId.store(platformId, std::memory_order_release);
    mHasWorldPlatformId.store(true, std::memory_order_release);
}

void GameRuntimeReplayBackend::setTargetGameVersion(std::string version) { mStreamer.setTargetGameVersion(version); }

ports::IGameRuntime& GameRuntimeReplayBackend::runtime() noexcept { return mRuntime; }

ports::IGameRuntime const& GameRuntimeReplayBackend::runtime() const noexcept { return mRuntime; }

ReplayWorldLifecycle& GameRuntimeReplayBackend::lifecycle() noexcept { return mLifecycle; }

ReplayWorldLifecycle const& GameRuntimeReplayBackend::lifecycle() const noexcept { return mLifecycle; }

ReplayPacketStreamer& GameRuntimeReplayBackend::streamer() noexcept { return mStreamer; }

ReplayPacketStreamer const& GameRuntimeReplayBackend::streamer() const noexcept { return mStreamer; }

ReplayDimensionTransitionTracker& GameRuntimeReplayBackend::dimensionTracker() noexcept { return mDimensionTracker; }

ReplayDimensionTransitionTracker const& GameRuntimeReplayBackend::dimensionTracker() const noexcept {
    return mDimensionTracker;
}

void GameRuntimeReplayBackend::setDimensionPollTime(std::optional<std::chrono::steady_clock::time_point> now) noexcept {
    mDimensionPollTime = now;
}

ports::ReplayBackendCapabilities GameRuntimeReplayBackend::capabilities() const noexcept {
    return ports::ReplayBackendCapabilities{
        .supportsLiveWorld        = true,
        .supportsSeekFreeze       = false,
        .supportsDimensionChange  = true,
        .supportsPersistentChunks = false,
        .supportsResourcePacks    = mRuntime.capabilities().resourcePacks,
        .supportsMemoryAudio      = mRuntime.capabilities().memoryAudio,
        .supportsModData          = true,
        .supportsScreenPreview    = false,
        .supportsBlockRaycast     = false,
    };
}

bool GameRuntimeReplayBackend::enterReplayWorld(ReplayWorldSpec const& spec, std::string* error) {
    auto const caps = mRuntime.capabilities();
    if (!caps.worldLaunch && !mRuntime.isInWorld()) {
        if (error != nullptr) {
            *error = "replay world launcher not ready and not in world";
        }
        return false;
    }

    ReplayWorldSpec effectiveSpec = spec;
    if (mHasWorldPlatformId.load(std::memory_order_acquire)) {
        effectiveSpec.platformId = mWorldPlatformId.load(std::memory_order_acquire);
    }

    mStreamer.beginExternalStream();
    auto const outcome = mLifecycle.beginReplayWorld(mRuntime, effectiveSpec);
    if (!outcome.ok) {
        mStreamer.endExternalStream();
        if (error != nullptr) {
            *error = outcome.error;
        }
        return false;
    }
    mBulkSeekMode = false;
    mCurrentTick  = 0;
    resetDimensionTracking();
    mScoreboardTracker.clear();
    mInSnapshot = false;
    mEnvironment.reset();
    mStartGameDaylightStopSent = false;
    mEntityVisibility.invalidate();
    mRuntime.clearEntityVisibility();
    mRuntime.setWorldEnvActive(true);
    if (!effectiveSpec.replayFile.empty()) {
        (void)mRuntime.mountReplayResourcePacks(effectiveSpec.replayFile);
    }
    integration::ModDataRegistry::instance().beginReplaySession();
    mModSessionActive = true;

    if (error != nullptr) {
        error->clear();
    }
    return true;
}

void GameRuntimeReplayBackend::leaveReplayWorld() {
    mStreamer.endExternalStream();
    mRuntime.clearMemorySoundCache();
    if (mModSessionActive) {
        mModSessionActive = false;
        integration::ModDataRegistry::instance().endReplaySession();
    }
    mBulkSeekMode = false;
    mCurrentTick  = 0;
    resetDimensionTracking();
    mScoreboardTracker.clear();
    mInSnapshot = false;
    mEnvironment.reset();
    mStartGameDaylightStopSent = false;
    mEntityVisibility.invalidate();
    mRuntime.clearEntityVisibility();
    mRuntime.setExportTimelineActive(false);
    mRuntime.unmountReplayResourcePacks();
    mRuntime.setSolidSky(false, 0);
    mRuntime.setWorldEnvActive(false);
    mRuntime.clearCameraOverride();
    mLifecycle.beginStop(mRuntime);
}

void GameRuntimeReplayBackend::tickWorldLifecycle(float dtSeconds) {
    auto const outcome = mLifecycle.tick(mRuntime, dtSeconds);
    if (outcome.launchFailed || outcome.justFinishedCleanup) {
        mStreamer.endExternalStream();
        if (mModSessionActive) {
            mModSessionActive = false;
            integration::ModDataRegistry::instance().endReplaySession();
        }
        mBulkSeekMode = false;
        mCurrentTick  = 0;
        resetDimensionTracking();
        mScoreboardTracker.clear();
        mInSnapshot = false;
        mEnvironment.reset();
        mStartGameDaylightStopSent = false;
        mEntityVisibility.invalidate();
        mRuntime.clearEntityVisibility();
        mRuntime.setExportTimelineActive(false);
        mRuntime.unmountReplayResourcePacks();
        mRuntime.setSolidSky(false, 0);
        mRuntime.setWorldEnvActive(false);
        mRuntime.clearCameraOverride();
    }

    if (!mLifecycle.hasJoinedReplayWorld() || !mStreamer.hasActiveStream()) {
        return;
    }

    // PC polls from the client control plane once a replay world is joined (ReplaySession::updateControlPlane).
    pollDimensionTransition(mDimensionPollTime.value_or(std::chrono::steady_clock::now()));

    if (outcome.justEnteredReplayWorld) {
        (void)mRuntime.takePendingSubChunkRequests();
    }

    uint64_t const                 subChunkReqCount = mRuntime.subChunkRequestCount();
    std::vector<std::string> const subChunkRequests = mRuntime.takePendingSubChunkRequests();
    mStreamer.tickSubChunkWaves(dtSeconds, subChunkReqCount, subChunkRequests);
    mStreamer.dispatchInjectBatch(mRuntime, true);
}

ports::ReplayWorldState GameRuntimeReplayBackend::worldState() const {
    bool const joined        = mLifecycle.hasJoinedReplayWorld();
    bool const transitioning = mLifecycle.isTransitioning();
    bool const inWorld       = mRuntime.isInWorld();

    return ports::ReplayWorldState{
        .active                     = mLifecycle.phase() != ReplayWorldPhase::Idle,
        .joined                     = joined,
        .ready                      = joined && inWorld,
        .transitioning              = transitioning,
        .dimensionTransitionPending = mDimensionTracker.isPending(),
        .statusBanner               = mLifecycle.statusBanner(),
    };
}

void GameRuntimeReplayBackend::sweepOrphanWorldsIfIdle() { mLifecycle.sweepOrphanWorldsIfIdle(mRuntime); }

void GameRuntimeReplayBackend::beginSnapshot(int32_t chunkIndex, core::format::PlaybackSnapshotContext const& ctx) {
    (void)chunkIndex;
    // PC chooses the dimension from snapshotContext.dimensionId before applying the snapshot
    // (ReplaySession::applySnapshot -> ensureReplayDimension). A matching id is not a change.
    noteRecordedDimension(ctx.dimensionId, mDimensionPollTime.value_or(std::chrono::steady_clock::now()));
    mInSnapshot = true;
    mRuntime.clearReplayParticles();
    if (mModSessionActive) {
        integration::ModDataRegistry::instance().resetReplayChannels();
    }
    mEnvironment.state().restoreInitialDaylightCycle();
    mStreamer.beginExternalSnapshot(mRuntime.subChunkRequestCount(), ctx);
    auto const removalPayloads = mScoreboardTracker.takeRemovalPayloads();
    for (auto const& payload : removalPayloads) {
        mStreamer.pushExternalPacket(
            protocol::PacketIds::RemoveObjective,
            payload,
            /*isConfiguration=*/false,
            /*isLocalPlayer=*/false,
            /*bulkSeek=*/false
        );
    }
}

void GameRuntimeReplayBackend::endSnapshot(int32_t chunkIndex) {
    (void)chunkIndex;
    mInSnapshot = false;
    mStreamer.endExternalSnapshot();
}

void GameRuntimeReplayBackend::applyConfigurationPacket(uint16_t packetId, std::string_view payload) {
    if (packetId == protocol::PacketIds::StartGame) {
        // StartGame is observed but stays out of the injected stream (the streamer refuses it).
        // Enforce immediately so a locked cycle emits the stopped flag before the next tick.
        // evaluate only publishes daylight once a time is known, and StartGame records none, so the
        // lock itself is what stops the cycle here (PC bakes the same lock into its own world).
        // That one-shot stop stays in the backend: the controller cannot publish daylight before a
        // time exists, and its daylight cache is private, so the skip lives here.
        applyStartGameEnvironment(mEnvironment.state(), payload);
        if (mEnvironment.state().startGameDaylightLocked() && !mStartGameDaylightStopSent) {
            mWorldEnvironment.setDaylightCycleStopped(true);
            mStartGameDaylightStopSent = true;
        }
        mEnvironment.enforce(androidEnvironmentSample(mRuntime.isInWorld()));
    }
    mStreamer.pushExternalPacket(packetId, payload, /*isConfiguration=*/true, /*isLocalPlayer=*/false, mBulkSeekMode);
}

void GameRuntimeReplayBackend::applyGamePacket(uint16_t packetId, std::string_view payload) {
    // Android has no chunk-injection flag, so only the snapshot window swallows Always-Day rules.
    // Observed before the packet is pushed, matching the previous inline order.
    ObserveResult const observed = mEnvironment.observe(
        packetId,
        payload,
        /*processingSnapshot=*/mInSnapshot,
        /*chunkInjectionPending=*/false,
        /*timelineChunksStreaming=*/false
    );
    if (observed.consumed) {
        return;
    }
    std::string_view const forwarded = observed.rewritten ? std::string_view{*observed.rewritten} : payload;
    mScoreboardTracker.observePacket(packetId, forwarded);
    if (packetId == protocol::PacketIds::ChangeDimension) {
        // The streamer already refuses to inject this packet. Mark the recorded target and wait;
        // the runtime follows the injected packet and must not be teleported from here.
        if (auto const target = readChangeDimensionId(forwarded)) {
            noteRecordedDimension(*target, mDimensionPollTime.value_or(std::chrono::steady_clock::now()));
        }
    }
    mStreamer.pushExternalPacket(
        packetId,
        forwarded,
        /*isConfiguration=*/false,
        /*isLocalPlayer=*/false,
        mBulkSeekMode
    );
}

void GameRuntimeReplayBackend::beginDimensionChange(int32_t dimensionId) {
    noteRecordedDimension(dimensionId, mDimensionPollTime.value_or(std::chrono::steady_clock::now()));
}

void GameRuntimeReplayBackend::applyLocalPlayerPayload(std::string_view payload) {
    if (payload.empty()) {
        return;
    }
    mStreamer.pushExternalPacket(
        protocol::PacketIds::AddPlayer,
        payload,
        /*isConfiguration=*/false,
        /*isLocalPlayer=*/true,
        mBulkSeekMode
    );
}

void GameRuntimeReplayBackend::applyEntityMoves(std::span<core::format::EntityMoveSample const> moves) {
    mStreamer.pushExternalEntityMoves(moves, mCurrentTick, mBulkSeekMode);
}

void GameRuntimeReplayBackend::onMemorySound(ports::ReplayMemorySoundEvent const& event) {
    if (mBulkSeekMode || !event.blob || event.blob->empty() || !mRuntime.capabilities().memoryAudio) {
        return;
    }

    float distance = -1.0f;
    if (!event.is3D) {
        auto const camera = mRuntime.readLivePose();
        if (camera.valid) {
            for (auto const& entity : mRuntime.queryWorldEntities()) {
                if (entity.recorder) {
                    distance = std::hypot(camera.x - entity.x, camera.y - entity.y, camera.z - entity.z);
                    break;
                }
            }
        }
    }

    float const effectiveVolume =
        computeMemorySoundVolume(event.volume, false, event.is3D, event.minDistance, event.maxDistance, distance);
    if (effectiveVolume < 0.005f) {
        return;
    }
    mRuntime.playMemorySound(
        ports::RuntimeMemorySoundRequest{
            .soundName            = event.soundName,
            .contentHash          = event.contentHash,
            .data                 = event.blob->data(),
            .size                 = event.blob->size(),
            .is3D                 = event.is3D,
            .minDistance          = event.minDistance,
            .maxDistance          = event.maxDistance,
            .volume               = effectiveVolume,
            .pitch                = event.pitch,
            .useLegacyMaxDistance = event.useLegacyMaxDistance,
            .isTTS                = event.isTTS,
        }
    );
}

void GameRuntimeReplayBackend::onModData(ports::ReplayModRecordEvent const& event) {
    uint32_t const flags = (event.isBaseline ? PLAYBACK_RECORD_BASELINE : PLAYBACK_RECORD_NONE)
                         | (mBulkSeekMode ? PLAYBACK_RECORD_CATCH_UP : 0u);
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

void GameRuntimeReplayBackend::onTickAdvanced(int32_t currentTick, bool bulkSeek) {
    mCurrentTick = currentTick;
    mStreamer.setExternalAppliedTick(currentTick);
    // A bulk seek only advances the recorded clock; the apply happens once when the seek ends.
    mEnvironment.state().advanceRecordedTime();
    if (!bulkSeek) {
        mEnvironment.enforce(androidEnvironmentSample(mRuntime.isInWorld()));
    }
}

void GameRuntimeReplayBackend::setTimeOfDayOverride(std::optional<double> ticks) {
    mEnvironment.setTimeOfDayOverride(ticks);
    mEnvironment.enforce(androidEnvironmentSample(mRuntime.isInWorld()));
}

void GameRuntimeReplayBackend::setWeatherOverride(ReplayWeatherMode mode) {
    mEnvironment.setWeatherOverride(mode);
    mEnvironment.enforce(androidEnvironmentSample(mRuntime.isInWorld()));
}

void GameRuntimeReplayBackend::setSolidSky(bool enabled, uint32_t color) { mRuntime.setSolidSky(enabled, color); }

void GameRuntimeReplayBackend::setBulkSeekMode(bool active) { mBulkSeekMode = active; }

void GameRuntimeReplayBackend::clearPendingDispatches() { mStreamer.clearPendingQueues(); }

void GameRuntimeReplayBackend::setObserverPose(keyframe::CameraRenderState const& pose) {
    mRuntime.applyCameraOverride(pose.x, pose.y, pose.z, pose.yaw, pose.pitch, pose.fov);
}

bool GameRuntimeReplayBackend::isReplaySettled() const {
    return mStreamer.pendingNormalCount() == 0 && mStreamer.pendingSubChunkCount() == 0;
}

void GameRuntimeReplayBackend::moveExportObserver(keyframe::CameraRenderState const& pose) { setObserverPose(pose); }

void GameRuntimeReplayBackend::onExportTimeline(bool active) { mRuntime.setExportTimelineActive(active); }

void GameRuntimeReplayBackend::applyEntityVisibility(
    state::editing::model::SceneVisibility const& visibility,
    uint64_t                                      subjectGeneration
) {
    if (auto const update = mEntityVisibility.computeUpdate(
            visibility,
            static_cast<std::size_t>(subjectGeneration),
            [this](std::string_view key) { return mStreamer.resolveSubjectRawId(key); }
        )) {
        mRuntime.setEntityVisibility(*update);
    }
}

void GameRuntimeReplayBackend::clearEntityVisibility() {
    mEntityVisibility.invalidate();
    mRuntime.clearEntityVisibility();
}

void GameRuntimeReplayBackend::invalidateEntityVisibility() noexcept { mEntityVisibility.invalidate(); }

void GameRuntimeReplayBackend::noteRecordedDimension(int32_t dimensionId, std::chrono::steady_clock::time_point now) {
    if (dimensionId < 0) {
        // -1 is "unknown", not a destination. It must not start or complete a transition.
        return;
    }
    if (!mRuntime.supportsDimensionReads()) {
        // Cannot observe the local dimension, so a transition would pend until timeout on every snapshot
        // (readLocalDimensionId stays -1). Trust the recording: accept the id and do not engage the tracker.
        mAcceptedDimensionId = dimensionId;
        return;
    }
    if (auto const pending = mDimensionTracker.pendingDimensionId()) {
        if (*pending == dimensionId) {
            // PC returns without dispatching when the in-flight target is already this dimension.
            return;
        }
        // A different target while one is in flight cancels it, then the next begin skips a generation.
        ports::logInfo(
            "Superseding pending replay dimension transition to {} with new target {}",
            *pending,
            dimensionId
        );
        mDimensionTracker.supersede();
    }
    if (mAcceptedDimensionId == dimensionId && !mDimensionTracker.isPending()) {
        return;
    }

    // Record and wait. PC would teleport the server player here; this backend injects nothing new.
    // The recorded ChangeDimension packet, which the streamer does not inject, is the runtime's cue.
    auto const generation = mDimensionTracker.beginTransition(dimensionId, {}, now);
    if (auto const request = mDimensionTracker.request()) {
        request->status.store(DimensionTransitionStatus::Succeeded, std::memory_order_release);
    }
    ports::logDebug(
        "Replay dimension transition generation {} started at tick {} toward dimension {}",
        generation,
        mCurrentTick,
        dimensionId
    );
}

void GameRuntimeReplayBackend::pollDimensionTransition(std::chrono::steady_clock::time_point now) {
    if (!mDimensionTracker.isPending()) {
        return;
    }
    auto const request = mDimensionTracker.request();
    auto const pending = mDimensionTracker.pendingDimensionId();
    if (!request || !pending) {
        mDimensionTransitionFailed = true;
        mDimensionTracker.cancelActive();
        ports::logError("Replay dimension transition lost its request");
        return;
    }

    auto const status = request->status.load(std::memory_order_acquire);
    if (status == DimensionTransitionStatus::Failed || status == DimensionTransitionStatus::Cancelled) {
        mDimensionTransitionFailed = true;
        mDimensionTracker.cancelActive();
        ports::logError("Replay dimension transition failed");
        return;
    }

    auto const    elapsed        = now - mDimensionTracker.startedAt();
    int32_t const localDimension = mRuntime.readLocalDimensionId();
    // -1 means the runtime does not know the dimension yet, so it cannot match the target.
    bool const dimensionMatches = localDimension >= 0 && localDimension == *pending;
    bool const screenVisible    = mRuntime.isDimensionTransitionScreenVisible();

    if (elapsed >= kDimensionTransitionTimeout) {
        // PC throws and stops the session (ReplaySessionWorld.cpp processPendingDimensionTransition), so a
        // timed-out transition never restarts. This backend has no session stop: drop pending so export can
        // proceed, and accept the target so the next same-dimension snapshot does not pend again.
        ports::logError(
            "Replay dimension transition generation {} to {} timed out after {} ms; localDimension={}, "
            "dimensionMatches={}, screenVisible={}",
            request->generation,
            *pending,
            mDimensionTracker.elapsedMs(now),
            localDimension,
            dimensionMatches,
            screenVisible
        );
        mDimensionTransitionFailed = true;
        mAcceptedDimensionId       = *pending;
        // cancelActive drops the request, so a later poll finds nothing pending and does not log again.
        // Accepting the target above is what stops the next same-dimension snapshot from re-pending.
        mDimensionTracker.cancelActive();
        return;
    }

    // PC also requires the server request to have reached Succeeded and the local player to exist.
    // Succeeded is recorded at begin (no server teleport). A missing player is approximated by id -1.
    // The loading/progress screen is the port stand-in for that client-side wait: while it is visible
    // the counter stays at zero, matching a transition that has not yet been acknowledged as settled.
    if (status != DimensionTransitionStatus::Succeeded || !dimensionMatches || screenVisible) {
        if (dimensionMatches && screenVisible && mDimensionTracker.settledUpdates() == 0) {
            ports::logDebug(
                "Replay dimension transition generation {} reached dimension {} behind the loading screen",
                request->generation,
                *pending
            );
        }
        mDimensionTracker.setSettledUpdates(0);
        return;
    }

    int const settledUpdates = mDimensionTracker.settledUpdates() + 1;
    mDimensionTracker.setSettledUpdates(settledUpdates);
    if (settledUpdates >= kDimensionTransitionSettleUpdates) {
        auto const completedGeneration = request->generation;
        ports::logDebug(
            "Replay dimension transition generation {} completed at tick {} in dimension {} after {} ms",
            completedGeneration,
            mCurrentTick,
            localDimension,
            mDimensionTracker.elapsedMs(now)
        );
        mAcceptedDimensionId = *pending;
        mDimensionTracker.noteCompleted(completedGeneration);
    }
}

EnvironmentSample GameRuntimeReplayBackend::androidEnvironmentSample(bool inWorld) noexcept {
    EnvironmentSample sample;
    sample.sessionActive  = true;
    sample.hasPlayer      = inWorld;
    sample.hasWeather     = inWorld;
    sample.paused         = false;
    sample.seekTargetTick = -1;
    return sample;
}

void GameRuntimeReplayBackend::GameRuntimeWorldEnvironment::applyLevelTime(int ticks) {
    mRuntime.applyWorldTime(ticks);
}

void GameRuntimeReplayBackend::GameRuntimeWorldEnvironment::writeWeather(
    float rain,
    float lightning,
    bool  writeFog,
    float fog
) {
    // The applier already substitutes rain for fog when writeFog is false. Do not map it again.
    (void)writeFog;
    mRuntime.pinWeather(rain, lightning, fog);
}

void GameRuntimeReplayBackend::GameRuntimeWorldEnvironment::setDaylightCycleStopped(bool stopped) {
    mRuntime.setDaylightCycleStopped(stopped);
}

void GameRuntimeReplayBackend::GameRuntimeWorldEnvironment::publishTimeState(
    int   recordedTicks,
    bool  daylightRunning,
    float partialTick
) {
    mRuntime.publishWorldTimeState(recordedTicks, daylightRunning, partialTick);
}

void GameRuntimeReplayBackend::GameRuntimeWorldEnvironment::publishTimeOverride(std::optional<double> ticks) {
    mRuntime.publishWorldTimeOverride(ticks);
}

void GameRuntimeReplayBackend::GameRuntimeWorldEnvironment::publishWeatherOverride(ReplayWeatherMode mode) {
    mRuntime.publishWeatherOverride(mode);
}

void GameRuntimeReplayBackend::resetDimensionTracking() noexcept {
    mDimensionTracker.reset();
    mAcceptedDimensionId       = -1;
    mDimensionTransitionFailed = false;
}

std::optional<ports::CapturedCameraPose> GameRuntimeReplayBackend::captureClientCamera() const {
    ports::LivePose const pose = mRuntime.readLivePose();
    if (!pose.valid) {
        return std::nullopt;
    }

    return ports::CapturedCameraPose{
        .x     = static_cast<double>(pose.x),
        .y     = static_cast<double>(pose.y),
        .z     = static_cast<double>(pose.z),
        .yaw   = pose.yaw,
        .pitch = pose.pitch,
        .roll  = 0.0f,
        .fov   = (std::isfinite(pose.fov) && pose.fov > 1.0f) ? pose.fov : 70.0f,
    };
}

} // namespace playback::core::replay
