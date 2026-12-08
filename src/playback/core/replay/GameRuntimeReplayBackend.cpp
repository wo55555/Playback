#include "playback/core/replay/GameRuntimeReplayBackend.h"

#include "playback/core/protocol/PacketIds.h"
#include "playback/ports/PlatformHost.h"

#include <cmath>
#include <utility>
#include <vector>

namespace playback::core::replay {

GameRuntimeReplayBackend::GameRuntimeReplayBackend(ports::IGameRuntime& runtime)
: mRuntime(runtime),
  mAlive(std::make_shared<std::atomic<bool>>(true)) {
    mStreamer.setTargetGameVersion(ports::platformHost().currentGameVersion());
}

GameRuntimeReplayBackend::~GameRuntimeReplayBackend() {
    if (mAlive) {
        mAlive->store(false, std::memory_order_release);
    }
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

    auto const outcome = mLifecycle.beginReplayWorld(mRuntime, effectiveSpec);
    if (!outcome.ok) {
        if (error != nullptr) {
            *error = outcome.error;
        }
        return false;
    }

    if (error != nullptr) {
        error->clear();
    }
    return true;
}

void GameRuntimeReplayBackend::leaveReplayWorld() {
    clearPendingDispatches();
    mRuntime.clearCameraOverride();
    mLifecycle.beginStop(mRuntime);
}

void GameRuntimeReplayBackend::tickWorldLifecycle(float dtSeconds) {
    auto const outcome = mLifecycle.tick(mRuntime, dtSeconds);
    if (outcome.launchFailed || outcome.justFinishedCleanup) {
        clearPendingDispatches();
        mRuntime.clearCameraOverride();
    }

    if (!mLifecycle.hasJoinedReplayWorld() || !mStreamer.isOpen()) {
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
        .dimensionTransitionPending = false,
        .statusBanner               = mLifecycle.statusBanner(),
    };
}

void GameRuntimeReplayBackend::sweepOrphanWorldsIfIdle() { mLifecycle.sweepOrphanWorldsIfIdle(mRuntime); }

void GameRuntimeReplayBackend::applyConfigurationPacket(uint16_t packetId, std::string_view payload) {
    if (!ReplayPacketStreamer::shouldInjectReplayPacket(packetId, true)) {
        return;
    }
    injectPacketAsync(packetId, payload);
}

void GameRuntimeReplayBackend::applyGamePacket(uint16_t packetId, std::string_view payload) {
    if (!ReplayPacketStreamer::shouldInjectReplayPacket(packetId)) {
        return;
    }
    injectPacketAsync(packetId, payload);
}

void GameRuntimeReplayBackend::applyLocalPlayerPayload(std::string_view payload) {
    if (payload.empty()) {
        return;
    }
    if (!ReplayPacketStreamer::shouldInjectReplayPacket(protocol::PacketIds::AddPlayer, true)) {
        return;
    }
    injectPacketAsync(protocol::PacketIds::AddPlayer, payload);
}

void GameRuntimeReplayBackend::clearPendingDispatches() { mStreamer.clearPendingQueues(); }

void GameRuntimeReplayBackend::setObserverPose(keyframe::CameraRenderState const& pose) {
    mRuntime.applyCameraOverride(pose.x, pose.y, pose.z, pose.yaw, pose.pitch, pose.fov);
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

void GameRuntimeReplayBackend::injectPacketAsync(uint16_t packetId, std::string_view payload) {
    auto alive = mAlive;
    mRuntime.enqueueGameThread([this, alive = std::move(alive), packetId, body = std::string(payload)]() {
        if (!alive->load(std::memory_order_acquire)) {
            return;
        }
        (void)mRuntime.injectPacketOnGameThread(packetId, body);
    });
}

} // namespace playback::core::replay
