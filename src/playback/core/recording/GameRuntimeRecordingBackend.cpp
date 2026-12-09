#include "playback/core/recording/GameRuntimeRecordingBackend.h"

#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/format/PlaybackMeta.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/packet/PacketLifecycle.h"
#include "playback/ports/PlatformHost.h"

#include <cmath>
#include <fstream>
#include <span>
#include <system_error>
#include <utility>

namespace playback::core::recording {

namespace {

[[nodiscard]] bool isPassiveCachePacket(uint16_t packetId, packet::PacketLifecycleSemantics const& semantics) noexcept {
    return packetId == core::protocol::PacketIds::FullChunkData || packetId == core::protocol::PacketIds::SubChunkPacket
        || packetId == core::protocol::PacketIds::SetTime || packetId == core::protocol::PacketIds::PlayerList
        || packetId == core::protocol::PacketIds::PlayerSkin || semantics.isConfiguration();
}

// An unresolved StartGame spawn is y = 32768 + eye height. Accept a remembered or handshake pose only when it
// sits inside the dimension the snapshot context will record.
[[nodiscard]] bool
isPoseInsideDimensionHeight(float x, float y, float z, int32_t minHeight, int32_t maxHeight) noexcept {
    return std::isfinite(x) && std::isfinite(y) && std::isfinite(z) && y >= static_cast<float>(minHeight)
        && y <= static_cast<float>(maxHeight);
}

void logRejectedSeedPose(bool& logged, char const* source, float y) {
    if (logged) {
        return;
    }
    logged = true;
    ports::logWarn(
        "Recording seed rejected {} pose y={}; outside the dimension height, using the default spawn",
        source,
        y
    );
}

} // namespace

GameRuntimeRecordingBackend::GameRuntimeRecordingBackend(ports::IGameRuntime& runtime) : mRuntime(runtime) {}

void GameRuntimeRecordingBackend::setThumbnailCaptureCallback(ThumbnailPngCaptureFn fn) {
    std::lock_guard lock(mMutex);
    mThumbnailCaptureFn = std::move(fn);
}

void GameRuntimeRecordingBackend::setReplayModeProvider(std::function<bool()> fn) {
    std::lock_guard lock(mMutex);
    mReplayModeFn = std::move(fn);
}

ports::RecordingBackendCapabilities GameRuntimeRecordingBackend::capabilities() const noexcept {
    return ports::RecordingBackendCapabilities{
        .packetCapture                  = mRuntime.capabilities().packetCapture,
        .passivePacketCache             = true,
        .requireInWorldToStart          = false,
        .supportsPersistentCrossVersion = false,
        .supportsResourcePackEmbed      = false,
        .supportsAsyncExport            = false,
    };
}

bool GameRuntimeRecordingBackend::isReplayMode() const noexcept {
    try {
        std::function<bool()> fn;
        {
            std::lock_guard lock(mMutex);
            fn = mReplayModeFn;
        }
        return fn ? fn() : false;
    } catch (...) {
        return false;
    }
}

bool GameRuntimeRecordingBackend::isInWorld() const noexcept { return mRuntime.isInWorld() || mRuntime.isInServer(); }

ports::RecordingDimensionInfo GameRuntimeRecordingBackend::currentDimension() const {
    std::lock_guard lock(mMutex);
    return ports::RecordingDimensionInfo{
        .dimensionId = mCurrentDimensionId,
        .minHeight   = -64,
        .maxHeight   = 320,
        .name        = "Overworld",
        .valid       = true,
    };
}

ports::LivePose GameRuntimeRecordingBackend::readLivePose() const { return mRuntime.readLivePose(); }

void GameRuntimeRecordingBackend::setInboundPacketObserver(ports::IGameRuntime::InboundPacketObserver observer) {
    mRuntime.setInboundPacketObserver(std::move(observer));
}

void GameRuntimeRecordingBackend::setPacketCaptureEnabled(bool enabled) { mRuntime.setPacketCaptureEnabled(enabled); }

void GameRuntimeRecordingBackend::refreshPassiveCacheNonEmptyLocked() {
    mPassiveCacheNonEmpty.store(!mPassiveCache.empty(), std::memory_order_release);
}

void GameRuntimeRecordingBackend::onIdleObservedPacket(uint16_t packetId, std::string payload) {
    auto const semantics = packet::describePacketLifecycle(packetId);
    if (!isPassiveCachePacket(packetId, semantics)) {
        return;
    }

    std::lock_guard lock(mMutex);
    mPassiveCache.observePacket(packetId, std::move(payload));
    refreshPassiveCacheNonEmptyLocked();
}

bool GameRuntimeRecordingBackend::filterObservedPacket(uint16_t packetId, std::string& payload) {
    auto const semantics = packet::describePacketLifecycle(packetId);
    if (semantics.lifecycle == packet::PacketLifecycle::Ignore) {
        return false;
    }

    std::lock_guard lock(mMutex);

    bool const isConfig = semantics.isConfiguration();
    bool const isChunk =
        packetId == core::protocol::PacketIds::FullChunkData || packetId == core::protocol::PacketIds::SubChunkPacket;
    bool const isSnapshotGame = packetId == core::protocol::PacketIds::SetTime
                             || packetId == core::protocol::PacketIds::PlayerList
                             || packetId == core::protocol::PacketIds::PlayerSkin;

    if (isConfig || isChunk || isSnapshotGame) {
        mPassiveCache.observePacket(packetId, payload);
        refreshPassiveCacheNonEmptyLocked();
    }

    if (isConfig && semantics.lifecycle == packet::PacketLifecycle::PreWorldHandshake) {
        return false;
    }

    if (packetId == core::protocol::PacketIds::PlayerList) {
        if (auto remapped = core::protocol::remapPlayerListFirstEntry(
                payload,
                mLocalSourceUniqueId,
                mLocalSourceUuid,
                core::protocol::kRecordedPlayerUniqueId,
                core::protocol::kSyntheticRecordedPlayerUuid
            )) {
            payload = std::move(*remapped);
        }
    }
    return true;
}

void GameRuntimeRecordingBackend::clearPassiveCache() {
    std::lock_guard lock(mMutex);
    mPassiveCache.clear();
    mLastValidPose = {};
    mPassiveCacheNonEmpty.store(false, std::memory_order_release);
}

bool GameRuntimeRecordingBackend::hasPassiveCacheData() const noexcept {
    return mPassiveCacheNonEmpty.load(std::memory_order_acquire);
}

bool GameRuntimeRecordingBackend::hasThumbnailProvider() const noexcept {
    try {
        std::lock_guard lock(mMutex);
        return static_cast<bool>(mThumbnailCaptureFn);
    } catch (...) {
        return false;
    }
}

bool GameRuntimeRecordingBackend::saveCapturedThumbnailPng(std::filesystem::path const& outPath) {
    if (outPath.empty()) {
        return false;
    }

    ThumbnailPngCaptureFn fn;
    {
        std::lock_guard lock(mMutex);
        fn = mThumbnailCaptureFn;
    }
    if (!fn) {
        return false;
    }

    std::vector<uint8_t> const bytes = fn();
    if (bytes.empty()) {
        return false;
    }

    std::error_code ec;
    if (auto const parent = outPath.parent_path(); !parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            return false;
        }
    }

    std::filesystem::path tmpPath  = outPath;
    tmpPath                       += ".tmp";
    {
        std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            return false;
        }
        out.write(reinterpret_cast<char const*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        out.flush();
        if (!out.good()) {
            out.close();
            std::filesystem::remove(tmpPath, ec);
            return false;
        }
    }

    std::filesystem::rename(tmpPath, outPath, ec);
    if (ec) {
        std::filesystem::remove(tmpPath, ec);
        return false;
    }
    return true;
}

void GameRuntimeRecordingBackend::seedLocalPlayerLocked(ports::LivePose const& livePose) {
    auto const& startGame     = mPassiveCache.startGameIdentity();
    auto const& localIdentity = mPassiveCache.localPlayerIdentity();

    bool  hasInitialPose = false;
    float poseX          = 0.0f;
    float poseY          = 72.0f;
    float poseZ          = 0.0f;
    float poseYaw        = 0.0f;
    float posePitch      = 0.0f;
    float poseFov        = 70.0f;

    // Same bounds written into snapshot_context below. Overworld until dimension height is read from the runtime.
    int32_t const dimensionMinHeight = -64;
    int32_t const dimensionMaxHeight = 320;

    if (livePose.valid) {
        mLastValidPose = livePose;
        hasInitialPose = true;
        poseX          = livePose.x;
        poseY          = livePose.y;
        poseZ          = livePose.z;
        poseYaw        = livePose.yaw;
        posePitch      = livePose.pitch;
        poseFov        = livePose.fov > 1.0f ? livePose.fov : 70.0f;
    } else if (mLastValidPose.valid
               && isPoseInsideDimensionHeight(
                   mLastValidPose.x,
                   mLastValidPose.y,
                   mLastValidPose.z,
                   dimensionMinHeight,
                   dimensionMaxHeight
               )) {
        hasInitialPose = true;
        poseX          = mLastValidPose.x;
        poseY          = mLastValidPose.y;
        poseZ          = mLastValidPose.z;
        poseYaw        = mLastValidPose.yaw;
        posePitch      = mLastValidPose.pitch;
        poseFov        = mLastValidPose.fov > 1.0f ? mLastValidPose.fov : 70.0f;
    } else if (startGame.has_value()
               && isPoseInsideDimensionHeight(
                   startGame->x,
                   startGame->y,
                   startGame->z,
                   dimensionMinHeight,
                   dimensionMaxHeight
               )) {
        poseX     = startGame->x;
        poseY     = startGame->y;
        poseZ     = startGame->z;
        poseYaw   = std::isfinite(startGame->yaw) ? startGame->yaw : 0.0f;
        posePitch = std::isfinite(startGame->pitch) ? startGame->pitch : 0.0f;
    } else if (!livePose.valid) {
        if (mLastValidPose.valid) {
            logRejectedSeedPose(mRejectedSeedPoseLogged, "remembered", mLastValidPose.y);
        } else if (startGame.has_value()) {
            logRejectedSeedPose(mRejectedSeedPoseLogged, "StartGame", startGame->y);
        }
    }

    mLatestSnapshotContext                    = core::format::PlaybackSnapshotContext{};
    mLatestSnapshotContext.dimensionId        = mCurrentDimensionId;
    mLatestSnapshotContext.dimensionMinHeight = dimensionMinHeight;
    mLatestSnapshotContext.dimensionMaxHeight = dimensionMaxHeight;
    mLatestSnapshotContext.dimensionName      = "Overworld";
    mLatestSnapshotContext.x                  = poseX;
    mLatestSnapshotContext.y                  = poseY;
    mLatestSnapshotContext.z                  = poseZ;
    mLatestSnapshotContext.yaw                = poseYaw;
    mLatestSnapshotContext.pitch              = posePitch;
    mLatestSnapshotContext.fov                = poseFov;
    mLatestSnapshotContext.hasView            = hasInitialPose;
    mLatestSnapshotContext.viewX              = poseX;
    mLatestSnapshotContext.viewY              = poseY;
    mLatestSnapshotContext.viewZ              = poseZ;
    mLatestSnapshotContext.viewYaw            = poseYaw;
    mLatestSnapshotContext.viewPitch          = posePitch;

    if (startGame.has_value()) {
        mLocalSourceUniqueId = startGame->entityUniqueId;
    } else if (localIdentity.has_value()) {
        mLocalSourceUniqueId = localIdentity->uniqueId;
    } else {
        mLocalSourceUniqueId.reset();
    }
    mLocalSourceUuid =
        localIdentity.has_value() ? std::optional<std::array<uint8_t, 16>>{localIdentity->uuid} : std::nullopt;

    core::protocol::MinimalAddPlayerSpec spec;
    spec.uuid      = core::protocol::kSyntheticRecordedPlayerUuid;
    spec.name      = (localIdentity.has_value() && !localIdentity->name.empty()) ? localIdentity->name : "Player";
    spec.runtimeId = core::protocol::kRecordedPlayerRuntimeId;
    spec.uniqueId  = core::protocol::kRecordedPlayerUniqueId;
    spec.x         = poseX;
    spec.y         = poseY - core::camera::kPlayerEyeHeight;
    spec.z         = poseZ;
    spec.pitch     = posePitch;
    spec.yaw       = poseYaw;
    spec.headYaw   = poseYaw;
    spec.gameType  = startGame.has_value() ? startGame->gameType : 0;
    spec.includePassengerOfBlockOptional =
        core::protocol::isGameVersionAtLeast(core::format::PlaybackMeta::currentGameVersion(), 60);
    mLocalPlayerSpec               = spec;
    mPendingLocalPlayerPoseRefresh = !livePose.valid;
    mLocalPlayerPayload            = core::protocol::encodeMinimalAddPlayer(spec);
}

void GameRuntimeRecordingBackend::onRecordingStarted(std::filesystem::path const& stagingDir) {
    (void)stagingDir;
    ports::LivePose const livePose = mRuntime.readLivePose();
    std::lock_guard       lock(mMutex);
    seedLocalPlayerLocked(livePose);
    mEntityMovements.clear();
    mTicksSinceLastRecordedMove = 0;
    mHasEmittedCameraInChunk    = false;
    mLastEmittedCamera          = {};
}

void GameRuntimeRecordingBackend::fillSnapshotBundleLocked(ports::RecordingSnapshotBundle& out) {
    PassiveWorldSnapshot passiveSnap = mPassiveCache.collectSnapshot();
    out                              = ports::RecordingSnapshotBundle{};
    out.context                      = mLatestSnapshotContext;
    out.configurationPackets         = std::move(passiveSnap.configurationPackets);
    out.levelChunkPackets            = std::move(passiveSnap.chunkPackets);
    out.entityPackets                = std::move(passiveSnap.snapshotGamePackets);
    out.localPlayerPayload           = mLocalPlayerPayload;
    out.dimensionId                  = mLatestSnapshotContext.dimensionId;
    mHasEmittedCameraInChunk         = false;
}

ports::RecordingSnapshotStatus GameRuntimeRecordingBackend::stepInitialSnapshot(
    ports::RecordingSnapshotBundle& out,
    bool                            finishNow,
    bool                            pendingDimensionSnapshot,
    std::string*                    error
) {
    (void)finishNow;
    (void)pendingDimensionSnapshot;
    (void)error;
    std::lock_guard lock(mMutex);
    fillSnapshotBundleLocked(out);
    return ports::RecordingSnapshotStatus::Ready;
}

bool GameRuntimeRecordingBackend::beginRotationSnapshot(std::string* error) {
    (void)error;
    return true;
}

ports::RecordingSnapshotStatus GameRuntimeRecordingBackend::stepRotationSnapshot(
    ports::RecordingSnapshotBundle& out,
    bool                            finalPass,
    std::string*                    error
) {
    (void)finalPass;
    (void)error;
    std::lock_guard lock(mMutex);
    fillSnapshotBundleLocked(out);
    return ports::RecordingSnapshotStatus::Ready;
}

void GameRuntimeRecordingBackend::collectTickStateDelta(ports::RecordingTickDelta& out) {
    ports::LivePose const pose = mRuntime.readLivePose();
    if (!pose.valid) {
        return;
    }

    std::lock_guard lock(mMutex);
    mLastValidPose                   = pose;
    float const fov                  = pose.fov > 1.0f ? pose.fov : 70.0f;
    mLatestSnapshotContext.x         = pose.x;
    mLatestSnapshotContext.y         = pose.y;
    mLatestSnapshotContext.z         = pose.z;
    mLatestSnapshotContext.yaw       = pose.yaw;
    mLatestSnapshotContext.pitch     = pose.pitch;
    mLatestSnapshotContext.fov       = fov;
    mLatestSnapshotContext.hasView   = true;
    mLatestSnapshotContext.viewX     = pose.x;
    mLatestSnapshotContext.viewY     = pose.y;
    mLatestSnapshotContext.viewZ     = pose.z;
    mLatestSnapshotContext.viewYaw   = pose.yaw;
    mLatestSnapshotContext.viewPitch = pose.pitch;

    if (mPendingLocalPlayerPoseRefresh) {
        mLocalPlayerSpec.x             = pose.x;
        mLocalPlayerSpec.y             = pose.y - core::camera::kPlayerEyeHeight;
        mLocalPlayerSpec.z             = pose.z;
        mLocalPlayerSpec.pitch         = pose.pitch;
        mLocalPlayerSpec.yaw           = pose.yaw;
        mLocalPlayerSpec.headYaw       = pose.yaw;
        mPendingLocalPlayerPoseRefresh = false;
        mLocalPlayerPayload            = core::protocol::encodeMinimalAddPlayer(mLocalPlayerSpec);
    }

    core::format::EntityMoveSample const sample{
        .actorUniqueId = core::protocol::kRecordedPlayerUniqueId,
        .x             = pose.x,
        .y             = pose.y,
        .z             = pose.z,
        .pitch         = pose.pitch,
        .yaw           = pose.yaw,
        .headYaw       = pose.yaw,
        .bodyYaw       = pose.yaw,
        .onGround      = true,
        .isPlayer      = true,
    };

    auto moves = mEntityMovements.filterChanged(std::span{&sample, 1});
    if (!moves.empty() || mTicksSinceLastRecordedMove >= 20) {
        if (moves.empty()) {
            moves.push_back(sample);
        }
        out.entityMoves             = std::move(moves);
        mTicksSinceLastRecordedMove = 0;
    } else {
        ++mTicksSinceLastRecordedMove;
    }

    EmittedCameraState const nextCam{
        .offsetX   = 0.0f,
        .offsetY   = 0.0f,
        .offsetZ   = 0.0f,
        .fov       = fov,
        .viewX     = pose.x,
        .viewY     = pose.y,
        .viewZ     = pose.z,
        .viewYaw   = pose.yaw,
        .viewPitch = pose.pitch,
    };
    if (!mHasEmittedCameraInChunk || mLastEmittedCamera != nextCam) {
        out.cameraSample = ports::RecordingCameraSample{
            .offsetX   = nextCam.offsetX,
            .offsetY   = nextCam.offsetY,
            .offsetZ   = nextCam.offsetZ,
            .fov       = nextCam.fov,
            .hasView   = true,
            .viewX     = nextCam.viewX,
            .viewY     = nextCam.viewY,
            .viewZ     = nextCam.viewZ,
            .viewYaw   = nextCam.viewYaw,
            .viewPitch = nextCam.viewPitch,
        };
        mLastEmittedCamera       = nextCam;
        mHasEmittedCameraInChunk = true;
    }
}

void GameRuntimeRecordingBackend::clearTickStateCaches() {
    std::lock_guard lock(mMutex);
    mEntityMovements.clear();
    mTicksSinceLastRecordedMove = 0;
    mHasEmittedCameraInChunk    = false;
    mLastEmittedCamera          = {};
}

} // namespace playback::core::recording
