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

void mergePose(ports::LivePose& dst, ports::LivePose const& src) noexcept {
    if (src.positionValid() && std::isfinite(src.x) && std::isfinite(src.y) && std::isfinite(src.z)) {
        dst.x           = src.x;
        dst.y           = src.y;
        dst.z           = src.z;
        dst.hasPosition = true;
    }
    if (src.rotationValid() && std::isfinite(src.yaw) && std::isfinite(src.pitch)) {
        dst.yaw         = src.yaw;
        dst.pitch       = src.pitch;
        dst.hasRotation = true;
    }
    if (src.fovValid() && std::isfinite(src.fov) && src.fov > 1.0f) {
        dst.fov    = src.fov;
        dst.hasFov = true;
    }
    if (src.groundedValid()) {
        dst.onGround    = src.onGround;
        dst.hasGrounded = true;
    }
}

bool conflicts(ports::LocalPlayerRemapSpec const& spec, ports::LocalIdentitySnapshot const& live) {
    return (spec.sourceUniqueId && live.uniqueId && spec.sourceUniqueId != live.uniqueId)
        || (spec.sourceRuntimeId && live.runtimeId && spec.sourceRuntimeId != live.runtimeId)
        || (spec.sourceUuid && live.uuid && spec.sourceUuid != live.uuid);
}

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

void GameRuntimeRecordingBackend::setThumbnailProvider(visuals::ReplayThumbnailCaptureProvider* provider) {
    std::lock_guard lock(mMutex);
    mThumbnailProvider = provider;
}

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
    auto const                          rtCaps = mRuntime.capabilities();
    ports::RecordingBackendCapabilities caps{
        .packetCapture                  = rtCaps.packetCapture,
        .passivePacketCache             = true,
        .requireInWorldToStart          = false,
        .supportsPersistentCrossVersion = false,
        .supportsResourcePackEmbed      = false,
        .supportsAsyncExport            = false,
    };
    caps.packetCodec = rtCaps.packetCodec;
    caps.clientTick  = rtCaps.clientTick;
    return caps;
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
    auto const      sessionId = mRuntime.worldSessionId();
    auto const      live      = mRuntime.readLocalIdentity();
    bool const      verified  = live.isValid() && (!sessionId || live.worldSessionId == sessionId);
    if (verified && live.runtimeId) return static_cast<int64_t>(*live.runtimeId);
    if (mLocalSourceWorldSessionId && sessionId != mLocalSourceWorldSessionId) return 0;
    auto spec = mPassiveCache.buildLocalPlayerRemapSpec(activeTargetUuidLocked());
    if (!mHandshakeRejected) {
        if (verified && conflicts(spec, live)) return 0;
        if (spec.sourceRuntimeId) return static_cast<int64_t>(*spec.sourceRuntimeId);
    }
    spec.sourceUniqueId  = mLocalSourceUniqueId;
    spec.sourceUuid      = mLocalSourceUuid;
    spec.sourceRuntimeId = mLocalSourceRuntimeId;
    return verified && conflicts(spec, live) ? 0 : static_cast<int64_t>(spec.sourceRuntimeId.value_or(0));
}

ports::LivePose GameRuntimeRecordingBackend::readLivePose() const { return mRuntime.readLivePose(); }

void GameRuntimeRecordingBackend::setInboundPacketObserver(ports::IGameRuntime::InboundPacketObserver observer) {
    mRuntime.setInboundPacketObserver(std::move(observer));
}

void GameRuntimeRecordingBackend::setPacketCaptureEnabled(bool enabled) { mRuntime.setPacketCaptureEnabled(enabled); }

void GameRuntimeRecordingBackend::refreshPassiveCacheNonEmptyLocked() {
    mPassiveCacheNonEmpty.store(!mPassiveCache.empty(), std::memory_order_release);
}

void GameRuntimeRecordingBackend::onWorldSessionChanged(uint64_t worldSessionId) {
    std::lock_guard lock(mMutex);
    syncWorldSessionLocked(worldSessionId);
}

void GameRuntimeRecordingBackend::syncWorldSessionLocked(uint64_t sessionId) {
    mPassiveCache.onWorldSessionChanged(sessionId);
    if (mLocalSourceWorldSessionId && mLocalSourceWorldSessionId != sessionId) {
        resetLocalSourceLocked();
        mLastValidPose   = {};
        mLocalPlayerSpec = {};
        mLocalPlayerPayload.clear();
        mCurrentDimensionId = 0;
        refreshPassiveCacheNonEmptyLocked();
    }
    mLocalSourceWorldSessionId = sessionId;
}

void GameRuntimeRecordingBackend::onPausedObservedPacket(
    uint16_t                packetId,
    std::string             payload,
    std::optional<uint32_t> serializationMode
) {
    onIdleObservedPacket(packetId, std::move(payload), serializationMode);
}

void GameRuntimeRecordingBackend::onIdleObservedPacket(
    uint16_t                packetId,
    std::string             payload,
    std::optional<uint32_t> serializationMode
) {
    std::lock_guard lock(mMutex);
    syncWorldSessionLocked(mRuntime.worldSessionId());
    if (packetId == core::protocol::PacketIds::ChangeDimension) {
        if (auto const dimId = extractPacketDimension(packetId, payload); dimId.has_value()) {
            mCurrentDimensionId = *dimId;
            mPassiveCache.setCurrentDimension(*dimId);
        }
        return;
    }

    auto const semantics = packet::describePacketLifecycle(packetId);
    if (!isPassiveCachePacket(packetId, semantics)) {
        return;
    }

    if (semantics.startsConfigurationEpoch || packetId == core::protocol::PacketIds::StartGame)
        resetLocalSourceLocked();
    mPassiveCache.observePacket(packetId, std::move(payload), serializationMode);
    refreshPassiveCacheNonEmptyLocked();
}

TerrainFilterStats GameRuntimeRecordingBackend::terrainStats() const noexcept {
    std::lock_guard lock(mMutex);
    return mTerrainStats;
}

bool GameRuntimeRecordingBackend::filterObservedPacket(
    uint16_t                packetId,
    std::string&            payload,
    std::optional<uint32_t> serializationMode
) {
    std::lock_guard lock(mMutex);
    syncWorldSessionLocked(mRuntime.worldSessionId());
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
        auto const spec = buildLocalPlayerRemapSpecLocked();
        if (spec.sourceRuntimeId && *spec.sourceRuntimeId == *runtimeId) {
            return false;
        }
        return true;
    }

    bool const isConfig = semantics.isConfiguration();
    bool const isChunk =
        packetId == core::protocol::PacketIds::FullChunkData || packetId == core::protocol::PacketIds::SubChunkPacket;
    bool const isSnapshotGame = packetId == core::protocol::PacketIds::SetTime
                             || packetId == core::protocol::PacketIds::PlayerList
                             || packetId == core::protocol::PacketIds::PlayerSkin;

    if (isChunk) {
        auto filter = filterTerrainPacket(packetId, payload, ports::packetCodec());
        if (filter.status == TerrainFilterStatus::DegradedBlobDependent) {
            ++mTerrainStats.degradedBlobTerrainPackets;
            return false;
        }
        if (filter.status == TerrainFilterStatus::DegradedInvalid) {
            if (filter.decoded) {
                ++mTerrainStats.degradedInvalidTerrainPackets;
                return false;
            }
            ++mTerrainStats.degradedUnparsedTerrainPackets;
        } else if (filter.status == TerrainFilterStatus::Filtered) {
            payload = std::move(filter.filteredPayload);
            ++mTerrainStats.filteredSubChunkPackets;
            mTerrainStats.droppedSubChunkEntries += filter.droppedSubChunks;
        }
    }
    if (semantics.startsConfigurationEpoch || packetId == core::protocol::PacketIds::StartGame)
        resetLocalSourceLocked();
    if (isConfig || isChunk || isSnapshotGame) {
        mPassiveCache.observePacket(packetId, payload, serializationMode);
        refreshPassiveCacheNonEmptyLocked();
    }

    if (isConfig) {
        if (semantics.startsConfigurationEpoch || packetId == core::protocol::PacketIds::StartGame) {
            refreshLocalSourceLocked();
        }
        return false;
    }

    auto const spec = buildLocalPlayerRemapSpecLocked();
    if (canRemapLocalPlayerPacket(packetId, spec)) {
        auto remap = ports::packetCodec().remapLocalPlayerPacket(packetId, payload, spec, serializationMode);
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
    resetLocalSourceLocked();
    mLocalSourceWorldSessionId = 0;
    mLastValidPose             = {};
    mCurrentDimensionId        = 0;
    mPassiveCacheNonEmpty.store(false, std::memory_order_release);
}

bool GameRuntimeRecordingBackend::hasPassiveCacheData() const noexcept {
    return mPassiveCacheNonEmpty.load(std::memory_order_acquire);
}

bool GameRuntimeRecordingBackend::hasThumbnailProvider() const noexcept {
    try {
        std::lock_guard lock(mMutex);
        return mThumbnailProvider != nullptr || static_cast<bool>(mThumbnailCaptureFn);
    } catch (...) {
        return false;
    }
}

void GameRuntimeRecordingBackend::requestThumbnailCapture() { requestThumbnailCapture(0); }

void GameRuntimeRecordingBackend::requestThumbnailCapture(uint64_t sessionId) {
    if (sessionId == 0) return;
    visuals::ReplayThumbnailCaptureProvider* provider;
    ThumbnailRequestFn                       fn;
    {
        std::lock_guard lock(mMutex);
        mThumbnailSessionId = sessionId;
        provider            = mThumbnailProvider;
        fn                  = mThumbnailRequestFn;
    }
    if (provider) {
        provider->requestReplayThumbnailCapture(sessionId);
    } else if (fn) {
        fn();
    }
}

void GameRuntimeRecordingBackend::cancelThumbnailCapture(uint64_t sessionId) {
    visuals::ReplayThumbnailCaptureProvider* provider;
    {
        std::lock_guard lock(mMutex);
        if (sessionId == 0 || sessionId == mThumbnailSessionId) mThumbnailSessionId = 0;
        provider = mThumbnailProvider;
    }
    if (provider) provider->cancelReplayThumbnailCapture(sessionId);
}

static bool
writeThumbnailPng(GameRuntimeRecordingBackend::ThumbnailPngCaptureFn const& fn, std::filesystem::path const& outPath) {
    if (!fn || outPath.empty()) {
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

bool GameRuntimeRecordingBackend::saveCapturedThumbnailPng(std::filesystem::path const& outPath) {
    ThumbnailPngCaptureFn fn;
    {
        std::lock_guard lock(mMutex);
        if (mThumbnailSessionId != 0) return false;
        fn = mThumbnailCaptureFn;
    }
    return writeThumbnailPng(fn, outPath);
}

bool GameRuntimeRecordingBackend::saveCapturedThumbnailPng(uint64_t sessionId, std::filesystem::path const& outPath) {
    visuals::ReplayThumbnailCaptureProvider* provider;
    ThumbnailPngCaptureFn                    fn;
    {
        std::lock_guard lock(mMutex);
        if (sessionId == 0 || sessionId != mThumbnailSessionId) return false;
        mThumbnailSessionId = 0;
        provider            = mThumbnailProvider;
        fn                  = mThumbnailCaptureFn;
    }
    if (provider) return provider->saveReplayThumbnail(sessionId, outPath);
    return writeThumbnailPng(fn, outPath);
}

void GameRuntimeRecordingBackend::resetLocalSourceLocked() {
    mLocalSourceUniqueId.reset();
    mLocalSourceRuntimeId.reset();
    mLocalSourceUuid.reset();
    mLocalSourceName.clear();
    mHandshakeRejected = false;
}

void GameRuntimeRecordingBackend::refreshLocalSourceLocked() { (void)buildLocalPlayerRemapSpecLocked(); }

ports::LocalPlayerRemapSpec GameRuntimeRecordingBackend::buildLocalPlayerRemapSpecLocked() {
    auto const sessionId = mRuntime.worldSessionId();
    syncWorldSessionLocked(sessionId);
    auto const live     = mRuntime.readLocalIdentity();
    bool const verified = live.isValid() && (!sessionId || live.worldSessionId == sessionId);
    auto       spec     = mPassiveCache.buildLocalPlayerRemapSpec(activeTargetUuidLocked());
    if (!mHandshakeRejected && verified && conflicts(spec, live)) {
        // Keep unrelated configuration and terrain, but quarantine this handshake until the next epoch.
        resetLocalSourceLocked();
        mHandshakeRejected = true;
    }
    if (mHandshakeRejected) {
        spec.sourceUniqueId.reset();
        spec.sourceRuntimeId.reset();
        spec.sourceUuid.reset();
    }
    auto const& player = mPassiveCache.localPlayerIdentity();
    std::string name   = !mHandshakeRejected && player ? player->name : std::string{};
    if (verified) {
        if (live.uniqueId) spec.sourceUniqueId = live.uniqueId;
        if (live.runtimeId) spec.sourceRuntimeId = live.runtimeId;
        if (live.uuid) spec.sourceUuid = live.uuid;
        if (!live.name.empty()) name = live.name;
    }
    bool const sameSource =
        (!spec.sourceUniqueId || !mLocalSourceUniqueId || spec.sourceUniqueId == mLocalSourceUniqueId)
        && (!spec.sourceRuntimeId || !mLocalSourceRuntimeId || spec.sourceRuntimeId == mLocalSourceRuntimeId)
        && (!spec.sourceUuid || !mLocalSourceUuid || spec.sourceUuid == mLocalSourceUuid);
    if (sameSource) {
        if (!spec.sourceUniqueId) spec.sourceUniqueId = mLocalSourceUniqueId;
        if (!spec.sourceRuntimeId) spec.sourceRuntimeId = mLocalSourceRuntimeId;
        if (!spec.sourceUuid) spec.sourceUuid = mLocalSourceUuid;
        if (name.empty()) name = mLocalSourceName;
    }
    mLocalSourceUniqueId  = spec.sourceUniqueId;
    mLocalSourceRuntimeId = spec.sourceRuntimeId;
    mLocalSourceUuid      = spec.sourceUuid;
    mLocalSourceName      = std::move(name);
    return spec;
}

void GameRuntimeRecordingBackend::seedLocalPlayerLocked(ports::LivePose const& livePose) {
    refreshLocalSourceLocked();
    auto const& startGame = mPassiveCache.startGameIdentity();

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

    mergePose(mLastValidPose, livePose);
    auto const& pose = mLastValidPose;
    bool const  usablePosition =
        pose.positionValid()
        && isPoseInsideDimensionHeight(pose.x, pose.y, pose.z, dimensionMinHeight, dimensionMaxHeight);
    if (usablePosition) {
        poseX = pose.x;
        poseY = pose.y;
        poseZ = pose.z;
    } else if (!mHandshakeRejected && startGame
               && isPoseInsideDimensionHeight(
                   startGame->x,
                   startGame->y,
                   startGame->z,
                   dimensionMinHeight,
                   dimensionMaxHeight
               )) {
        poseX = startGame->x;
        poseY = startGame->y;
        poseZ = startGame->z;
    } else if (pose.positionValid()) {
        logRejectedSeedPose(mRejectedSeedPoseLogged, "remembered", pose.y);
    } else if (!mHandshakeRejected && startGame) {
        logRejectedSeedPose(mRejectedSeedPoseLogged, "StartGame", startGame->y);
    }
    if (pose.rotationValid()) {
        poseYaw   = pose.yaw;
        posePitch = pose.pitch;
    } else if (!mHandshakeRejected && startGame && std::isfinite(startGame->yaw) && std::isfinite(startGame->pitch)) {
        poseYaw   = startGame->yaw;
        posePitch = startGame->pitch;
    }
    if (pose.fovValid()) poseFov = pose.fov;
    hasInitialPose = usablePosition && pose.rotationValid();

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

    ports::MinimalAddPlayerSpec spec;
    spec.uuid                      = activeTargetUuidLocked();
    spec.name                      = mLocalSourceName.empty() ? "Player" : mLocalSourceName;
    spec.runtimeId                 = core::protocol::kRecordedPlayerRuntimeId;
    spec.uniqueId                  = core::protocol::kRecordedPlayerUniqueId;
    spec.x                         = poseX;
    spec.y                         = poseY - core::camera::kPlayerEyeHeight;
    spec.z                         = poseZ;
    spec.pitch                     = posePitch;
    spec.yaw                       = poseYaw;
    spec.headYaw                   = poseYaw;
    spec.gameType                  = !mHandshakeRejected && startGame ? startGame->gameType : 0;
    mLocalPlayerSpec               = spec;
    mPendingLocalPlayerPoseRefresh = !hasInitialPose;
    mLocalPlayerPayload            = ports::packetCodec().encodeMinimalAddPlayer(spec);
}

void GameRuntimeRecordingBackend::onRecordingStarted(std::filesystem::path const& stagingDir) {
    onRecordingStarted(stagingDir, ports::RecordingSessionIdentity{0, core::protocol::kSyntheticRecordedPlayerUuid});
}

void GameRuntimeRecordingBackend::onRecordingStarted(
    std::filesystem::path const&           stagingDir,
    ports::RecordingSessionIdentity const& session
) {
    (void)stagingDir;
    auto const            liveDimensionId = readLiveDimensionId();
    ports::LivePose const livePose        = mRuntime.readLivePose();
    std::lock_guard       lock(mMutex);
    mActiveSessionIdentity = session;
    if (activeTargetUuidLocked() == std::array<uint8_t, 16>{}) {
        mActiveSessionIdentity.localPlayerTargetUuid = core::protocol::kSyntheticRecordedPlayerUuid;
    }
    syncWorldSessionLocked(mRuntime.worldSessionId());
    mTerrainStats = {};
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

void GameRuntimeRecordingBackend::onRecordingStopped() {
    std::lock_guard lock(mMutex);
    mActiveSessionIdentity = {0, core::protocol::kSyntheticRecordedPlayerUuid};
}

void GameRuntimeRecordingBackend::onRecordingAborted() { onRecordingStopped(); }

void GameRuntimeRecordingBackend::fillSnapshotBundleLocked(ports::RecordingSnapshotBundle& out) {
    PassiveWorldSnapshot passiveSnap = mPassiveCache.collectSnapshot(
        buildLocalPlayerRemapSpecLocked(),
        mLatestSnapshotContext.dimensionId,
        activeTargetUuidLocked()
    );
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
    auto const      livePose = mRuntime.readLivePose();
    std::lock_guard lock(mMutex);
    seedLocalPlayerLocked(livePose);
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
    auto const      livePose = mRuntime.readLivePose();
    std::lock_guard lock(mMutex);
    syncWorldSessionLocked(mRuntime.worldSessionId());
    mergePose(mLastValidPose, livePose);
    auto const& pose = mLastValidPose;
    if (!pose.positionValid() || !pose.rotationValid()) {
        return;
    }

    float const fov                  = pose.fovValid() ? pose.fov : 70.0f;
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
        .onGround      = pose.groundedValid() ? pose.onGround : true,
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
