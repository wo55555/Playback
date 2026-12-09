#include "playback/core/replay/GameRuntimeReplayBackend.h"

#include "playback/core/protocol/PacketIds.h"
#include "playback/ports/PlatformHost.h"

#include <cmath>
#include <vector>

namespace playback::core::replay {

GameRuntimeReplayBackend::GameRuntimeReplayBackend(ports::IGameRuntime& runtime) : mRuntime(runtime) {
    mStreamer.setTargetGameVersion(ports::platformHost().currentGameVersion());
}

GameRuntimeReplayBackend::~GameRuntimeReplayBackend() = default;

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

ports::ReplayBackendCapabilities GameRuntimeReplayBackend::capabilities() const noexcept {
    return ports::ReplayBackendCapabilities{
        .supportsLiveWorld        = true,
        .supportsSeekFreeze       = false,
        .supportsDimensionChange  = false,
        .supportsPersistentChunks = false,
        .supportsResourcePacks    = false,
        .supportsMemoryAudio      = false,
        .supportsModData          = false,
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

    if (error != nullptr) {
        error->clear();
    }
    return true;
}

void GameRuntimeReplayBackend::leaveReplayWorld() {
    mStreamer.endExternalStream();
    mBulkSeekMode = false;
    mCurrentTick  = 0;
    mRuntime.clearCameraOverride();
    mLifecycle.beginStop(mRuntime);
}

void GameRuntimeReplayBackend::tickWorldLifecycle(float dtSeconds) {
    auto const outcome = mLifecycle.tick(mRuntime, dtSeconds);
    if (outcome.launchFailed || outcome.justFinishedCleanup) {
        mStreamer.endExternalStream();
        mBulkSeekMode = false;
        mCurrentTick  = 0;
        mRuntime.clearCameraOverride();
    }

    if (!mLifecycle.hasJoinedReplayWorld() || !mStreamer.hasActiveStream()) {
        return;
    }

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
        .dimensionTransitionPending = false, // accepted limitation: this backend has no dimension-transition tracker
        .statusBanner               = mLifecycle.statusBanner(),
    };
}

void GameRuntimeReplayBackend::sweepOrphanWorldsIfIdle() { mLifecycle.sweepOrphanWorldsIfIdle(mRuntime); }

void GameRuntimeReplayBackend::beginSnapshot(int32_t chunkIndex, core::format::PlaybackSnapshotContext const& ctx) {
    (void)chunkIndex;
    mStreamer.beginExternalSnapshot(mRuntime.subChunkRequestCount(), ctx);
}

void GameRuntimeReplayBackend::endSnapshot(int32_t chunkIndex) {
    (void)chunkIndex;
    mStreamer.endExternalSnapshot();
}

void GameRuntimeReplayBackend::applyConfigurationPacket(uint16_t packetId, std::string_view payload) {
    mStreamer.pushExternalPacket(packetId, payload, /*isConfiguration=*/true, /*isLocalPlayer=*/false, mBulkSeekMode);
}

void GameRuntimeReplayBackend::applyGamePacket(uint16_t packetId, std::string_view payload) {
    mStreamer.pushExternalPacket(packetId, payload, /*isConfiguration=*/false, /*isLocalPlayer=*/false, mBulkSeekMode);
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

void GameRuntimeReplayBackend::onTickAdvanced(int32_t currentTick, bool bulkSeek) {
    (void)bulkSeek;
    mCurrentTick = currentTick;
    mStreamer.setExternalAppliedTick(currentTick);
}

void GameRuntimeReplayBackend::setBulkSeekMode(bool active) { mBulkSeekMode = active; }

void GameRuntimeReplayBackend::clearPendingDispatches() { mStreamer.clearPendingQueues(); }

void GameRuntimeReplayBackend::setObserverPose(keyframe::CameraRenderState const& pose) {
    mRuntime.applyCameraOverride(pose.x, pose.y, pose.z, pose.yaw, pose.pitch, pose.fov);
}

bool GameRuntimeReplayBackend::isReplaySettled() const {
    return mStreamer.pendingNormalCount() == 0 && mStreamer.pendingSubChunkCount() == 0;
}

void GameRuntimeReplayBackend::moveExportObserver(keyframe::CameraRenderState const& pose) { setObserverPose(pose); }

void GameRuntimeReplayBackend::onExportTimeline(bool active) { (void)active; }

void GameRuntimeReplayBackend::applyEntityVisibility(
    state::editing::model::SceneVisibility const& visibility,
    uint64_t                                      subjectGeneration
) {
    (void)mEntityVisibility.computeUpdate(visibility, static_cast<std::size_t>(subjectGeneration), {});
}

void GameRuntimeReplayBackend::clearEntityVisibility() { mEntityVisibility.invalidate(); }

void GameRuntimeReplayBackend::invalidateEntityVisibility() noexcept { mEntityVisibility.invalidate(); }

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
