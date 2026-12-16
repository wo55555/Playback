#include "playback/core/recording/GameRuntimeRecordingBackend.h"

#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/recording/RecordingSnapshotReadiness.h"
#include "playback/packet/PacketLifecycle.h"
#include "playback/ports/PacketCodec.h"
#include "playback/ports/PlatformHost.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <fstream>
#include <iterator>
#include <span>
#include <system_error>
#include <utility>

namespace playback::core::recording {

namespace {

std::optional<int32_t>
reconstructedTerrainDimension(int32_t current, std::optional<int32_t> staged, std::optional<int32_t> parsed) {
    if (!staged) return current;
    if (parsed == staged) return staged;
    if (!parsed || *parsed == current) return current;
    // Only a distinct vanilla dimension reliably identifies stale terrain in a potentially synthetic payload.
    if (*parsed >= 0 && *parsed <= 2) return std::nullopt;
    return current;
}

template <typename T>
void appendMoved(std::vector<T>& dst, std::vector<T>& src) {
    if (src.empty()) return;
    dst.insert(dst.end(), std::make_move_iterator(src.begin()), std::make_move_iterator(src.end()));
    src.clear();
}

void bindPacketSink(ports::INativeCaptureEvents& events, ports::IGameRuntime::InboundPacketObserver observer) {
    if (!observer) {
        events.setSynthesizedPacketSink({});
        return;
    }
    events.setSynthesizedPacketSink(
        [observer = std::move(observer)](uint16_t id, std::string payload, std::optional<uint32_t> mode) {
            observer(ports::ObservedInboundPacket{id, std::move(payload), mode});
        }
    );
}

void bindCaptureSinks(ports::INativeCaptureEvents& events, ports::RecordingCaptureCallbacks callbacks) {
    events.setLocalViewFrameSink(std::move(callbacks.onLocalViewFrame));
    events.setDimensionTransitionSink(std::move(callbacks.onDimensionTransitionPending));
    events.setMemorySoundSink(std::move(callbacks.onMemorySound));
}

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

GameRuntimeRecordingBackend::GameRuntimeRecordingBackend(
    ports::IGameRuntime&        runtime,
    ports::NativeRecordingPorts nativePorts
)
: mRuntime(runtime),
  mNativePorts(nativePorts) {}

ports::NativeRecordingPorts GameRuntimeRecordingBackend::nativePortsSnapshot() const noexcept {
    std::lock_guard lock(mMutex);
    return mNativePorts;
}

void GameRuntimeRecordingBackend::setNativePorts(ports::NativeRecordingPorts nativePorts) {
    ports::IGameRuntime::InboundPacketObserver observer;
    ports::RecordingCaptureCallbacks           callbacks;
    ports::INativeCaptureEvents*               previous;
    {
        std::lock_guard lock(mMutex);
        previous     = mNativePorts.captureEvents;
        mNativePorts = nativePorts;
        observer     = mInboundObserver;
        callbacks    = mCaptureCallbacks;
    }
    if (previous && previous != nativePorts.captureEvents) {
        bindPacketSink(*previous, {});
        bindCaptureSinks(*previous, {});
    }
    if (auto* events = nativePorts.captureEvents) {
        if (observer) bindPacketSink(*events, std::move(observer));
        if (callbacks.onLocalViewFrame || callbacks.onDimensionTransitionPending || callbacks.onMemorySound)
            bindCaptureSinks(*events, std::move(callbacks));
    }
}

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
    auto const native = nativePortsSnapshot();
    auto const rtCaps = mRuntime.capabilities();
    return {
        .packetCapture         = rtCaps.packetCapture,
        .packetCodec           = rtCaps.packetCodec,
        .clientTick            = rtCaps.clientTick,
        .passivePacketCache    = true,
        .requireInWorldToStart = native.worldSnapshot != nullptr,
        .supportsPersistentCrossVersion =
            native.worldSnapshot && native.worldSnapshot->supportsPersistentCrossVersion(),
        .supportsResourcePackEmbed = native.resourcePackSource != nullptr,
        .supportsAsyncExport       = native.worldSnapshot && native.worldSnapshot->supportsAsyncExport(),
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

bool GameRuntimeRecordingBackend::isInWorldForThumbnail() const noexcept {
    auto* world = nativePortsSnapshot().worldSnapshot;
    return world ? world->isInWorldForThumbnail() : isInWorld();
}

std::string GameRuntimeRecordingBackend::currentWorldName() const {
    auto* world = nativePortsSnapshot().worldSnapshot;
    return world ? world->currentWorldName() : std::string{};
}

ports::RecordingViewRotation GameRuntimeRecordingBackend::readLocalViewRotation() const {
    auto* view = nativePortsSnapshot().viewSampler;
    if (view) return view->readLocalViewRotation();
    auto const pose = readLivePose();
    return ports::RecordingViewRotation{pose.pitch, pose.yaw, pose.valid};
}

int GameRuntimeRecordingBackend::localViewSampleRate() const noexcept {
    auto* view = nativePortsSnapshot().viewSampler;
    return view ? view->localViewSampleRate() : 20;
}

ports::RecordingDimensionInfo GameRuntimeRecordingBackend::currentDimension() const {
    auto const dimSnap = mRuntime.dimensionRuntime().readDimensionTransitionSnapshot();
    if (dimSnap.localDimensionId >= 0) {
        return resolveRecordingDimensionInfo(dimSnap.localDimensionId, &dimSnap);
    }
    int32_t trackedDimensionId = 0;
    {
        std::lock_guard lock(mMutex);
        trackedDimensionId = mCurrentDimensionId;
    }
    return resolveRecordingDimensionInfo(trackedDimensionId, nullptr);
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
    ports::INativeCaptureEvents* events;
    {
        std::lock_guard lock(mMutex);
        mInboundObserver = observer;
        events           = mNativePorts.captureEvents;
    }
    mRuntime.setInboundPacketObserver(observer);
    if (events) bindPacketSink(*events, std::move(observer));
}

void GameRuntimeRecordingBackend::setCaptureCallbacks(ports::RecordingCaptureCallbacks callbacks) {
    ports::INativeCaptureEvents* events;
    {
        std::lock_guard lock(mMutex);
        mCaptureCallbacks = callbacks;
        events            = mNativePorts.captureEvents;
    }
    if (events) bindCaptureSinks(*events, std::move(callbacks));
}

void GameRuntimeRecordingBackend::onRecordingPaused(bool paused) {
    if (auto* events = nativePortsSnapshot().captureEvents) events->setCaptureActive(true, paused);
}

void GameRuntimeRecordingBackend::setPacketCaptureEnabled(bool enabled) { mRuntime.setPacketCaptureEnabled(enabled); }

void GameRuntimeRecordingBackend::refreshPassiveCacheNonEmptyLocked() {
    mPassiveCacheNonEmpty.store(!mPassiveCache.empty(), std::memory_order_release);
}

void GameRuntimeRecordingBackend::onWorldSessionChanged(uint64_t worldSessionId) {
    {
        std::lock_guard lock(mMutex);
        syncWorldSessionLocked(worldSessionId);
    }
    if (auto* state = nativePortsSnapshot().snapshotState) state->onWorldSessionChanged(worldSessionId);
}

void GameRuntimeRecordingBackend::syncWorldSessionLocked(uint64_t sessionId) {
    mPassiveCache.onWorldSessionChanged(sessionId);
    if (mLocalSourceWorldSessionId && mLocalSourceWorldSessionId != sessionId) {
        resetLocalSourceLocked();
        mDeferredSensitivePackets.dropAllUnresolved();
        mStagedSensitivePackets.dropAllUnresolved();
        mReconstructedTerrain.clear();
        mStagedDimensionId.reset();
        mStagedPassiveChunks.clear();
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
    bool const isChunk =
        packetId == core::protocol::PacketIds::FullChunkData || packetId == core::protocol::PacketIds::SubChunkPacket;
    if (mNativePorts.worldSnapshot && isChunk) return;
    if (!isPassiveCachePacket(packetId, semantics)) {
        return;
    }

    if (semantics.startsConfigurationEpoch || packetId == core::protocol::PacketIds::StartGame)
        resetLocalSourceLocked();
    auto const before = mPassiveCache.terrainStats();
    mPassiveCache.observePacket(packetId, std::move(payload), serializationMode);
    // Only count this observation: active packets share the cache and configuration epochs can reset it.
    if (isChunk) {
        auto const after                       = mPassiveCache.terrainStats();
        mTerrainStats.filteredSubChunkPackets += after.filteredSubChunkPackets - before.filteredSubChunkPackets;
        mTerrainStats.droppedSubChunkEntries  += after.droppedSubChunkEntries - before.droppedSubChunkEntries;
        mTerrainStats.degradedBlobTerrainPackets +=
            after.degradedBlobTerrainPackets - before.degradedBlobTerrainPackets;
        mTerrainStats.degradedInvalidTerrainPackets +=
            after.degradedInvalidTerrainPackets - before.degradedInvalidTerrainPackets;
        mTerrainStats.degradedUnparsedTerrainPackets +=
            after.degradedUnparsedTerrainPackets - before.degradedUnparsedTerrainPackets;
        mTerrainStats.deferredTerrainReconstructions +=
            after.deferredTerrainReconstructions - before.deferredTerrainReconstructions;
        mTerrainStats.reconstructedTerrainPackets +=
            after.reconstructedTerrainPackets - before.reconstructedTerrainPackets;
    }
    refreshPassiveCacheNonEmptyLocked();
}

TerrainFilterStats GameRuntimeRecordingBackend::terrainStats() const noexcept {
    std::lock_guard lock(mMutex);
    return mTerrainStats;
}

SensitivePacketStats GameRuntimeRecordingBackend::sensitivePacketStats() const noexcept {
    std::lock_guard lock(mMutex);
    auto            stats         = mDeferredSensitivePackets.stats();
    auto const      staged        = mStagedSensitivePackets.stats();
    stats.deferredCount          += staged.deferredCount;
    stats.flushedRemappedCount   += staged.flushedRemappedCount;
    stats.flushedRemoteCount     += staged.flushedRemoteCount;
    stats.droppedOverflowCount   += staged.droppedOverflowCount;
    stats.droppedUnresolvedCount += staged.droppedUnresolvedCount;
    stats.droppedFailedCount     += staged.droppedFailedCount;
    stats.droppedUnresolvedCount += mSnapshotDroppedUnresolved;
    stats.droppedFailedCount     += mSnapshotDroppedFailed;
    return stats;
}

bool GameRuntimeRecordingBackend::filterObservedPacket(
    uint16_t                packetId,
    std::string&            payload,
    std::optional<uint32_t> serializationMode
) {
    std::unique_lock lock(mMutex);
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

    auto const native = mNativePorts;
    if (native.snapshotState) {
        lock.unlock();
        native.snapshotState->markColumnsDirtyFromPacket(packetId, payload);
        lock.lock();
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
            if (native.terrainCapture) {
                // An observed wire packet can identify the destination before staging begins.
                auto const parsed = extractPacketDimension(packetId, payload);
                auto const dim    = !mStagedDimensionId && parsed && *parsed >= 0 && *parsed <= 2
                                      ? parsed
                                      : reconstructedTerrainDimension(mCurrentDimensionId, mStagedDimensionId, parsed);
                if (!dim) return false;
                auto const stagedDim = mStagedDimensionId == dim ? mStagedDimensionId : std::nullopt;
                lock.unlock();
                auto res = native.terrainCapture->handleBlobDependentTerrainPacket(packetId, payload, stagedDim);
                lock.lock();
                if (res.disposition == ports::TerrainCaptureDisposition::DeferredForReconstruction) {
                    ++mTerrainStats.deferredTerrainReconstructions;
                    return false;
                }
                if (res.disposition == ports::TerrainCaptureDisposition::ReconstructedImmediate) {
                    mTerrainStats.reconstructedTerrainPackets += std::max<std::size_t>(1u, res.packets.size());
                    auto& terrain                              = mReconstructedTerrain[*dim];
                    appendMoved(terrain.packets, res.packets);
                    appendMoved(terrain.persistentChunks, res.persistentChunks);
                    return false;
                }
            }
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
    bool const cacheChunk          = isChunk && !native.worldSnapshot;
    bool const isStagedTargetChunk = cacheChunk && mStagedDimensionId.has_value() && ([&]() {
                                         auto const pktDim = extractPacketDimension(packetId, payload);
                                         return !pktDim.has_value() || *pktDim == *mStagedDimensionId;
                                     })();
    if (isStagedTargetChunk) {
        if (mStagedPassiveChunks.size() < kMaxStagedPassiveChunks) {
            mStagedPassiveChunks.push_back({packetId, payload});
        }
    } else if (cacheChunk || (!isChunk && (isConfig || isSnapshotGame))) {
        mPassiveCache.observePacket(packetId, payload, serializationMode);
        refreshPassiveCacheNonEmptyLocked();
    }

    if (isConfig) {
        if (semantics.startsConfigurationEpoch || packetId == core::protocol::PacketIds::StartGame) {
            refreshLocalSourceLocked();
        }
        return false;
    }

    auto const             spec      = buildLocalPlayerRemapSpecLocked();
    std::optional<int32_t> stagedDim = mStagedDimensionId;
    if (stagedDim) {
        if (auto const packetDim = extractPacketDimension(packetId, payload); packetDim && *packetDim != *stagedDim) {
            stagedDim.reset();
        }
    }
    auto& queue = stagedDim ? mStagedSensitivePackets : mDeferredSensitivePackets;
    switch (queue.processIncoming(packetId, payload, serializationMode, spec, ports::packetCodec(), stagedDim)) {
    case SensitivePacketDecision::PassThrough:
    case SensitivePacketDecision::Remapped:
        if (native.entitySampler) {
            auto const currentDim = mCurrentDimensionId;
            lock.unlock();
            native.entitySampler->observePacketForPersistentUpdates(packetId, payload, currentDim, spec, stagedDim);
        }
        return true;
    case SensitivePacketDecision::Deferred:
        return false;
    case SensitivePacketDecision::Drop:
        ports::platformHost().log(
            ports::LogLevel::Warn,
            "Dropping packet during recording because local player remap failed or deferred queue overflowed"
        );
        return false;
    }
    return false;
}

void GameRuntimeRecordingBackend::clearPassiveCache() {
    std::lock_guard lock(mMutex);
    mPassiveCache.clear();
    mStagedPassiveChunks.clear();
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
        if (sessionId != 0 && sessionId != mThumbnailSessionId) return;
        mThumbnailSessionId = 0;
        provider            = mThumbnailProvider;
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

GameRuntimeRecordingBackend::BuiltSnapshotSeed GameRuntimeRecordingBackend::buildSnapshotSeedLocked(
    int32_t                                   dimensionId,
    ports::DimensionTransitionSnapshot const* runtimeDim,
    ports::LivePose const&                    pose
) {
    refreshLocalSourceLocked();
    auto const& startGame = mPassiveCache.startGameIdentity();

    bool  hasInitialPose = false;
    float poseX          = 0.0f;
    float poseY          = 72.0f;
    float poseZ          = 0.0f;
    float poseYaw        = 0.0f;
    float posePitch      = 0.0f;
    float poseFov        = 70.0f;

    auto const    dimInfo            = resolveRecordingDimensionInfo(dimensionId, runtimeDim);
    int32_t const dimensionMinHeight = dimInfo.minHeight;
    int32_t const dimensionMaxHeight = dimInfo.maxHeight;

    bool const usablePosition =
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

    BuiltSnapshotSeed result;
    result.context.dimensionId            = dimInfo.dimensionId;
    result.context.dimensionMinHeight     = dimInfo.minHeight;
    result.context.dimensionMaxHeight     = dimInfo.maxHeight;
    result.context.dimensionName          = dimInfo.name;
    result.context.degradedDimensionRange = dimInfo.degradedDimensionRange;
    result.context.x                      = poseX;
    result.context.y                      = poseY;
    result.context.z                      = poseZ;
    result.context.yaw                    = poseYaw;
    result.context.pitch                  = posePitch;
    result.context.fov                    = poseFov;
    result.context.hasView                = hasInitialPose;
    result.context.viewX                  = poseX;
    result.context.viewY                  = poseY;
    result.context.viewZ                  = poseZ;
    result.context.viewYaw                = poseYaw;
    result.context.viewPitch              = posePitch;

    ports::MinimalAddPlayerSpec spec;
    spec.uuid                            = activeTargetUuidLocked();
    spec.name                            = mLocalSourceName.empty() ? "Player" : mLocalSourceName;
    spec.runtimeId                       = core::protocol::kRecordedPlayerRuntimeId;
    spec.uniqueId                        = core::protocol::kRecordedPlayerUniqueId;
    spec.x                               = poseX;
    spec.y                               = poseY - core::camera::kPlayerEyeHeight;
    spec.z                               = poseZ;
    spec.pitch                           = posePitch;
    spec.yaw                             = poseYaw;
    spec.headYaw                         = poseYaw;
    spec.gameType                        = !mHandshakeRejected && startGame ? startGame->gameType : 0;
    result.localPlayerSpec               = spec;
    result.pendingLocalPlayerPoseRefresh = !hasInitialPose;
    result.localPlayerPayload            = ports::packetCodec().encodeMinimalAddPlayer(spec);
    return result;
}

void GameRuntimeRecordingBackend::seedLocalPlayerLocked(
    ports::LivePose const&                    livePose,
    ports::DimensionTransitionSnapshot const* runtimeDim
) {
    mergePose(mLastValidPose, livePose);
    auto seed                      = buildSnapshotSeedLocked(mCurrentDimensionId, runtimeDim, mLastValidPose);
    mLatestSnapshotContext         = std::move(seed.context);
    mLocalPlayerSpec               = seed.localPlayerSpec;
    mPendingLocalPlayerPoseRefresh = seed.pendingLocalPlayerPoseRefresh;
    mLocalPlayerPayload            = std::move(seed.localPlayerPayload);
}

void GameRuntimeRecordingBackend::onRecordingStarted(std::filesystem::path const& stagingDir) {
    onRecordingStarted(stagingDir, ports::RecordingSessionIdentity{0, core::protocol::kSyntheticRecordedPlayerUuid});
}

void GameRuntimeRecordingBackend::onRecordingStarted(
    std::filesystem::path const&           stagingDir,
    ports::RecordingSessionIdentity const& session
) {
    auto const            dimSnap  = mRuntime.dimensionRuntime().readDimensionTransitionSnapshot();
    ports::LivePose const livePose = mRuntime.readLivePose();
    std::unique_lock      lock(mMutex);
    auto const            native = mNativePorts;
    mPassiveCache.clearSyntheticConfigurationPackets();
    mReconstructedTerrain.clear();
    mRecordingFinished     = false;
    mActiveSessionIdentity = session;
    if (activeTargetUuidLocked() == std::array<uint8_t, 16>{}) {
        mActiveSessionIdentity.localPlayerTargetUuid = core::protocol::kSyntheticRecordedPlayerUuid;
    }
    syncWorldSessionLocked(mRuntime.worldSessionId());
    mTerrainStats = {};
    mDeferredSensitivePackets.clearAndResetStats();
    mStagedSensitivePackets.clearAndResetStats();
    mSnapshotDroppedUnresolved = 0;
    mSnapshotDroppedFailed     = 0;
    mStagedDimensionId.reset();
    mStagedPassiveChunks.clear();
    if (dimSnap.localDimensionId >= 0) {
        mCurrentDimensionId = dimSnap.localDimensionId;
    }
    mPassiveCache.setCurrentDimension(mCurrentDimensionId);
    seedLocalPlayerLocked(livePose, dimSnap.localDimensionId == mCurrentDimensionId ? &dimSnap : nullptr);
    mEntityMovements.clear();
    mTicksSinceLastRecordedMove = 0;
    mHasEmittedCameraInChunk    = false;
    mLastEmittedCamera          = {};
    lock.unlock();
    if (native.worldSnapshot) native.worldSnapshot->onRecordingStarted(session);
    if (native.entitySampler) native.entitySampler->onRecordingStarted(session);
    if (native.viewSampler) native.viewSampler->resetCameraSampleCache();
    if (native.terrainCapture) native.terrainCapture->clear();
    if (native.resourcePackSource) native.resourcePackSource->onRecordingStarted(stagingDir);
    if (native.captureEvents) native.captureEvents->setCaptureActive(true, false);
}

void GameRuntimeRecordingBackend::onRecordingStopped() { finishRecording(false); }

void GameRuntimeRecordingBackend::onRecordingAborted() { finishRecording(true); }

void GameRuntimeRecordingBackend::onRecordingFailed(std::string_view /*reason*/) {
    // RecordingEngine already logged the reason and will follow up with onRecordingAborted().
    uint64_t sessionId;
    {
        std::lock_guard lock(mMutex);
        if (mRecordingFinished) return;
        sessionId = mActiveSessionIdentity.sessionId ? mActiveSessionIdentity.sessionId : mThumbnailSessionId;
    }
    if (sessionId) cancelThumbnailCapture(sessionId);
    discardRotationSnapshot();
    finishRecording(true);
}

void GameRuntimeRecordingBackend::finishRecording(bool aborted) {
    ports::NativeRecordingPorts native;
    std::size_t                 dropped = 0;
    {
        std::lock_guard lock(mMutex);
        if (mRecordingFinished) return;
        mRecordingFinished = true;
        native             = mNativePorts;
        mReconstructedTerrain.clear();
        dropped = mDeferredSensitivePackets.dropAllUnresolved() + mStagedSensitivePackets.dropAllUnresolved();
        mStagedDimensionId.reset();
        mStagedPassiveChunks.clear();
        mActiveSessionIdentity = {0, core::protocol::kSyntheticRecordedPlayerUuid};
    }
    if (dropped > 0) {
        ports::logWarn("Dropped {} unresolved sensitive packet(s) when recording stopped", dropped);
    }
    if (native.captureEvents) native.captureEvents->setCaptureActive(false, false);
    if (native.worldSnapshot) {
        if (aborted) native.worldSnapshot->onRecordingAborted();
        else native.worldSnapshot->onRecordingStopped();
    }
    if (aborted && native.snapshotState) native.snapshotState->invalidateSnapshotCache();
    if (native.entitySampler) native.entitySampler->onRecordingStopped();
    if (native.terrainCapture) native.terrainCapture->clear();
    if (aborted && native.resourcePackSource) native.resourcePackSource->onRecordingAborted();
}

void GameRuntimeRecordingBackend::onPendingRecordingDiscarded() {
    if (auto* packs = nativePortsSnapshot().resourcePackSource) packs->onPendingRecordingDiscarded();
    else onRecordingAborted();
}

void GameRuntimeRecordingBackend::onSnapshotConfigurationPackets(
    std::vector<core::format::SerializedPacket> const& packets
) {
    if (auto* packs = nativePortsSnapshot().resourcePackSource) packs->onSnapshotConfigurationPackets(packets);
}

ports::RecordingPackExportJob GameRuntimeRecordingBackend::takePackExportJob() {
    auto* packs = nativePortsSnapshot().resourcePackSource;
    return packs ? packs->takePackExportJob() : ports::RecordingPackExportJob{};
}

void GameRuntimeRecordingBackend::releaseWorkerPool() {
    if (auto* world = nativePortsSnapshot().worldSnapshot) world->releaseWorkerPool();
}

void GameRuntimeRecordingBackend::fillSnapshotBundleLocked(
    ports::RecordingSnapshotBundle&              out,
    core::format::PlaybackSnapshotContext const& context,
    std::string const&                           localPlayerPayload,
    std::optional<ports::LivePose> const&        sampledPose
) {
    PassiveWorldSnapshot passiveSnap =
        mPassiveCache.collectSnapshot(buildLocalPlayerRemapSpecLocked(), context.dimensionId, activeTargetUuidLocked());
    mSnapshotDroppedUnresolved += passiveSnap.droppedUnresolvedSnapshotPackets;
    mSnapshotDroppedFailed     += passiveSnap.droppedFailedSnapshotPackets;
    out                         = ports::RecordingSnapshotBundle{};
    out.context                 = context;
    out.configurationPackets    = std::move(passiveSnap.configurationPackets);
    out.levelChunkPackets       = std::move(passiveSnap.chunkPackets);
    out.entityPackets           = std::move(passiveSnap.snapshotGamePackets);
    out.localPlayerPayload      = localPlayerPayload;
    out.dimensionId             = context.dimensionId;
    out.degradedDimensionRange  = context.degradedDimensionRange;
    out.sampledPose             = sampledPose;
}

ports::NativeSnapshotRequest GameRuntimeRecordingBackend::makeNativeSnapshotRequest(
    ports::INativeWorldSnapshotSource& source,
    int32_t                            dimensionId,
    bool                               finishNow,
    bool                               pendingDimensionSnapshot
) {
    ports::NativeSnapshotRequest request;
    request.finishNow                = finishNow;
    request.pendingDimensionSnapshot = pendingDimensionSnapshot;
    request.dimensionId              = dimensionId;
    std::unique_lock lock(mMutex);
    auto             collectConfiguration = [&] {
        request.remapSpec = buildLocalPlayerRemapSpecLocked();
        request.session   = mActiveSessionIdentity;
        request.configurationPackets =
            mPassiveCache.collectSnapshot(request.remapSpec, dimensionId, activeTargetUuidLocked())
                .configurationPackets;
    };
    auto hasRegistry = [&] {
        return std::any_of(request.configurationPackets.begin(), request.configurationPackets.end(), [](auto const& p) {
            return p.packetId == core::protocol::PacketIds::ItemRegistryPacket;
        });
    };
    collectConfiguration();
    if (!hasRegistry()) {
        lock.unlock();
        auto registry = source.synthesizeItemRegistryPacket();
        if (registry) {
            lock.lock();
            // A real registry may have arrived while the native source was sampling.
            collectConfiguration();
            if (!hasRegistry()) {
                mPassiveCache.observeSyntheticConfigurationPacket(registry->packetId, std::move(registry->payload));
                refreshPassiveCacheNonEmptyLocked();
                collectConfiguration();
            }
        }
    }
    return request;
}

void GameRuntimeRecordingBackend::acceptNativeSnapshot(
    ports::NativeSnapshotRequest&   request,
    ports::RecordingSnapshotBundle& out
) {
    if (out.configurationPackets.empty()) out.configurationPackets = std::move(request.configurationPackets);
    if (!out.sampledPose) out.sampledPose = readLivePose();
    std::lock_guard lock(mMutex);
    mCurrentDimensionId = out.dimensionId;
    mPassiveCache.setCurrentDimension(mCurrentDimensionId);
    mergePose(mLastValidPose, *out.sampledPose);
    mLatestSnapshotContext = out.context;
}

ports::RecordingSnapshotStatus GameRuntimeRecordingBackend::stepInitialSnapshot(
    ports::RecordingSnapshotBundle& out,
    bool                            finishNow,
    bool                            pendingDimensionSnapshot,
    std::string*                    error
) {
    bool const inWorld   = isInWorld();
    auto const dimSnap   = mRuntime.dimensionRuntime().readDimensionTransitionSnapshot();
    auto const readiness = evaluateSnapshotReadiness(inWorld, dimSnap, pendingDimensionSnapshot);
    if (readiness.status != ports::RecordingSnapshotStatus::Ready) {
        if (error) {
            *error = readiness.reason;
        }
        return readiness.status;
    }

    if (auto* world = nativePortsSnapshot().worldSnapshot) {
        auto request = makeNativeSnapshotRequest(*world, dimSnap.localDimensionId, finishNow, pendingDimensionSnapshot);
        auto const status = world->stepInitialSnapshot(request, out, error);
        if (status == ports::RecordingSnapshotStatus::Ready) acceptNativeSnapshot(request, out);
        return status;
    }
    ports::LivePose const livePose = mRuntime.readLivePose();
    std::lock_guard       lock(mMutex);
    syncWorldSessionLocked(mRuntime.worldSessionId());
    mCurrentDimensionId = dimSnap.localDimensionId;
    mPassiveCache.setCurrentDimension(mCurrentDimensionId);
    seedLocalPlayerLocked(livePose, &dimSnap);
    mEntityMovements.clear();
    mTicksSinceLastRecordedMove = 0;
    mHasEmittedCameraInChunk    = false;
    mLastEmittedCamera          = {};
    fillSnapshotBundleLocked(out, mLatestSnapshotContext, mLocalPlayerPayload, mLastValidPose);
    return ports::RecordingSnapshotStatus::Ready;
}

bool GameRuntimeRecordingBackend::beginRotationSnapshot(std::string* error) {
    auto* world = nativePortsSnapshot().worldSnapshot;
    if (!world) return true;
    auto const dimSnap   = mRuntime.dimensionRuntime().readDimensionTransitionSnapshot();
    auto const readiness = evaluateSnapshotReadiness(isInWorld(), dimSnap, false);
    if (readiness.status != ports::RecordingSnapshotStatus::Ready) {
        if (error) *error = readiness.reason;
        return false;
    }
    auto request = makeNativeSnapshotRequest(*world, dimSnap.localDimensionId, false, false);
    return world->beginRotationSnapshot(request, error);
}

void GameRuntimeRecordingBackend::discardRotationSnapshot() {
    if (auto* world = nativePortsSnapshot().worldSnapshot) world->discardRotationSnapshot();
}

ports::RecordingSnapshotStatus GameRuntimeRecordingBackend::stepRotationSnapshot(
    ports::RecordingSnapshotBundle& out,
    bool                            finalPass,
    std::string*                    error
) {
    bool const inWorld   = isInWorld();
    auto const dimSnap   = mRuntime.dimensionRuntime().readDimensionTransitionSnapshot();
    auto const readiness = evaluateSnapshotReadiness(inWorld, dimSnap, false);
    if (readiness.status != ports::RecordingSnapshotStatus::Ready) {
        if (error) {
            *error = readiness.reason;
        }
        return readiness.status;
    }

    if (auto* world = nativePortsSnapshot().worldSnapshot) {
        auto       request = makeNativeSnapshotRequest(*world, dimSnap.localDimensionId, finalPass, false);
        auto const status  = world->stepRotationSnapshot(request, out, finalPass, error);
        if (status == ports::RecordingSnapshotStatus::Ready) acceptNativeSnapshot(request, out);
        return status;
    }
    ports::LivePose const livePose = mRuntime.readLivePose();
    std::lock_guard       lock(mMutex);
    syncWorldSessionLocked(mRuntime.worldSessionId());
    ports::LivePose effectivePose = mLastValidPose;
    mergePose(effectivePose, livePose);
    auto const seed = buildSnapshotSeedLocked(dimSnap.localDimensionId, &dimSnap, effectivePose);
    fillSnapshotBundleLocked(out, seed.context, seed.localPlayerPayload, effectivePose);
    return ports::RecordingSnapshotStatus::Ready;
}

bool GameRuntimeRecordingBackend::isDimensionLoading() const {
    auto const dimSnap = mRuntime.dimensionRuntime().readDimensionTransitionSnapshot();
    return dimSnap.loadingScreenVisible || dimSnap.waitingForAck;
}

std::optional<int32_t>
GameRuntimeRecordingBackend::extractPacketDimension(uint16_t packetId, std::string_view payload) const {
    if (packetId == core::protocol::PacketIds::ChangeDimension || packetId == core::protocol::PacketIds::FullChunkData
        || packetId == core::protocol::PacketIds::SubChunkPacket) {
        return ports::packetCodec().extractPacketDimension(packetId, payload);
    }
    return std::nullopt;
}

void GameRuntimeRecordingBackend::beginDimensionTransitionStaging(int32_t targetDimensionId) {
    std::unique_lock lock(mMutex);
    auto const       native   = mNativePorts;
    auto const       previous = mStagedDimensionId;
    if (previous == targetDimensionId) return;
    bool const superseded = previous && *previous != targetDimensionId;
    if (superseded) {
        mStagedSensitivePackets.dropAllUnresolved();
        mReconstructedTerrain.erase(*previous);
        mStagedPassiveChunks.clear();
    }
    mStagedDimensionId = targetDimensionId;
    lock.unlock();
    if (superseded && native.entitySampler) native.entitySampler->discardStagedPersistentUpdates(previous);
    if (native.terrainCapture) native.terrainCapture->beginDimensionTransitionStaging(targetDimensionId);
}

void GameRuntimeRecordingBackend::abortDimensionTransitionStaging() {
    std::unique_lock lock(mMutex);
    auto const       native = mNativePorts;
    mStagedSensitivePackets.dropAllUnresolved();
    if (mStagedDimensionId) mReconstructedTerrain.erase(*mStagedDimensionId);
    mStagedDimensionId.reset();
    mStagedPassiveChunks.clear();
    lock.unlock();
    if (native.terrainCapture) native.terrainCapture->abortDimensionTransitionStaging();
    if (native.entitySampler) native.entitySampler->discardStagedPersistentUpdates(std::nullopt);
}

void GameRuntimeRecordingBackend::partitionDimensionTransition(
    int32_t oldDimensionId,
    int32_t newDimensionId,
    bool    keepOldPackets
) {
    {
        std::lock_guard lock(mMutex);
        mCurrentDimensionId = oldDimensionId;
    }
    beginDimensionTransitionStaging(newDimensionId);
    // Completed columns can predate the transition signal. Drain them before the old segment closes.
    drainNativeTerrain();
    std::unique_lock lock(mMutex);
    std::erase_if(mReconstructedTerrain, [&](auto const& entry) {
        return entry.first != newDimensionId && (!keepOldPackets || entry.first != oldDimensionId);
    });
    if (keepOldPackets) return;
    mDeferredSensitivePackets.dropAllUnresolved();
    auto* entities = mNativePorts.entitySampler;
    lock.unlock();
    if (entities) {
        ports::RecordingTickDelta discarded;
        entities->drainPersistentUpdates(discarded);
    }
}

void GameRuntimeRecordingBackend::commitDimensionTransition(int32_t newDimensionId) {
    auto const dimSnap = mRuntime.dimensionRuntime().readDimensionTransitionSnapshot();
    auto const dimInfo =
        resolveRecordingDimensionInfo(newDimensionId, dimSnap.localDimensionId == newDimensionId ? &dimSnap : nullptr);
    std::unique_lock lock(mMutex);
    auto const       native = mNativePorts;
    // Unresolved origin packets must never be remapped against the destination snapshot.
    mDeferredSensitivePackets.dropAllUnresolved();
    std::swap(mDeferredSensitivePackets, mStagedSensitivePackets);
    mDeferredSensitivePackets.promoteStagedDimension(newDimensionId);
    std::erase_if(mReconstructedTerrain, [=](auto const& entry) { return entry.first != newDimensionId; });
    mCurrentDimensionId = newDimensionId;
    mPassiveCache.setCurrentDimension(newDimensionId);
    if (mStagedDimensionId && *mStagedDimensionId == newDimensionId) {
        for (auto& pkt : mStagedPassiveChunks) {
            mPassiveCache.observePacket(pkt.packetId, std::move(pkt.payload));
        }
        refreshPassiveCacheNonEmptyLocked();
    }
    mStagedPassiveChunks.clear();
    mStagedDimensionId.reset();
    mLatestSnapshotContext.dimensionId            = dimInfo.dimensionId;
    mLatestSnapshotContext.dimensionMinHeight     = dimInfo.minHeight;
    mLatestSnapshotContext.dimensionMaxHeight     = dimInfo.maxHeight;
    mLatestSnapshotContext.dimensionName          = dimInfo.name;
    mLatestSnapshotContext.degradedDimensionRange = dimInfo.degradedDimensionRange;
    lock.unlock();
    if (native.terrainCapture) native.terrainCapture->commitDimensionTransition(newDimensionId);
    if (native.entitySampler) native.entitySampler->promoteStagedPersistentUpdates(newDimensionId);
}

void GameRuntimeRecordingBackend::onDimensionChanged(int32_t oldDimensionId, int32_t newDimensionId) {
    auto const dimSnap = mRuntime.dimensionRuntime().readDimensionTransitionSnapshot();
    auto const dimInfo =
        resolveRecordingDimensionInfo(newDimensionId, dimSnap.localDimensionId == newDimensionId ? &dimSnap : nullptr);
    std::unique_lock lock(mMutex);
    auto const       native = mNativePorts;
    mCurrentDimensionId     = newDimensionId;
    mPassiveCache.setCurrentDimension(newDimensionId);
    mLatestSnapshotContext.dimensionId            = dimInfo.dimensionId;
    mLatestSnapshotContext.dimensionMinHeight     = dimInfo.minHeight;
    mLatestSnapshotContext.dimensionMaxHeight     = dimInfo.maxHeight;
    mLatestSnapshotContext.dimensionName          = dimInfo.name;
    mLatestSnapshotContext.degradedDimensionRange = dimInfo.degradedDimensionRange;
    if (oldDimensionId != newDimensionId) {
        mLastValidPose          = {};
        mRejectedSeedPoseLogged = false;
    }
    lock.unlock();
    if (native.snapshotState) native.snapshotState->onDimensionChanged(oldDimensionId, newDimensionId);
}

void GameRuntimeRecordingBackend::drainNativeTerrain() {
    auto* terrain = nativePortsSnapshot().terrainCapture;
    if (!terrain) return;
    ports::TerrainCaptureResult ready{};
    terrain->drainReconstructedTerrain(ready.packets, ready.persistentChunks);
    if (ready.packets.empty() && ready.persistentChunks.empty()) return;
    std::lock_guard lock(mMutex);
    mTerrainStats.reconstructedTerrainPackets += ready.packets.size();
    for (auto& packet : ready.packets) {
        auto const parsed = mStagedDimensionId ? extractPacketDimension(packet.packetId, packet.payload) : std::nullopt;
        auto const dim    = reconstructedTerrainDimension(mCurrentDimensionId, mStagedDimensionId, parsed);
        if (dim) mReconstructedTerrain[*dim].packets.push_back(std::move(packet));
    }
    for (auto& chunk : ready.persistentChunks) {
        auto dim = mCurrentDimensionId;
        // Read only the column header; decoding all subchunks would copy the entire terrain payload.
        format::ByteBuffer header(chunk);
        auto const         version = header.getVarInt();
        if (version && version.value() == format::PersistentChunkColumn::FormatVersion && header.getVarInt()
            && header.getVarInt()) {
            if (auto id = header.getVarInt()) dim = id.value();
        }
        if (dim == mCurrentDimensionId || dim == mStagedDimensionId)
            mReconstructedTerrain[dim].persistentChunks.push_back(std::move(chunk));
    }
}

void GameRuntimeRecordingBackend::flushDeferredTerrainBeforeTick(
    std::vector<core::format::SerializedPacket>& packets,
    std::vector<std::string>&                    persistentChunks
) {
    drainNativeTerrain();
    std::lock_guard lock(mMutex);
    syncWorldSessionLocked(mRuntime.worldSessionId());
    if (auto it = mReconstructedTerrain.find(mCurrentDimensionId); it != mReconstructedTerrain.end()) {
        appendMoved(packets, it->second.packets);
        appendMoved(persistentChunks, it->second.persistentChunks);
        mReconstructedTerrain.erase(it);
    }
    std::erase_if(mReconstructedTerrain, [this](auto const& entry) { return entry.first != mStagedDimensionId; });
    auto const spec = buildLocalPlayerRemapSpecLocked();
    mDeferredSensitivePackets.drainResolved(spec, ports::packetCodec(), packets);
}

void GameRuntimeRecordingBackend::collectPendingPacketsDelta(ports::RecordingTickDelta& out) {
    flushDeferredTerrainBeforeTick(out.packets, out.persistentChunks);
    if (auto* entities = nativePortsSnapshot().entitySampler) entities->drainPersistentUpdates(out);
}

void GameRuntimeRecordingBackend::collectTickStateDelta(ports::RecordingTickDelta& out) {
    collectTickStateDelta(out, nullptr);
}

void GameRuntimeRecordingBackend::collectTickStateDelta(
    ports::RecordingTickDelta& out,
    ports::LivePose const*     pinnedPose
) {
    auto const native = nativePortsSnapshot();
    if (native.entitySampler) {
        ports::LocalPlayerRemapSpec spec;
        {
            std::lock_guard lock(mMutex);
            spec = buildLocalPlayerRemapSpecLocked();
        }
        native.entitySampler->drainPersistentUpdates(out);
        native.entitySampler->collectLiveEntityDelta(out, pinnedPose, spec);
    }
    if (native.viewSampler && !out.cameraSample) out.cameraSample = native.viewSampler->captureCameraSample(pinnedPose);
    if (native.entitySampler && (native.viewSampler || out.cameraSample)) return;

    ports::LivePose const livePose = pinnedPose != nullptr ? *pinnedPose : mRuntime.readLivePose();
    std::lock_guard       lock(mMutex);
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

    if (!native.entitySampler) collectPassiveMovementLocked(out, pose);
    if (native.viewSampler) return;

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

void GameRuntimeRecordingBackend::collectPassiveMovementLocked(
    ports::RecordingTickDelta& out,
    ports::LivePose const&     pose
) {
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
}

void GameRuntimeRecordingBackend::clearTickStateCaches() {
    std::unique_lock lock(mMutex);
    auto const       native = mNativePorts;
    mEntityMovements.clear();
    mTicksSinceLastRecordedMove = 0;
    mHasEmittedCameraInChunk    = false;
    mLastEmittedCamera          = {};
    lock.unlock();
    if (native.entitySampler) native.entitySampler->clearTickStateCaches();
    if (native.viewSampler) native.viewSampler->resetCameraSampleCache();
}

void GameRuntimeRecordingBackend::onChunkSnapshotCommitted(ports::RecordingSnapshotBundle const& bundle) {
    std::unique_lock lock(mMutex);
    auto const       native        = mNativePorts;
    mLatestSnapshotContext         = bundle.context;
    mPendingLocalPlayerPoseRefresh = !bundle.context.hasView;
    mEntityMovements.clear();
    mTicksSinceLastRecordedMove = 0;
    mHasEmittedCameraInChunk    = false;
    mLastEmittedCamera          = {};
    if (bundle.sampledPose && bundle.sampledPose->positionValid() && bundle.sampledPose->rotationValid()) {
        auto const& pose = *bundle.sampledPose;
        mLastValidPose   = pose;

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
        (void)mEntityMovements.filterChanged(std::span{&sample, 1});

        float const fov    = bundle.context.fov > 1.0f ? bundle.context.fov : (pose.fovValid() ? pose.fov : 70.0f);
        mLastEmittedCamera = EmittedCameraState{
            .offsetX   = bundle.context.cameraOffsetX,
            .offsetY   = bundle.context.cameraOffsetY,
            .offsetZ   = bundle.context.cameraOffsetZ,
            .fov       = fov,
            .viewX     = bundle.context.hasView ? bundle.context.viewX : pose.x,
            .viewY     = bundle.context.hasView ? bundle.context.viewY : pose.y,
            .viewZ     = bundle.context.hasView ? bundle.context.viewZ : pose.z,
            .viewYaw   = bundle.context.hasView ? bundle.context.viewYaw : pose.yaw,
            .viewPitch = bundle.context.hasView ? bundle.context.viewPitch : pose.pitch,
        };
        mHasEmittedCameraInChunk = true;
    }
    lock.unlock();
    if (native.entitySampler) native.entitySampler->onChunkSnapshotCommitted(bundle);
    if (native.viewSampler) native.viewSampler->resetCameraSampleCache();
}

} // namespace playback::core::recording
