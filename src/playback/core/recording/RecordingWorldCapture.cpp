#include "playback/core/recording/RecordingWorldCapture.h"

#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/game/Render.h"
#include "playback/game/System.h"
#include "playback/game/View.h"
#include "playback/packet/CustomPacketFilter.h"
#include "playback/packet/PacketLifecycle.h"
#include "playback/ports/ImageCodec.h"
#include "playback/ports/PacketCodec.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <iterator>
#include <limits>
#include <span>
#include <system_error>
#include <utility>
#include <variant>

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


// Wire ID of the version-zero registration handshake. It never enters the replay timeline.
constexpr uint64_t kRegistrationPacketId = 0xbf7bd08f9f419cdaull;

void report(game::Context& context, game::Status const& status) {
    if (auto* err = game::errorOf(status); err && err->code != game::ErrorCode::Unavailable)
        game::system::log(context, game::LogLevel::Warn, err->primitive + ": " + err->reason);
}

std::string utf8Path(std::filesystem::path const& path) {
    auto bytes = path.u8string();
    return {reinterpret_cast<char const*>(bytes.data()), bytes.size()};
}

game::UuidBytes uuidBytes(std::array<uint8_t, 16> const& value) {
    game::UuidBytes result;
    std::copy(value.begin(), value.end(), result.bytes);
    return result;
}

game::RecordingSessionInfo sessionInfo(RecordingSessionIdentity const& session) {
    return {session.sessionId, uuidBytes(session.localPlayerTargetUuid)};
}

game::LocalPlayerRemapData remapData(ports::LocalPlayerRemapSpec const& spec) {
    return {
        spec.sourceUniqueId,
        spec.sourceRuntimeId,
        spec.sourceUuid ? std::optional{uuidBytes(*spec.sourceUuid)} : std::nullopt,
        spec.targetUniqueId,
        spec.targetRuntimeId,
        uuidBytes(spec.targetUuid)
    };
}

struct LocalIdentity {
    std::optional<int64_t>                 uniqueId;
    std::optional<uint64_t>                runtimeId;
    std::optional<std::array<uint8_t, 16>> uuid;
};
LocalIdentity localIdentity(game::SessionState const& state) {
    LocalIdentity result;
    if (!state.guard.sessionId || !state.localIdentityTrusted) return result;
    if (state.localActorId) result.uniqueId = state.localActorId;
    if (state.localRuntimeId) result.runtimeId = state.localRuntimeId;
    if (state.localPlayerUuid) result.uuid = std::to_array(state.localPlayerUuid->bytes);
    return result;
}

struct SnapshotReadinessResult {
    RecordingSnapshotStatus status{RecordingSnapshotStatus::Ready};
    std::string             reason;
};

[[nodiscard]] inline RecordingDimensionInfo
resolveRecordingDimensionInfo(int32_t dimensionId, game::SessionState const* runtimeDim = nullptr) {
    if (dimensionId < 0) return {dimensionId, -64, 320, {}, false, true};

    bool const hasRange = runtimeDim && runtimeDim->hasDimensionHeightRange
                       && runtimeDim->dimensionMinHeight < runtimeDim->dimensionMaxHeight;
    RecordingDimensionInfo info;
    switch (dimensionId) {
    case 0:
        info = {0, -64, 320, "Overworld", true};
        break;
    case 1:
        info = {1, 0, 128, "Nether", true};
        break;
    case 2:
        info = {2, 0, 256, "TheEnd", true};
        break;
    default:
        if (!hasRange) return {dimensionId, -64, 320, "unknown:" + std::to_string(dimensionId), true, true};
        info = {dimensionId, 0, 0, "dimension:" + std::to_string(dimensionId), true};
        break;
    }
    if (hasRange) {
        info.minHeight = runtimeDim->dimensionMinHeight;
        info.maxHeight = runtimeDim->dimensionMaxHeight;
    }
    if (runtimeDim && !runtimeDim->dimensionName.empty()) info.name = runtimeDim->dimensionName;
    return info;
}

[[nodiscard]] inline SnapshotReadinessResult
evaluateSnapshotReadiness(game::SessionState const& session, bool pendingDimensionSnapshot) {
    using Status = RecordingSnapshotStatus;
    if (!session.inWorld) return {Status::NotReady, "World is not ready for replay snapshot"};
    if (session.loadingScreenVisible || session.waitingForDimensionAck) {
        return {Status::Pending, "Waiting for dimension transition to complete"};
    }
    auto const waiting = pendingDimensionSnapshot ? Status::Pending : Status::NotReady;
    if (!session.playerAvailable || !session.clientAvailable || !session.readyToRender) {
        return {waiting, "Waiting for local player and renderer readiness"};
    }
    if (session.dimensionId < 0) return {waiting, "Waiting for valid local dimension"};
    return {};
}

template <class To, class From>
To convertPose(From const& p) {
    return {
        p.x,
        p.y,
        p.z,
        p.yaw,
        p.pitch,
        p.fov,
        p.valid,
        p.hasPosition,
        p.hasRotation,
        p.hasFov,
        p.hasGrounded,
        p.onGround
    };
}

template <class To, class From>
To convertContext(From const& c) {
    return {
        c.dimensionId,
        c.dimensionMinHeight,
        c.dimensionMaxHeight,
        c.x,
        c.y,
        c.z,
        c.yaw,
        c.pitch,
        c.cameraOffsetX,
        c.cameraOffsetY,
        c.cameraOffsetZ,
        c.fov,
        c.hasView,
        c.viewX,
        c.viewY,
        c.viewZ,
        c.viewYaw,
        c.viewPitch,
        c.dimensionName,
        c.degradedDimensionRange
    };
}

RecordingCameraSample cameraSample(auto const& c) {
    return {c.offsetX, c.offsetY, c.offsetZ, c.fov, c.hasView, c.viewX, c.viewY, c.viewZ, c.viewYaw, c.viewPitch};
}

void appendPackets(std::vector<format::SerializedPacket>& dst, std::vector<game::SerializedPacketData>& src) {
    dst.reserve(dst.size() + src.size());
    for (auto& packet : src) dst.push_back({packet.packetId, std::move(packet.payload)});
}

std::vector<game::SerializedPacketData> packetData(std::vector<format::SerializedPacket> const& packets) {
    std::vector<game::SerializedPacketData> dst;
    dst.reserve(packets.size());
    for (auto const& packet : packets) dst.push_back({packet.packetId, packet.payload, std::nullopt});
    return dst;
}

bool appendDelta(RecordingTickDelta& out, game::Result<game::RecordingTickDeltaData> result) {
    if (auto const* err = game::errorOf(result)) {
        if (err->code == game::ErrorCode::Unavailable) return false;
        if (out.failure.empty()) out.failure = err->primitive + ": " + err->reason;
        return true;
    }
    auto& delta = std::get<0>(result);
    if (out.failure.empty()) out.failure = std::move(delta.failure);
    appendPackets(out.packets, delta.packets);
    for (auto const& m : delta.entityMoves)
        out.entityMoves.push_back(
            {m.actorUniqueId, m.x, m.y, m.z, m.pitch, m.yaw, m.headYaw, m.bodyYaw, m.onGround, m.isPlayer}
        );
    if (delta.cameraSample) out.cameraSample = cameraSample(*delta.cameraSample);
    appendMoved(out.persistentChunks, delta.persistentChunks);
    if (delta.persistentBlockDimension) out.persistentBlockDimension = delta.persistentBlockDimension;
    for (auto& block : delta.persistentBlockUpdates)
        out.persistentBlockUpdates.push_back({block.x, block.y, block.z, block.layer, std::move(block.blockNbt)});
    for (auto& item : delta.persistentItemUpdates)
        out.persistentItemUpdates.push_back(
            {item.actorUniqueId,
             item.actorRuntimeId,
             static_cast<format::PersistentItemSlotKind>(item.slot),
             item.wasNonEmpty,
             std::move(item.itemNbt)}
        );
    return true;
}

void mergePose(LivePoseSample& dst, LivePoseSample const& src) noexcept {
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

bool conflicts(ports::LocalPlayerRemapSpec const& spec, LocalIdentity const& live) {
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

void logRejectedSeedPose(game::Context& context, bool& logged, char const* source, float y) {
    if (logged) {
        return;
    }
    logged = true;
    game::system::log(
        context,
        game::LogLevel::Warn,
        std::string("Recording seed rejected ") + source + " pose y=" + std::to_string(y)
            + "; outside the dimension height, using the default spawn"
    );
}
} // namespace

RecordingWorldCapture::RecordingWorldCapture(game::Context& context) : mContext(context) {}

void RecordingWorldCapture::setReplayModeProvider(std::function<bool()> fn) {
    std::lock_guard lock(mMutex);
    mReplayModeFn = std::move(fn);
}

RecordingCapabilities RecordingWorldCapture::capabilities() const noexcept {
    auto const caps = game::client::capabilitySnapshot(mContext);
    return {
        .packetCapture                  = caps.packetCapture.available,
        .packetCodec                    = caps.packetCodec.available,
        .clientTick                     = caps.clientTick.available,
        .passivePacketCache             = true,
        .requireInWorldToStart          = caps.worldSnapshot.available,
        .supportsPersistentCrossVersion = caps.worldSnapshot.available && caps.persistentChunks.available,
        .supportsResourcePackEmbed      = caps.packEmbedding.available,
        .supportsAsyncExport            = caps.worldSnapshot.available && caps.asyncExport.available
    };
}
bool RecordingWorldCapture::isReplayMode() const noexcept {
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

bool RecordingWorldCapture::isInWorld() const noexcept {
    auto const state = game::client::sessionState(mContext);
    return state.inWorld || state.inServer;
}
bool RecordingWorldCapture::isInWorldForThumbnail() const noexcept {
    auto const state = game::client::sessionState(mContext);
    return (state.inWorld || state.inServer)
        && (!game::client::capabilitySnapshot(mContext).worldSnapshot.available || state.worldReady);
}
std::string RecordingWorldCapture::currentWorldName() const { return game::client::sessionState(mContext).worldName; }
RecordingViewRotation RecordingWorldCapture::readLocalViewRotation() const {
    auto result = game::view::readLocalViewRotation(mContext, game::client::sessionState(mContext).guard);
    if (auto* rotation = std::get_if<0>(&result)) return {rotation->pitch, rotation->yaw, rotation->valid};
    auto const pose = readLivePose();
    return RecordingViewRotation{pose.pitch, pose.yaw, pose.valid};
}

int RecordingWorldCapture::localViewSampleRate() const noexcept {
    int const rate = game::view::localViewSampleRate(mContext);
    return rate > 0 ? rate : 20;
}
RecordingDimensionInfo RecordingWorldCapture::currentDimension() const {
    auto const dimSnap = game::client::sessionState(mContext);
    if (dimSnap.dimensionId >= 0) {
        return resolveRecordingDimensionInfo(dimSnap.dimensionId, &dimSnap);
    }
    int32_t trackedDimensionId = 0;
    {
        std::lock_guard lock(mMutex);
        trackedDimensionId = mCurrentDimensionId;
    }
    return resolveRecordingDimensionInfo(trackedDimensionId, nullptr);
}

int64_t RecordingWorldCapture::currentLocalPlayerRuntimeId() const {
    std::lock_guard lock(mMutex);
    auto const      state     = game::client::sessionState(mContext);
    auto const      sessionId = state.guard.sessionId;
    auto const      live      = localIdentity(state);
    bool const      verified  = live.uniqueId || live.runtimeId || live.uuid;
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

LivePoseSample RecordingWorldCapture::readLivePose() const {
    auto result = game::view::liveCameraPose(mContext, game::client::sessionState(mContext).guard);
    if (auto* p = std::get_if<0>(&result))
        return {p->position.x, p->position.y, p->position.z, p->yaw, p->pitch, p->fov, p->valid};
    return {};
}
void RecordingWorldCapture::onRecordingPaused(bool paused) {
    report(mContext, game::client::setCapturePaused(mContext, paused));
}
void RecordingWorldCapture::setPacketCaptureEnabled(bool enabled) {
    report(mContext, game::client::setPacketCaptureEnabled(mContext, enabled));
}
void RecordingWorldCapture::refreshPassiveCacheNonEmptyLocked() {
    mPassiveCacheNonEmpty.store(!mPassiveCache.empty(), std::memory_order_release);
}

void RecordingWorldCapture::onWorldSessionChanged(uint64_t worldSessionId) {
    {
        std::lock_guard lock(mMutex);
        syncWorldSessionLocked(worldSessionId);
    }
    report(mContext, game::world::notifyWorldSessionChanged(mContext, worldSessionId));
}

void RecordingWorldCapture::syncWorldSessionLocked(uint64_t sessionId) {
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

void RecordingWorldCapture::onPausedObservedPacket(
    uint16_t                packetId,
    std::string             payload,
    std::optional<uint32_t> serializationMode
) {
    onIdleObservedPacket(packetId, std::move(payload), serializationMode);
}

void RecordingWorldCapture::onIdleObservedPacket(
    uint16_t                packetId,
    std::string             payload,
    std::optional<uint32_t> serializationMode
) {
    std::lock_guard lock(mMutex);
    syncWorldSessionLocked(game::client::sessionState(mContext).guard.sessionId);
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
    if (isChunk && game::client::capabilitySnapshot(mContext).worldSnapshot.available) return;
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

TerrainFilterStats RecordingWorldCapture::terrainStats() const noexcept {
    std::lock_guard lock(mMutex);
    return mTerrainStats;
}

SensitivePacketStats RecordingWorldCapture::sensitivePacketStats() const noexcept {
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

bool RecordingWorldCapture::filterObservedPacket(
    uint16_t                packetId,
    std::string&            payload,
    std::optional<uint32_t> serializationMode
) {
    std::unique_lock lock(mMutex);
    syncWorldSessionLocked(game::client::sessionState(mContext).guard.sessionId);
    if (packetId == core::protocol::PacketIds::CustomRuntimePacket
        && (packet::extractRuntimePacketId(payload) == kRegistrationPacketId
            || packet::isIgnoredCustomPacket(payload))) {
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

    lock.unlock();
    (void)game::world::markSnapshotColumnsDirty(mContext, packetId, payload);
    lock.lock();
    bool const isConfig = semantics.isConfiguration();
    bool const isChunk =
        packetId == core::protocol::PacketIds::FullChunkData || packetId == core::protocol::PacketIds::SubChunkPacket;
    bool const isSnapshotGame = packetId == core::protocol::PacketIds::SetTime
                             || packetId == core::protocol::PacketIds::PlayerList
                             || packetId == core::protocol::PacketIds::PlayerSkin;

    if (isChunk) {
        auto filter = filterTerrainPacket(packetId, payload, ports::packetCodec());
        if (filter.status == TerrainFilterStatus::DegradedBlobDependent) {
            {
                // An observed wire packet can identify the destination before staging begins.
                auto const parsed = extractPacketDimension(packetId, payload);
                auto const dim    = !mStagedDimensionId && parsed && *parsed >= 0 && *parsed <= 2
                                      ? parsed
                                      : reconstructedTerrainDimension(mCurrentDimensionId, mStagedDimensionId, parsed);
                if (!dim) return false;
                auto const stagedDim = mStagedDimensionId == dim ? mStagedDimensionId : std::nullopt;
                lock.unlock();
                auto result = game::world::handleTerrainCapturePacket(mContext, packetId, payload, stagedDim);
                lock.lock();
                if (auto* captured = std::get_if<0>(&result)) {
                    auto& res = *captured;
                    if (res.disposition == game::TerrainCaptureDisposition::DeferredForReconstruction) {
                        ++mTerrainStats.deferredTerrainReconstructions;
                        return false;
                    }
                    if (res.disposition == game::TerrainCaptureDisposition::ReconstructedImmediate) {
                        mTerrainStats.reconstructedTerrainPackets += std::max<std::size_t>(1u, res.packets.size());
                        auto& terrain                              = mReconstructedTerrain[*dim];
                        appendPackets(terrain.packets, res.packets);
                        appendMoved(terrain.persistentChunks, res.persistentChunks);
                        return false;
                    }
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
    bool const cacheChunk          = isChunk && !game::client::capabilitySnapshot(mContext).worldSnapshot.available;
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
    case SensitivePacketDecision::Remapped: {
        auto const currentDim = mCurrentDimensionId;
        lock.unlock();
        (void)game::world::observePacketForEntityUpdates(
            mContext,
            packetId,
            payload,
            currentDim,
            remapData(spec),
            stagedDim
        );
        return true;
    }
    case SensitivePacketDecision::Deferred:
        return false;
    case SensitivePacketDecision::Drop:
        game::system::log(
            mContext,
            game::LogLevel::Warn,
            "Dropping packet during recording because local player remap failed or deferred queue overflowed"
        );
        return false;
    }
    return false;
}

void RecordingWorldCapture::clearPassiveCache() {
    std::lock_guard lock(mMutex);
    mPassiveCache.clear();
    mStagedPassiveChunks.clear();
    resetLocalSourceLocked();
    mLocalSourceWorldSessionId = 0;
    mLastValidPose             = {};
    mCurrentDimensionId        = 0;
    mPassiveCacheNonEmpty.store(false, std::memory_order_release);
}

bool RecordingWorldCapture::hasPassiveCacheData() const noexcept {
    return mPassiveCacheNonEmpty.load(std::memory_order_acquire);
}


struct RecordingWorldCapture::ThumbnailCapture {
    std::mutex                mutex;
    game::FrameCaptureReceipt receipt;
};

bool RecordingWorldCapture::hasThumbnailProvider() const noexcept {
    return ports::hasImageCodec() && game::client::capabilitySnapshot(mContext).screenPreview.available;
}

void RecordingWorldCapture::requestThumbnailCapture(uint64_t sessionId) {
    if (!sessionId) return;
    auto capture = std::make_shared<ThumbnailCapture>();
    {
        std::lock_guard lock(mMutex);
        mThumbnailSessionId = sessionId;
        mThumbnail          = capture;
    }
    // Each submission has its own lifetime, including repeated requests for the same session.
    auto ticket = game::render::requestFrameCapture(
        mContext,
        {640, 360, sessionId, false},
        [weak = std::weak_ptr{capture}, sessionId](game::FrameCaptureReceipt receipt) {
            if (receipt.frameIndex != sessionId || receipt.error.code != game::ErrorCode::None) return;
            if (auto target = weak.lock()) {
                std::lock_guard lock(target->mutex);
                target->receipt = std::move(receipt);
            }
        }
    );
    if (!game::isOk(ticket)) {
        std::lock_guard lock(mMutex);
        if (mThumbnail == capture) {
            mThumbnail.reset();
            mThumbnailSessionId = 0;
        }
    }
}

void RecordingWorldCapture::cancelThumbnailCapture(uint64_t sessionId) {
    std::lock_guard lock(mMutex);
    if (sessionId && sessionId != mThumbnailSessionId) return;
    mThumbnailSessionId = 0;
    mThumbnail.reset();
}

bool RecordingWorldCapture::saveCapturedThumbnailPng(uint64_t sessionId, std::filesystem::path const& outPath) {
    std::shared_ptr<ThumbnailCapture> capture;
    {
        std::lock_guard lock(mMutex);
        if (!sessionId || sessionId != mThumbnailSessionId) return false;
        capture             = std::move(mThumbnail);
        mThumbnailSessionId = 0;
    }
    if (!capture || outPath.empty() || !ports::hasImageCodec()) return false;
    game::FrameCaptureReceipt frame;
    {
        std::lock_guard lock(capture->mutex);
        frame = std::move(capture->receipt);
    }
    if (!frame.width || !frame.height || frame.width > std::numeric_limits<uint32_t>::max() / 4u
        || uint64_t{frame.width} * 4u * frame.height != frame.rgbaBytes.size())
        return false;
    std::error_code ec;
    if (auto const parent = outPath.parent_path(); !parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            return false;
        }
    }

    std::filesystem::path tmpPath  = outPath;
    tmpPath                       += ".tmp";
    if (!ports::imageCodec().encodeRgbaPngToFile(
            tmpPath,
            frame.width,
            frame.height,
            frame.rgbaBytes.data(),
            frame.width * 4u,
            false
        )) {
        std::filesystem::remove(tmpPath, ec);
        return false;
    }
    std::filesystem::rename(tmpPath, outPath, ec);
    if (ec) {
        std::filesystem::remove(tmpPath, ec);
        return false;
    }
    return true;
}

void RecordingWorldCapture::resetLocalSourceLocked() {
    mLocalSourceUniqueId.reset();
    mLocalSourceRuntimeId.reset();
    mLocalSourceUuid.reset();
    mLocalSourceName.clear();
    mHandshakeRejected = false;
}

void RecordingWorldCapture::refreshLocalSourceLocked() { (void)buildLocalPlayerRemapSpecLocked(); }

ports::LocalPlayerRemapSpec RecordingWorldCapture::buildLocalPlayerRemapSpecLocked() {
    auto const state     = game::client::sessionState(mContext);
    auto const sessionId = state.guard.sessionId;
    syncWorldSessionLocked(sessionId);
    auto const live     = localIdentity(state);
    bool const verified = live.uniqueId || live.runtimeId || live.uuid;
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

RecordingWorldCapture::BuiltSnapshotSeed RecordingWorldCapture::buildSnapshotSeedLocked(
    int32_t                   dimensionId,
    game::SessionState const* runtimeDim,
    LivePoseSample const&     pose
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
        logRejectedSeedPose(mContext, mRejectedSeedPoseLogged, "remembered", pose.y);
    } else if (!mHandshakeRejected && startGame) {
        logRejectedSeedPose(mContext, mRejectedSeedPoseLogged, "StartGame", startGame->y);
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

void RecordingWorldCapture::seedLocalPlayerLocked(
    LivePoseSample const&     livePose,
    game::SessionState const* runtimeDim
) {
    mergePose(mLastValidPose, livePose);
    auto seed                      = buildSnapshotSeedLocked(mCurrentDimensionId, runtimeDim, mLastValidPose);
    mLatestSnapshotContext         = std::move(seed.context);
    mLocalPlayerSpec               = seed.localPlayerSpec;
    mPendingLocalPlayerPoseRefresh = seed.pendingLocalPlayerPoseRefresh;
    mLocalPlayerPayload            = std::move(seed.localPlayerPayload);
}

void RecordingWorldCapture::onRecordingStarted(
    std::filesystem::path const&    stagingDir,
    RecordingSessionIdentity const& session
) {
    auto const           dimSnap  = game::client::sessionState(mContext);
    LivePoseSample const livePose = readLivePose();
    std::unique_lock     lock(mMutex);
    mPassiveCache.clearSyntheticConfigurationPackets();
    mReconstructedTerrain.clear();
    mRecordingFinished     = false;
    mActiveSessionIdentity = session;
    if (activeTargetUuidLocked() == std::array<uint8_t, 16>{}) {
        mActiveSessionIdentity.localPlayerTargetUuid = core::protocol::kSyntheticRecordedPlayerUuid;
    }
    syncWorldSessionLocked(game::client::sessionState(mContext).guard.sessionId);
    mTerrainStats = {};
    mDeferredSensitivePackets.clearAndResetStats();
    mStagedSensitivePackets.clearAndResetStats();
    mSnapshotDroppedUnresolved = 0;
    mSnapshotDroppedFailed     = 0;
    mStagedDimensionId.reset();
    mStagedPassiveChunks.clear();
    if (dimSnap.dimensionId >= 0) {
        mCurrentDimensionId = dimSnap.dimensionId;
    }
    mPassiveCache.setCurrentDimension(mCurrentDimensionId);
    seedLocalPlayerLocked(livePose, dimSnap.dimensionId == mCurrentDimensionId ? &dimSnap : nullptr);
    mEntityMovements.clear();
    mTicksSinceLastRecordedMove = 0;
    mHasEmittedCameraInChunk    = false;
    mLastEmittedCamera          = {};
    auto const info             = sessionInfo(mActiveSessionIdentity);
    lock.unlock();
    report(mContext, game::world::beginRecordingSession(mContext, info));
    report(mContext, game::view::resetRecordingCameraSampleCache(mContext));
    report(mContext, game::world::clearTerrainCapture(mContext));
    report(mContext, game::system::beginRecordingPackCapture(mContext, utf8Path(stagingDir)));
    onRecordingPaused(false);
}

void RecordingWorldCapture::onRecordingStopped() { finishRecording(false); }

void RecordingWorldCapture::onRecordingAborted() { finishRecording(true); }

void RecordingWorldCapture::onRecordingFailed(std::string_view /*reason*/) {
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

void RecordingWorldCapture::finishRecording(bool aborted) {
    std::size_t dropped = 0;
    {
        std::lock_guard lock(mMutex);
        if (mRecordingFinished) return;
        mRecordingFinished = true;
        mReconstructedTerrain.clear();
        dropped = mDeferredSensitivePackets.dropAllUnresolved() + mStagedSensitivePackets.dropAllUnresolved();
        mStagedDimensionId.reset();
        mStagedPassiveChunks.clear();
        mActiveSessionIdentity = {0, core::protocol::kSyntheticRecordedPlayerUuid};
    }
    if (dropped > 0) {
        game::system::log(
            mContext,
            game::LogLevel::Warn,
            "Dropped " + std::to_string(dropped) + " unresolved sensitive packet(s) when recording stopped"
        );
    }
    onRecordingPaused(false);
    report(
        mContext,
        game::world::endRecordingSession(
            mContext,
            aborted ? game::RecordingStopKind::Aborted : game::RecordingStopKind::Stopped
        )
    );
    if (aborted) report(mContext, game::world::invalidateSnapshotCache(mContext));
    report(mContext, game::world::clearEntitySamplingCaches(mContext));
    report(mContext, game::world::clearTerrainCapture(mContext));
    if (aborted) report(mContext, game::system::cancelRecordingPackCapture(mContext, true));
}
void RecordingWorldCapture::onPendingRecordingDiscarded() {
    report(mContext, game::system::cancelRecordingPackCapture(mContext, false));
}
void RecordingWorldCapture::onSnapshotConfigurationPackets(std::vector<core::format::SerializedPacket> const& packets) {
    std::vector<std::pair<uint16_t, std::vector<uint8_t>>> data;
    data.reserve(packets.size());
    for (auto const& packet : packets)
        data.emplace_back(packet.packetId, std::vector<uint8_t>(packet.payload.begin(), packet.payload.end()));
    report(mContext, game::system::observeRecordingPackConfigPackets(mContext, data));
}

RecordingPackExportJob RecordingWorldCapture::takePackExportJob() {
    auto                   result = game::system::takeRecordingPackExport(mContext);
    RecordingPackExportJob job;
    if (auto* output = std::get_if<0>(&result)) {
        if (output->finalizeStagedPacks)
            job.finalizeStagedPacks = [finalize =
                                           std::move(output->finalizeStagedPacks)](std::filesystem::path const& dir) {
                finalize(utf8Path(dir));
            };
        if (output->writeResourcePacks)
            job.writeResourcePacks = [write = std::move(
                                          output->writeResourcePacks
                                      )](ports::IArchiveEntryWriter& writer, std::filesystem::path const& dir) {
                ReplayResourcePackStats stats;
                write(
                    utf8Path(dir),
                    [&writer](std::string_view name, uint8_t const* data, std::size_t size) {
                        return writer.writeBuffer(name, {data, size});
                    },
                    stats.packs,
                    stats.entries,
                    stats.bytes
                );
                return stats;
            };
    }
    return job;
}
void RecordingWorldCapture::releaseWorkerPool() { report(mContext, game::world::releaseSnapshotWorkers(mContext)); }

void RecordingWorldCapture::fillSnapshotBundleLocked(
    RecordingSnapshotBundle&                     out,
    core::format::PlaybackSnapshotContext const& context,
    std::string const&                           localPlayerPayload,
    std::optional<LivePoseSample> const&         sampledPose
) {
    PassiveWorldSnapshot passiveSnap =
        mPassiveCache.collectSnapshot(buildLocalPlayerRemapSpecLocked(), context.dimensionId, activeTargetUuidLocked());
    mSnapshotDroppedUnresolved += passiveSnap.droppedUnresolvedSnapshotPackets;
    mSnapshotDroppedFailed     += passiveSnap.droppedFailedSnapshotPackets;
    out                         = RecordingSnapshotBundle{};
    out.context                 = context;
    out.configurationPackets    = std::move(passiveSnap.configurationPackets);
    out.levelChunkPackets       = std::move(passiveSnap.chunkPackets);
    out.entityPackets           = std::move(passiveSnap.snapshotGamePackets);
    out.localPlayerPayload      = localPlayerPayload;
    out.dimensionId             = context.dimensionId;
    out.degradedDimensionRange  = context.degradedDimensionRange;
    out.sampledPose             = sampledPose;
}

game::WorldSnapshotStepRequest RecordingWorldCapture::makeSnapshotRequest(
    game::WorldGuard guard,
    int32_t          dimensionId,
    bool             finishNow,
    bool             pendingDimensionSnapshot
) {
    game::WorldSnapshotStepRequest request;
    request.finishNow                = finishNow;
    request.pendingDimensionSnapshot = pendingDimensionSnapshot;
    request.dimensionId              = dimensionId;
    std::unique_lock lock(mMutex);
    auto             collectConfiguration = [&] {
        auto const spec   = buildLocalPlayerRemapSpecLocked();
        request.remapSpec = remapData(spec);
        request.session   = sessionInfo(mActiveSessionIdentity);
        auto snapshot     = mPassiveCache.collectSnapshot(spec, dimensionId, activeTargetUuidLocked());
        request.configurationPackets.clear();
        for (auto& packet : snapshot.configurationPackets)
            request.configurationPackets.push_back({packet.packetId, std::move(packet.payload), std::nullopt});
    };
    auto hasRegistry = [&] {
        return std::any_of(request.configurationPackets.begin(), request.configurationPackets.end(), [](auto const& p) {
            return p.packetId == core::protocol::PacketIds::ItemRegistryPacket;
        });
    };
    collectConfiguration();
    if (!hasRegistry()) {
        lock.unlock();
        auto result = game::world::synthesizeItemRegistryPacket(mContext, guard);
        if (auto* value = std::get_if<0>(&result); value && *value) {
            auto& registry = *value;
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

RecordingSnapshotStatus RecordingWorldCapture::finishSnapshot(
    game::WorldSnapshotStepRequest&             request,
    game::Result<game::WorldSnapshotStepResult> result,
    RecordingSnapshotBundle&                    out,
    std::string*                                error
) {
    if (auto* err = game::errorOf(result)) {
        if (error) *error = err->reason;
        return err->code == game::ErrorCode::Busy ? RecordingSnapshotStatus::Pending : RecordingSnapshotStatus::Failed;
    }
    auto& step = std::get<0>(result);
    if (error) *error = std::move(step.error);
    if (step.status != game::WorldSnapshotStatus::Ready) return static_cast<RecordingSnapshotStatus>(step.status);
    out         = {};
    out.context = convertContext<format::PlaybackSnapshotContext>(step.context);
    appendPackets(out.configurationPackets, step.configurationPackets);
    appendPackets(out.levelChunkPackets, step.levelChunkPackets);
    appendPackets(out.subChunkPackets, step.subChunkPackets);
    out.persistentChunks = std::move(step.persistentChunks);
    appendPackets(out.entityPackets, step.entityPackets);
    out.localPlayerPayload     = std::move(step.localPlayerPayload);
    out.dimensionId            = step.dimensionId;
    out.degradedDimensionRange = step.degradedDimensionRange;
    if (step.sampledPose) out.sampledPose = convertPose<LivePoseSample>(*step.sampledPose);
    acceptSnapshot(request, out);
    return RecordingSnapshotStatus::Ready;
}
void RecordingWorldCapture::acceptSnapshot(game::WorldSnapshotStepRequest& request, RecordingSnapshotBundle& out) {
    if (out.configurationPackets.empty()) appendPackets(out.configurationPackets, request.configurationPackets);
    if (!out.sampledPose) out.sampledPose = readLivePose();
    std::lock_guard lock(mMutex);
    mCurrentDimensionId = out.dimensionId;
    mPassiveCache.setCurrentDimension(mCurrentDimensionId);
    mergePose(mLastValidPose, *out.sampledPose);
    mLatestSnapshotContext = out.context;
}

RecordingSnapshotStatus RecordingWorldCapture::stepInitialSnapshot(
    RecordingSnapshotBundle& out,
    bool                     finishNow,
    bool                     pendingDimensionSnapshot,
    std::string*             error
) {
    auto const dimSnap   = game::client::sessionState(mContext);
    auto const readiness = evaluateSnapshotReadiness(dimSnap, pendingDimensionSnapshot);
    if (readiness.status != RecordingSnapshotStatus::Ready) {
        if (error) {
            *error = readiness.reason;
        }
        return readiness.status;
    }

    if (game::client::capabilitySnapshot(mContext).worldSnapshot.available) {
        auto request = makeSnapshotRequest(dimSnap.guard, dimSnap.dimensionId, finishNow, pendingDimensionSnapshot);
        return finishSnapshot(
            request,
            game::world::stepInitialWorldSnapshot(mContext, dimSnap.guard, request),
            out,
            error
        );
    }
    LivePoseSample const livePose = readLivePose();
    std::lock_guard      lock(mMutex);
    syncWorldSessionLocked(game::client::sessionState(mContext).guard.sessionId);
    mCurrentDimensionId = dimSnap.dimensionId;
    mPassiveCache.setCurrentDimension(mCurrentDimensionId);
    seedLocalPlayerLocked(livePose, &dimSnap);
    mEntityMovements.clear();
    mTicksSinceLastRecordedMove = 0;
    mHasEmittedCameraInChunk    = false;
    mLastEmittedCamera          = {};
    fillSnapshotBundleLocked(out, mLatestSnapshotContext, mLocalPlayerPayload, mLastValidPose);
    return RecordingSnapshotStatus::Ready;
}

bool RecordingWorldCapture::beginRotationSnapshot(std::string* error) {
    if (!game::client::capabilitySnapshot(mContext).worldSnapshot.available) return true;
    auto const dimSnap   = game::client::sessionState(mContext);
    auto const readiness = evaluateSnapshotReadiness(dimSnap, false);
    if (readiness.status != RecordingSnapshotStatus::Ready) {
        if (error) *error = readiness.reason;
        return false;
    }
    auto request = makeSnapshotRequest(dimSnap.guard, dimSnap.dimensionId, false, false);
    auto result  = game::world::beginRotationWorldSnapshot(mContext, dimSnap.guard, request);
    if (auto* err = game::errorOf(result); err && error) *error = err->reason;
    return game::isOk(result);
}
void RecordingWorldCapture::discardRotationSnapshot() {
    report(mContext, game::world::discardRotationWorldSnapshot(mContext));
}

RecordingSnapshotStatus
RecordingWorldCapture::stepRotationSnapshot(RecordingSnapshotBundle& out, bool finalPass, std::string* error) {
    auto const dimSnap   = game::client::sessionState(mContext);
    auto const readiness = evaluateSnapshotReadiness(dimSnap, false);
    if (readiness.status != RecordingSnapshotStatus::Ready) {
        if (error) {
            *error = readiness.reason;
        }
        return readiness.status;
    }

    if (game::client::capabilitySnapshot(mContext).worldSnapshot.available) {
        auto request = makeSnapshotRequest(dimSnap.guard, dimSnap.dimensionId, finalPass, false);
        return finishSnapshot(
            request,
            game::world::stepRotationWorldSnapshot(mContext, dimSnap.guard, request, finalPass),
            out,
            error
        );
    }
    LivePoseSample const livePose = readLivePose();
    std::lock_guard      lock(mMutex);
    syncWorldSessionLocked(game::client::sessionState(mContext).guard.sessionId);
    LivePoseSample effectivePose = mLastValidPose;
    mergePose(effectivePose, livePose);
    auto const seed = buildSnapshotSeedLocked(dimSnap.dimensionId, &dimSnap, effectivePose);
    fillSnapshotBundleLocked(out, seed.context, seed.localPlayerPayload, effectivePose);
    return RecordingSnapshotStatus::Ready;
}

std::optional<int32_t>
RecordingWorldCapture::extractPacketDimension(uint16_t packetId, std::string_view payload) const {
    if (packetId == core::protocol::PacketIds::ChangeDimension || packetId == core::protocol::PacketIds::FullChunkData
        || packetId == core::protocol::PacketIds::SubChunkPacket) {
        return ports::packetCodec().extractPacketDimension(packetId, payload);
    }
    return std::nullopt;
}

void RecordingWorldCapture::beginDimensionTransitionStaging(int32_t targetDimensionId) {
    std::unique_lock lock(mMutex);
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
    if (superseded) report(mContext, game::world::discardStagedEntityUpdates(mContext, previous));
    report(mContext, game::world::stageTerrainDimensionTransition(mContext, targetDimensionId));
}

void RecordingWorldCapture::abortDimensionTransitionStaging() {
    std::unique_lock lock(mMutex);
    mStagedSensitivePackets.dropAllUnresolved();
    if (mStagedDimensionId) mReconstructedTerrain.erase(*mStagedDimensionId);
    mStagedDimensionId.reset();
    mStagedPassiveChunks.clear();
    lock.unlock();
    report(mContext, game::world::abortTerrainDimensionStaging(mContext));
    report(mContext, game::world::discardStagedEntityUpdates(mContext, std::nullopt));
}

void RecordingWorldCapture::partitionDimensionTransition(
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
    drainTerrain();
    std::unique_lock lock(mMutex);
    std::erase_if(mReconstructedTerrain, [&](auto const& entry) {
        return entry.first != newDimensionId && (!keepOldPackets || entry.first != oldDimensionId);
    });
    if (keepOldPackets) return;
    mDeferredSensitivePackets.dropAllUnresolved();
    lock.unlock();
    (void)game::world::drainPersistentEntityUpdates(mContext);
}

void RecordingWorldCapture::commitDimensionTransition(int32_t newDimensionId) {
    auto const dimSnap = game::client::sessionState(mContext);
    auto const dimInfo =
        resolveRecordingDimensionInfo(newDimensionId, dimSnap.dimensionId == newDimensionId ? &dimSnap : nullptr);
    std::unique_lock lock(mMutex);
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
    report(mContext, game::world::commitTerrainDimensionTransition(mContext, newDimensionId));
    report(mContext, game::world::promoteStagedEntityUpdates(mContext, newDimensionId));
}

void RecordingWorldCapture::onDimensionChanged(int32_t oldDimensionId, int32_t newDimensionId) {
    auto const dimSnap = game::client::sessionState(mContext);
    auto const dimInfo =
        resolveRecordingDimensionInfo(newDimensionId, dimSnap.dimensionId == newDimensionId ? &dimSnap : nullptr);
    std::unique_lock lock(mMutex);
    mCurrentDimensionId = newDimensionId;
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
    report(mContext, game::world::notifyDimensionChanged(mContext, oldDimensionId, newDimensionId));
}

void RecordingWorldCapture::drainTerrain() {
    auto result = game::world::drainReconstructedTerrain(mContext);
    if (!game::isOk(result)) return;
    auto& ready = std::get<0>(result);
    if (ready.packets.empty() && ready.persistentChunks.empty()) return;
    std::lock_guard lock(mMutex);
    mTerrainStats.reconstructedTerrainPackets += ready.packets.size();
    for (auto& packet : ready.packets) {
        auto const parsed = mStagedDimensionId ? extractPacketDimension(packet.packetId, packet.payload) : std::nullopt;
        auto const dim    = reconstructedTerrainDimension(mCurrentDimensionId, mStagedDimensionId, parsed);
        if (dim) mReconstructedTerrain[*dim].packets.push_back({packet.packetId, std::move(packet.payload)});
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

void RecordingWorldCapture::flushDeferredTerrainBeforeTick(
    std::vector<core::format::SerializedPacket>& packets,
    std::vector<std::string>&                    persistentChunks
) {
    drainTerrain();
    std::lock_guard lock(mMutex);
    syncWorldSessionLocked(game::client::sessionState(mContext).guard.sessionId);
    if (auto it = mReconstructedTerrain.find(mCurrentDimensionId); it != mReconstructedTerrain.end()) {
        appendMoved(packets, it->second.packets);
        appendMoved(persistentChunks, it->second.persistentChunks);
        mReconstructedTerrain.erase(it);
    }
    std::erase_if(mReconstructedTerrain, [this](auto const& entry) { return entry.first != mStagedDimensionId; });
    auto const spec = buildLocalPlayerRemapSpecLocked();
    mDeferredSensitivePackets.drainResolved(spec, ports::packetCodec(), packets);
}

void RecordingWorldCapture::collectPendingPacketsDelta(RecordingTickDelta& out) {
    flushDeferredTerrainBeforeTick(out.packets, out.persistentChunks);
    appendDelta(out, game::world::drainPersistentEntityUpdates(mContext));
}

void RecordingWorldCapture::collectTickStateDelta(RecordingTickDelta& out, LivePoseSample const* pinnedPose) {
    auto const                  guard = game::client::sessionState(mContext).guard;
    ports::LocalPlayerRemapSpec spec;
    {
        std::lock_guard lock(mMutex);
        spec = buildLocalPlayerRemapSpecLocked();
    }
    appendDelta(out, game::world::drainPersistentEntityUpdates(mContext));
    game::ActorPoseSample actor;
    game::CameraPose      camera;
    if (pinnedPose) {
        actor  = convertPose<game::ActorPoseSample>(*pinnedPose);
        camera = {
            {actor.x, actor.y, actor.z},
            actor.yaw,
            actor.pitch,
            0.0f,
            actor.fov,
            pinnedPose->isComplete()
        };
    }
    bool const hasEntities = appendDelta(
        out,
        game::world::collectLiveEntityDelta(mContext, guard, pinnedPose ? &actor : nullptr, remapData(spec))
    );
    bool hasView = out.cameraSample.has_value();
    if (!hasView) {
        auto result = game::view::captureRecordingCameraSample(mContext, guard, pinnedPose ? &camera : nullptr);
        // A successful empty sample means the view has not changed.
        if (auto* sample = std::get_if<0>(&result)) {
            hasView = true;
            if (*sample) out.cameraSample = cameraSample(**sample);
        }
    }
    if (hasEntities && hasView) return;

    LivePoseSample const livePose = pinnedPose != nullptr ? *pinnedPose : readLivePose();
    std::lock_guard      lock(mMutex);
    syncWorldSessionLocked(game::client::sessionState(mContext).guard.sessionId);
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

    if (!hasEntities) collectPassiveMovementLocked(out, pose);
    if (hasView) return;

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
        out.cameraSample = RecordingCameraSample{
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

void RecordingWorldCapture::collectPassiveMovementLocked(RecordingTickDelta& out, LivePoseSample const& pose) {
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

void RecordingWorldCapture::onChunkSnapshotCommitted(RecordingSnapshotBundle const& bundle) {
    std::unique_lock lock(mMutex);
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
    game::WorldSnapshotStepResult snapshot;
    snapshot.status                 = game::WorldSnapshotStatus::Ready;
    snapshot.context                = convertContext<game::SnapshotContextData>(bundle.context);
    snapshot.configurationPackets   = packetData(bundle.configurationPackets);
    snapshot.levelChunkPackets      = packetData(bundle.levelChunkPackets);
    snapshot.subChunkPackets        = packetData(bundle.subChunkPackets);
    snapshot.persistentChunks       = bundle.persistentChunks;
    snapshot.entityPackets          = packetData(bundle.entityPackets);
    snapshot.localPlayerPayload     = bundle.localPlayerPayload;
    snapshot.dimensionId            = bundle.dimensionId;
    snapshot.degradedDimensionRange = bundle.degradedDimensionRange;
    if (bundle.sampledPose) snapshot.sampledPose = convertPose<game::ActorPoseSample>(*bundle.sampledPose);
    report(mContext, game::world::notifySnapshotCommitted(mContext, snapshot));
    report(mContext, game::view::resetRecordingCameraSampleCache(mContext));
}

} // namespace playback::core::recording
