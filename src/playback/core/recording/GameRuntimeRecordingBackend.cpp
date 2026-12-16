#include "playback/core/recording/GameRuntimeRecordingBackend.h"

#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/recording/LocalPlayerRemap.h"
#include "playback/packet/PacketLifecycle.h"
#include "playback/ports/PacketCodec.h"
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

[[nodiscard]] ports::RecordingDimensionInfo dimensionInfoForId(int32_t dimensionId) {
    switch (dimensionId) {
    case 1:
        return ports::RecordingDimensionInfo{
            .dimensionId = 1,
            .minHeight   = 0,
            .maxHeight   = 128,
            .name        = "Nether",
            .valid       = true,
        };
    case 2:
        return ports::RecordingDimensionInfo{
            .dimensionId = 2,
            .minHeight   = 0,
            .maxHeight   = 256,
            .name        = "TheEnd",
            .valid       = true,
        };
    default:
        return ports::RecordingDimensionInfo{
            .dimensionId = dimensionId,
            .minHeight   = -64,
            .maxHeight   = 320,
            .name        = "Overworld",
            .valid       = true,
        };
    }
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

void GameRuntimeRecordingBackend::setThumbnailRequestCallback(ThumbnailRequestFn fn) {
    std::lock_guard lock(mMutex);
    mThumbnailRequestFn = std::move(fn);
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

std::optional<int32_t> GameRuntimeRecordingBackend::readLiveDimensionId() const noexcept {
    int32_t const dimId = mRuntime.dimensionRuntime().readDimensionTransitionSnapshot().localDimensionId;
    if (dimId < 0) {
        return std::nullopt;
    }
    return dimId;
}

ports::RecordingDimensionInfo GameRuntimeRecordingBackend::currentDimension() const {
    if (auto const liveDimensionId = readLiveDimensionId(); liveDimensionId.has_value()) {
        return dimensionInfoForId(*liveDimensionId);
    }
    int32_t trackedDimensionId = 0;
    {
        std::lock_guard lock(mMutex);
        trackedDimensionId = mCurrentDimensionId;
    }
    return dimensionInfoForId(trackedDimensionId);
}

int64_t GameRuntimeRecordingBackend::currentLocalPlayerRuntimeId() const {
    std::lock_guard lock(mMutex);
    auto const      spec = buildLocalPlayerRemapSpecLocked();
    return spec.sourceRuntimeId ? static_cast<int64_t>(*spec.sourceRuntimeId) : 0;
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
    if (packetId == core::protocol::PacketIds::ChangeDimension) {
        if (auto const dimId = extractPacketDimension(packetId, payload); dimId.has_value()) {
            std::lock_guard lock(mMutex);
            mCurrentDimensionId = *dimId;
            mPassiveCache.setCurrentDimension(*dimId);
        }
        return;
    }

    auto const semantics = packet::describePacketLifecycle(packetId);
    if (!isPassiveCachePacket(packetId, semantics)) {
        return;
    }

    std::lock_guard lock(mMutex);
    mPassiveCache.observePacket(packetId, std::move(payload));
    refreshPassiveCacheNonEmptyLocked();
}

bool GameRuntimeRecordingBackend::filterObservedPacket(uint16_t packetId, std::string& payload) {
    if (packetId == core::protocol::PacketIds::CustomRuntimePacket
        && (packet::isLeviLaminaRegisterPacket(payload) || packet::isIgnoredCustomPacket(payload))) {
        return false;
    }

    auto const semantics = packet::describePacketLifecycle(packetId);
    if (semantics.lifecycle == packet::PacketLifecycle::Ignore) {
        if (!packet::isEntityMovementPacket(packetId)) {
            return false;
        }
        auto const runtimeId = packet::readMovementPacketRuntimeId(packetId, payload);
        if (!runtimeId) {
            return false;
        }
        std::lock_guard lock(mMutex);
        auto const      spec = buildLocalPlayerRemapSpecLocked();
        if (spec.sourceRuntimeId && *spec.sourceRuntimeId == *runtimeId) {
            return false;
        }
        return true;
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

    if (semantics.startsConfigurationEpoch || packetId == core::protocol::PacketIds::StartGame
        || packetId == core::protocol::PacketIds::PlayerList) {
        refreshLocalSourceLocked();
    }

    if (isConfig) {
        return false;
    }

    auto const spec = buildLocalPlayerRemapSpecLocked();
    if (canRemapLocalPlayerPacket(packetId, spec)) {
        auto remap = ports::packetCodec().remapLocalPlayerPacket(packetId, payload, spec);
        if (remap.remapped()) {
            payload = std::move(remap.payload);
        } else if (remap.failed()) {
            // Reject packets that failed remapping instead of recording unredacted data.
            ports::platformHost().log(
                ports::LogLevel::Warn,
                "Dropping packet during recording because local player remap failed"
            );
            return false;
        }
    }
    return true;
}

void GameRuntimeRecordingBackend::clearPassiveCache() {
    std::lock_guard lock(mMutex);
    mPassiveCache.clear();
    refreshLocalSourceLocked();
    mLastValidPose      = {};
    mCurrentDimensionId = 0;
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

void GameRuntimeRecordingBackend::requestThumbnailCapture() {
    ThumbnailRequestFn fn;
    {
        std::lock_guard lock(mMutex);
        fn = mThumbnailRequestFn;
    }
    if (fn) {
        fn();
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

void GameRuntimeRecordingBackend::refreshLocalSourceLocked() noexcept {
    auto const spec       = mPassiveCache.buildLocalPlayerRemapSpec();
    mLocalSourceUniqueId  = spec.sourceUniqueId;
    mLocalSourceRuntimeId = spec.sourceRuntimeId;
    mLocalSourceUuid      = spec.sourceUuid;
}

ports::LocalPlayerRemapSpec GameRuntimeRecordingBackend::buildLocalPlayerRemapSpecLocked() const noexcept {
    auto spec = mPassiveCache.buildLocalPlayerRemapSpec();
    if (!spec.sourceUniqueId) spec.sourceUniqueId = mLocalSourceUniqueId;
    if (spec.sourceUniqueId == mLocalSourceUniqueId) {
        if (!spec.sourceRuntimeId) spec.sourceRuntimeId = mLocalSourceRuntimeId;
        if (!spec.sourceUuid) spec.sourceUuid = mLocalSourceUuid;
    }
    return spec;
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

    auto const    dimInfo            = dimensionInfoForId(mCurrentDimensionId);
    int32_t const dimensionMinHeight = dimInfo.minHeight;
    int32_t const dimensionMaxHeight = dimInfo.maxHeight;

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
    mLatestSnapshotContext.dimensionId        = dimInfo.dimensionId;
    mLatestSnapshotContext.dimensionMinHeight = dimInfo.minHeight;
    mLatestSnapshotContext.dimensionMaxHeight = dimInfo.maxHeight;
    mLatestSnapshotContext.dimensionName      = dimInfo.name;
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

    refreshLocalSourceLocked();

    ports::MinimalAddPlayerSpec spec;
    spec.uuid        = core::protocol::kSyntheticRecordedPlayerUuid;
    spec.name        = (localIdentity.has_value() && !localIdentity->name.empty()) ? localIdentity->name : "Player";
    spec.runtimeId   = core::protocol::kRecordedPlayerRuntimeId;
    spec.uniqueId    = core::protocol::kRecordedPlayerUniqueId;
    spec.x           = poseX;
    spec.y           = poseY - core::camera::kPlayerEyeHeight;
    spec.z           = poseZ;
    spec.pitch       = posePitch;
    spec.yaw         = poseYaw;
    spec.headYaw     = poseYaw;
    spec.gameType    = startGame.has_value() ? startGame->gameType : 0;
    mLocalPlayerSpec = spec;
    mPendingLocalPlayerPoseRefresh = !livePose.valid;
    mLocalPlayerPayload            = ports::packetCodec().encodeMinimalAddPlayer(spec);
}

void GameRuntimeRecordingBackend::onRecordingStarted(std::filesystem::path const& stagingDir) {
    (void)stagingDir;
    auto const            liveDimensionId = readLiveDimensionId();
    ports::LivePose const livePose        = mRuntime.readLivePose();
    std::lock_guard       lock(mMutex);
    if (liveDimensionId.has_value()) {
        mCurrentDimensionId = *liveDimensionId;
    }
    mPassiveCache.setCurrentDimension(mCurrentDimensionId);
    seedLocalPlayerLocked(livePose);
    mEntityMovements.clear();
    mTicksSinceLastRecordedMove = 0;
    mHasEmittedCameraInChunk    = false;
    mLastEmittedCamera          = {};
}

void GameRuntimeRecordingBackend::fillSnapshotBundleLocked(ports::RecordingSnapshotBundle& out) {
    PassiveWorldSnapshot passiveSnap =
        mPassiveCache.collectSnapshot(buildLocalPlayerRemapSpecLocked(), mLatestSnapshotContext.dimensionId);
    out                      = ports::RecordingSnapshotBundle{};
    out.context              = mLatestSnapshotContext;
    out.configurationPackets = std::move(passiveSnap.configurationPackets);
    out.levelChunkPackets    = std::move(passiveSnap.chunkPackets);
    out.entityPackets        = std::move(passiveSnap.snapshotGamePackets);
    out.localPlayerPayload   = mLocalPlayerPayload;
    out.dimensionId          = mLatestSnapshotContext.dimensionId;
    mHasEmittedCameraInChunk = false;
}

ports::RecordingSnapshotStatus GameRuntimeRecordingBackend::stepInitialSnapshot(
    ports::RecordingSnapshotBundle& out,
    bool                            finishNow,
    bool                            pendingDimensionSnapshot,
    std::string*                    error
) {
    (void)finishNow;
    (void)error;
    if (pendingDimensionSnapshot) {
        auto const            liveDimensionId = readLiveDimensionId();
        ports::LivePose const livePose        = mRuntime.readLivePose();
        std::lock_guard       lock(mMutex);
        if (liveDimensionId.has_value()) {
            mCurrentDimensionId = *liveDimensionId;
        }
        mPassiveCache.setCurrentDimension(mCurrentDimensionId);
        seedLocalPlayerLocked(livePose);
        mEntityMovements.clear();
        mTicksSinceLastRecordedMove = 0;
        mHasEmittedCameraInChunk    = false;
        mLastEmittedCamera          = {};
        fillSnapshotBundleLocked(out);
        return ports::RecordingSnapshotStatus::Ready;
    }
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
    if (mLastValidPose.valid) {
        mLocalPlayerSpec.x             = mLastValidPose.x;
        mLocalPlayerSpec.y             = mLastValidPose.y - core::camera::kPlayerEyeHeight;
        mLocalPlayerSpec.z             = mLastValidPose.z;
        mLocalPlayerSpec.pitch         = mLastValidPose.pitch;
        mLocalPlayerSpec.yaw           = mLastValidPose.yaw;
        mLocalPlayerSpec.headYaw       = mLastValidPose.yaw;
        mPendingLocalPlayerPoseRefresh = false;
        mLocalPlayerPayload            = ports::packetCodec().encodeMinimalAddPlayer(mLocalPlayerSpec);
    }
    fillSnapshotBundleLocked(out);
    return ports::RecordingSnapshotStatus::Ready;
}

std::optional<int32_t>
GameRuntimeRecordingBackend::extractPacketDimension(uint16_t packetId, std::string_view payload) const {
    if (packetId == core::protocol::PacketIds::ChangeDimension || packetId == core::protocol::PacketIds::FullChunkData
        || packetId == core::protocol::PacketIds::SubChunkPacket) {
        return ports::packetCodec().extractPacketDimension(packetId, payload);
    }
    return std::nullopt;
}

void GameRuntimeRecordingBackend::commitDimensionTransition(int32_t newDimensionId) {
    auto const      dimInfo = dimensionInfoForId(newDimensionId);
    std::lock_guard lock(mMutex);
    mCurrentDimensionId = newDimensionId;
    mPassiveCache.setCurrentDimension(newDimensionId);
    mLatestSnapshotContext.dimensionId        = dimInfo.dimensionId;
    mLatestSnapshotContext.dimensionMinHeight = dimInfo.minHeight;
    mLatestSnapshotContext.dimensionMaxHeight = dimInfo.maxHeight;
    mLatestSnapshotContext.dimensionName      = dimInfo.name;
}

void GameRuntimeRecordingBackend::onDimensionChanged(int32_t oldDimensionId, int32_t newDimensionId) {
    auto const      dimInfo = dimensionInfoForId(newDimensionId);
    std::lock_guard lock(mMutex);
    mCurrentDimensionId = newDimensionId;
    mPassiveCache.setCurrentDimension(newDimensionId);
    mLatestSnapshotContext.dimensionId        = dimInfo.dimensionId;
    mLatestSnapshotContext.dimensionMinHeight = dimInfo.minHeight;
    mLatestSnapshotContext.dimensionMaxHeight = dimInfo.maxHeight;
    mLatestSnapshotContext.dimensionName      = dimInfo.name;
    if (oldDimensionId != newDimensionId) {
        mLastValidPose          = {};
        mRejectedSeedPoseLogged = false;
    }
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
        mLocalPlayerPayload            = ports::packetCodec().encodeMinimalAddPlayer(mLocalPlayerSpec);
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
