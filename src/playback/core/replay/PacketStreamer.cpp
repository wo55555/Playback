#include "playback/core/replay/PacketStreamer.h"

#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/protocol/BedrockWireCodec.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/model/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/replay/BlockOverridePolicy.h"
#include "playback/core/replay/ChunkInjectionQueue.h"
#include "playback/core/replay/ReplayDimensionState.h"
#include "playback/core/replay/ReplayPacketPolicy.h"
#include "playback/core/replay/ReplayTypes.h"
#include "playback/game/caps/PacketBridgeCap.h"
#include "playback/game/caps/SessionCap.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cmath>
#include <format>
#include <limits>
#include <utility>

namespace playback::core::replay {

namespace {

// Serialize callback access to the streamer with teardown. Never hold this across runtime injection.
std::mutex streamerLifetimeMutex;

constexpr uint16_t kPlayerHotbar       = 48;
constexpr uint16_t kInventoryContentId = 49;
constexpr uint16_t kInventorySlotId    = 50;

[[nodiscard]] std::optional<std::string> updateRecordedArmorFromPacket(
    protocol::ArmorWireMode&    mode,
    std::array<std::string, 5>& slots,
    bool&                       hasArmor,
    uint16_t                    packetId,
    std::string_view            payload,
    int32_t                     protocolVersion
) {
    if (packetId == protocol::PacketIds::MobArmorEquipment) {
        auto const detected = protocol::detectMobArmorEquipmentMode(payload);
        if (detected == protocol::ArmorWireMode::Unknown) return std::nullopt;
        auto parsed = protocol::parseMobArmorEquipment(payload, detected);
        if (!parsed || parsed->runtimeId != protocol::kRecordedPlayerRuntimeId) return std::nullopt;
        mode     = parsed->mode;
        slots    = std::move(parsed->slots);
        hasArmor = true;
        return std::nullopt;
    }
    if (packetId != kInventorySlotId && packetId != kInventoryContentId) return std::nullopt;

    auto const effectiveMode =
        mode != protocol::ArmorWireMode::Unknown ? mode : protocol::inferArmorWireModeForProtocol(protocolVersion);
    if (effectiveMode == protocol::ArmorWireMode::Unknown) return std::nullopt;

    auto const emptyDesc = protocol::emptyItemStackDescriptor(effectiveMode);
    if (emptyDesc.empty()) return std::nullopt;

    if (packetId == kInventorySlotId) {
        auto parsed = protocol::parseInventorySlotArmor(payload, effectiveMode);
        if (!parsed) return std::nullopt;
        if (mode != effectiveMode || !hasArmor) {
            for (auto& slot : slots) slot.assign(emptyDesc);
            mode     = effectiveMode;
            hasArmor = true;
        } else {
            for (auto& slot : slots) {
                if (slot.empty()) slot.assign(emptyDesc);
            }
        }
        slots[parsed->slot] = std::move(parsed->descriptor);
    } else {
        auto parsed = protocol::parseInventoryContentArmor(payload, effectiveMode);
        if (!parsed) return std::nullopt;
        mode     = effectiveMode;
        slots    = std::move(*parsed);
        hasArmor = true;
    }
    for (auto& slot : slots) {
        if (slot.empty()) slot.assign(emptyDesc);
    }
    return protocol::encodeMobArmorEquipment(protocol::kRecordedPlayerRuntimeId, slots);
}

// applyPacket is synchronous and may re-enter replay. Never expose a streamer pointer to the driver.
struct EquipmentObservation {
    static thread_local EquipmentObservation* current;
    EquipmentObservation* previous = std::exchange(current, this);
    uint64_t runtimeId{};
    uint8_t  slot{};
    ~EquipmentObservation() { current = previous; }
};
thread_local EquipmentObservation* EquipmentObservation::current = nullptr;

constexpr std::size_t kMaxQueuedSubChunkRequests = 512u;

bool validRequestOffset(protocol::DecodedSubChunkRequest const& req, protocol::SubChunkRequestOffset const& off) {
    return std::in_range<int32_t>(int64_t{req.centerX} + off.dx)
        && std::in_range<int32_t>(int64_t{req.centerY} + off.dy)
        && std::in_range<int32_t>(int64_t{req.centerZ} + off.dz);
}

// Offsets are checked for overflow once, when the request enters the queue.
protocol::SubChunkCoord requestCoord(protocol::DecodedSubChunkRequest const& req, protocol::SubChunkRequestOffset const& off) {
    return {req.dimension, req.centerX + off.dx, req.centerY + off.dy, req.centerZ + off.dz};
}

[[nodiscard]] bool isUpdateBlockPacket(uint16_t packetId) noexcept {
    return packetId == protocol::PacketIds::UpdateBlock || packetId == protocol::PacketIds::UpdateBlockSynced;
}

[[nodiscard]] bool isUpdateSubChunkBlocksPacket(uint16_t packetId) noexcept {
    return packetId == protocol::PacketIds::UpdateSubChunkBlocks;
}

[[nodiscard]] float sanitizeAngle(float value) noexcept { return std::isfinite(value) ? value : 0.0f; }

[[nodiscard]] float sanitizePitch(float value) noexcept {
    return std::clamp(std::isfinite(value) ? value : 0.0f, -89.9f, 89.9f);
}

[[nodiscard]] float sanitizeFov(float value) noexcept {
    return (std::isfinite(value) && value > 10.0f) ? value : 70.0f;
}

[[nodiscard]] bool isPostEntitySpawnSnapshotPacketId(uint16_t packetId) noexcept {
    using namespace protocol::PacketIds;
    switch (packetId) {
    case TakeItemActor:
    case MoveAbsoluteActor:
    case MovePlayer:
    case ActorEvent:
    case MobEffect:
    case UpdateAttributes:
    case PlayerEquipment:
    case MobArmorEquipment:
    case PlayerAction:
    case HurtArmor:
    case SetActorData:
    case SetActorMotion:
    case SetActorLink:
    case Animate:
    case Respawn:
    case BossEvent:
    case UpdateTrade:
    case UpdateEquip:
    case PlayerSkin:
    case MoveDeltaActor:
    case Emote:
    case PlayerArmorDamage:
    case UpdatePlayerGameType:
    case EmoteList:
    case MotionPredictionHints:
    case TriggerAnimation:
    case SyncActorProperty:
    case UpdateAbilitiesPacket:
    case MovementEffect:
    case PlayerUpdateEntityOverridesPacket:
    case PlayerLocation:
        return true;
    default:
        return false;
    }
}

void observeRosterPacket(
    ReplayEntityRoster&                       roster,
    std::unordered_map<std::string, int64_t>& choices,
    uint16_t                                  packetId,
    std::string_view                          payload,
    bool                                      isLocalPlayer
) {
    roster.observePacket(packetId, payload, isLocalPlayer, &choices);
}

} // namespace

PacketStreamer::PacketStreamer(game::Context& context) : PacketStreamer(game::host(context)) {}

PacketStreamer::PacketStreamer(game::IPlatformHost& host, PresenceProbe probe)
: mHost(host),
  mPresenceProbe(std::move(probe)),
  mAlive(std::make_shared<std::atomic<bool>>(true)),
  mStreamActive(std::make_shared<std::atomic<bool>>(false)),
  mStreamGeneration(std::make_shared<std::atomic<uint64_t>>(1)),
  mInjectInFlight(std::make_shared<std::atomic<int>>(0)) {}

PacketStreamer::~PacketStreamer() {
    std::lock_guard lifetimeLock(streamerLifetimeMutex);
    mStreamGeneration->fetch_add(1, std::memory_order_acq_rel);
    mAlive->store(false, std::memory_order_release);
    mStreamActive->store(false, std::memory_order_release);
}

bool PacketStreamer::shouldInjectReplayPacket(uint16_t packetId) noexcept {
    return shouldInjectReplayPacket(packetId, false);
}

bool PacketStreamer::shouldInjectReplayPacket(uint16_t packetId, bool isSnapshot) noexcept {
    using namespace protocol::PacketIds;
    switch (packetId) {
    case Disconnect:
    case ResourcePacksInfo:
    case ResourcePackStack:
    case StartGame:
    // ItemRegistryPacket::_read asserts/traps without a login-time thread-local ScopedItemRegistry,
    // and the local replay world already built its item registry on join.
    case ItemRegistryPacket:
    case ChangeDimension:
    case ShowCredits:
    // Drop recorded command trees so they cannot overwrite replay's own command registry.
    case AvailableCommands:
    case UpdateSoftEnum:
    case Transfer:
    case ShowStoreOffer:
    case ServerSettingsResponse:
    case ShowProfile:
    case CorrectPlayerMovePredictionPacket:
    case ClientboundDataDrivenUIShowScreen:
    case ClientboundDataDrivenUICloseScreen:
        return false;
    case MovePlayer:
        return !isSnapshot;
    default:
        return true;
    }
}

bool PacketStreamer::isChunkPacketId(uint16_t packetId) noexcept {
    using namespace protocol::PacketIds;
    return packetId == FullChunkData || packetId == SubChunkPacket;
}

bool PacketStreamer::isEntitySpawnPacketId(uint16_t packetId) noexcept {
    using namespace protocol::PacketIds;
    return packetId == AddPlayer || packetId == AddActor || packetId == AddItemActor || packetId == AddPainting;
}

PacketStreamer::SpawnAndCameraSeed
PacketStreamer::computeSafeSpawnAndInitialCamera(std::optional<format::PlaybackSnapshotContext> const& pose) noexcept {
    if (!pose.has_value()) {
        return SpawnAndCameraSeed{};
    }

    auto const& ctx = *pose;
    // A view is applied later. Without one, a position outside the dimension height range is the recorder
    // placeholder, so the caller keeps the default spawn instead of clamping it into the world.
    bool const hasView =
        ctx.hasView && std::isfinite(ctx.viewX) && std::isfinite(ctx.viewY) && std::isfinite(ctx.viewZ);
    if (!hasView
        && !core::camera::snapshotPoseIsPlausible(
            ctx.x,
            ctx.y,
            ctx.z,
            static_cast<float>(ctx.dimensionMinHeight),
            static_cast<float>(ctx.dimensionMaxHeight)
        )) {
        return SpawnAndCameraSeed{};
    }

    bool const finiteCoords = std::isfinite(ctx.x) && std::isfinite(ctx.y) && std::isfinite(ctx.z);
    bool const nonZero =
        finiteCoords && (std::abs(ctx.x) > 1e-3f || std::abs(ctx.y) > 1e-3f || std::abs(ctx.z) > 1e-3f);
    float const baseX          = nonZero ? ctx.x : 0.0f;
    bool const  hasHeightRange = isValidRecordedHeightRange(ctx.dimensionMinHeight, ctx.dimensionMaxHeight);
    float const minY           = hasHeightRange ? static_cast<float>(ctx.dimensionMinHeight) : -58.0f;
    float const maxY           = hasHeightRange ? static_cast<float>(ctx.dimensionMaxHeight) : 300.0f;
    float const baseY          = nonZero ? std::clamp(ctx.y, minY, maxY) : 80.0f;
    float const baseZ          = nonZero ? ctx.z : 0.0f;

    SpawnAndCameraSeed seed{};
    // Block positions floor toward negative infinity.
    seed.spawnX   = static_cast<int32_t>(std::floor(baseX));
    seed.spawnY   = static_cast<int32_t>(std::floor(baseY));
    seed.spawnZ   = static_cast<int32_t>(std::floor(baseZ));
    seed.camX     = baseX;
    seed.camY     = baseY;
    seed.camZ     = baseZ;
    seed.camYaw   = sanitizeAngle(ctx.yaw);
    seed.camPitch = sanitizePitch(ctx.pitch);
    seed.camFov   = sanitizeFov(ctx.fov);
    return seed;
}

void PacketStreamer::reset() noexcept {
    endExternalStream();
    mCrossVersionMode         = false;
    mIncludeClientBiomeUpdate = false;
    mStorageVersion           = 0;
    mDroppedFrames            = 0;
}

void PacketStreamer::configureArchive(ReplayArchiveContext const& archive) {
    reset();
    mCrossVersionMode         = archive.compatibilityReport.mode != format::ReplayCompatibilityMode::SameProtocol;
    mStorageVersion           = static_cast<uint8_t>(std::clamp(archive.meta.storageVersion, 0, 255));
    mIncludeClientBiomeUpdate = protocol::isGameVersionAtLeast(mHost.system().gameVersion(), 60);
    beginExternalStream();
}

void PacketStreamer::invalidateGeneration() noexcept { discardQueuedDispatches(); }

void PacketStreamer::setBlockOverrides(model::BlockOverrideSet overrides) {
    overrides.normalize();
    bool const      hasOverrides = !overrides.isDefault();
    std::lock_guard lock(mRosterMutex);
    mBlockOverrides = std::move(overrides);
    mHasBlockOverrides.store(hasOverrides, std::memory_order_release);
}

bool PacketStreamer::hasInFlight() const noexcept { return mInjectInFlight->load(std::memory_order_acquire) != 0; }

ReplayEntityRoster PacketStreamer::roster() const {
    std::lock_guard lock(mRosterMutex);
    return mEntityRoster;
}

void PacketStreamer::mergeCompatibilityStats(format::ReplayCompatibilityReport& report) const noexcept {
    constexpr auto maximum = std::numeric_limits<uint32_t>::max();
    report.droppedPackets +=
        static_cast<uint32_t>(std::min<uint64_t>(maximum - report.droppedPackets, injectedFailCount()));
    report.droppedFrames += std::min(maximum - report.droppedFrames, mDroppedFrames);
}

void PacketStreamer::injectConfigurationPackets(std::span<format::SerializedPacket const> packets) {
    for (auto const& packet : packets) {
        enqueueTrackedPacket(packet.packetId, packet.payload, true);
    }
}

void PacketStreamer::injectSnapshotPackets(
    format::PlaybackSnapshotContext const&    context,
    std::span<format::SerializedPacket const> packets,
    std::span<format::SerializedPacket const> configuration
) {
    if (!hasActiveStream()) return;
    beginExternalSnapshot(mSubChunkLastReqCount, context);
    injectConfigurationPackets(configuration);
    for (auto const& packet : packets) injectGamePacket(packet.packetId, packet.payload);
    endExternalSnapshot();
}

std::optional<PacketStreamer::PacketTicket> PacketStreamer::injectGamePacket(
    uint16_t         packetId,
    std::string_view payload,
    bool             isLocalPlayer,
    bool             bulkSeek,
    bool             allowSeekParticles
) {
    using namespace protocol::PacketIds;
    if (shouldDropCrossVersionBlockEdit(packetId, mCrossVersionMode, mStorageVersion)) return std::nullopt;
    std::optional<std::string> adapted;
    if (mCrossVersionMode && packetId == FullChunkData) {
        adapted = protocol::adaptLevelChunkClientBiomeUpdate(payload, mIncludeClientBiomeUpdate);
    }
    return enqueueTrackedPacket(
        packetId,
        adapted ? std::string_view{*adapted} : payload,
        false,
        isLocalPlayer,
        bulkSeek,
        allowSeekParticles
    );
}

void PacketStreamer::supplyTerrainChunks(std::span<format::SerializedPacket const> packets) {
    for (auto const& packet : packets) {
        if (isChunkPacketId(packet.packetId)) injectGamePacket(packet.packetId, packet.payload);
    }
}

bool PacketStreamer::supplyTerrainChunks(format::PersistentChunkColumn const& column) {
    using namespace protocol::PacketIds;
    // The codec already encoded the column for this target, so skip archive wire adaptation.
    auto const packets = protocol::encodePersistentChunkPackets(column);
    if (packets.levelChunkPayload.empty() || (!column.subChunks.empty() && packets.subChunkPayload.empty())
        || !enqueueTrackedPacket(FullChunkData, packets.levelChunkPayload)
        || (!packets.subChunkPayload.empty() && !enqueueTrackedPacket(SubChunkPacket, packets.subChunkPayload))) {
        ++mDroppedFrames;
        return false;
    }
    return true;
}

void PacketStreamer::tickSubChunkWaves(float dtSeconds) {
    // Replayer supplies request batches separately; keep the fallback timer advancing between batches.
    tickSubChunkWaves(dtSeconds, mSubChunkLastReqCount);
}

void PacketStreamer::dispatchInjectBatch(game::WorldGuard guard, bool canInject) {
    dispatchBatch(guard, canInject, false);
}

void PacketStreamer::dispatchInjectBatch(bool canInject) {
    if (canInject && hasActiveStream()) dispatchInjectBatch(mHost.clientSession().sessionState().guard);
}

void PacketStreamer::pumpOnGameThread(
    game::WorldGuard                                     guard,
    bool                                                 canInject,
    std::optional<std::chrono::steady_clock::time_point> deadline
) {
    if (!deadline.has_value()) {
        dispatchBatch(guard, canInject, true);
        return;
    }
    while (std::chrono::steady_clock::now() < *deadline) {
        if (!dispatchBatch(guard, canInject, true)) break;
        if (!hasActiveStream() || hasInFlight()) break;
        if (mPendingInjectQueue.empty() && mPendingSubChunkQueue.empty()) break;
    }
}

void PacketStreamer::pumpOnGameThread(
    bool                                                 canInject,
    std::optional<std::chrono::steady_clock::time_point> deadline
) {
    if (canInject && hasActiveStream()) {
        pumpOnGameThread(mHost.clientSession().sessionState().guard, true, deadline);
    }
}

bool PacketStreamer::drain(float dtSeconds, bool canInject) {
    tickSubChunkWaves(dtSeconds);
    pumpOnGameThread(canInject);
    return isSettled();
}

void PacketStreamer::beginExternalStream() noexcept {
    mExternalStreamActive = true;
    resetStreamState(true);
}

void PacketStreamer::endExternalStream() noexcept {
    mExternalStreamActive = false;
    resetStreamState(false);
    clearAcceptedNativeEntities();
}

void PacketStreamer::resetStreamState(bool streamActive) noexcept {
    resetDimensionScopedState(0);
    mFirstExternalSnapshotDone = false;
    mConfigFilter.reset();
    mStreamActive->store(streamActive, std::memory_order_release);
    mInitialSnapshotQueued = false;
    mSnapshotOrSeekPrimed  = false;
    mPhase1DoneLogged      = false;
    mAppliedTick           = 0;
    mHasLatestPose         = false;
    mLatestPose            = {};
    resetInjectCounts();
}

bool PacketStreamer::hasActiveStream() const noexcept { return mExternalStreamActive; }

void PacketStreamer::beginExternalSnapshot(
    uint64_t                               currentSubChunkReqCount,
    format::PlaybackSnapshotContext const& ctx
) {
    std::vector<int64_t> staleActorIds;
    {
        std::lock_guard lifetimeLock(streamerLifetimeMutex);
        std::lock_guard rosterLock(mRosterMutex);
        clearPendingQueuesLocked();
        mRecordedHotbarSlot.reset();
        mEntityHotbarSlots.clear();
        resetSubChunkWaveState(currentSubChunkReqCount);
        staleActorIds = mAcceptedRoster.spawnedEntityUniqueIds();
        mEntityRoster.clear();
        mPlayerUuidChoices.clear();
        mInExternalSnapshot = true;
    }
    for (int64_t uid : staleActorIds) {
        auto payload = protocol::encodeRemoveActor(uid);
        if (!payload.empty()) {
            PacketEvent removal{.packetId = protocol::PacketIds::RemoveActor, .payload = std::move(payload)};
            enqueueFilteredPackets(std::span{&removal, 1}, false, false);
        }
    }
    mSnapshotOrSeekPrimed = true;
    mPhase1DoneLogged     = false;
    if (!mFirstExternalSnapshotDone) {
        mInitialSnapshotQueued = false;
        resetInjectCounts();
    }
    applySnapshotContext(ctx);
}

uint64_t PacketStreamer::currentStreamGeneration() const noexcept {
    return mStreamGeneration->load(std::memory_order_acquire);
}

PacketStreamer::PacketTicketState PacketStreamer::packetTicketState(PacketTicket const& ticket) const noexcept {
    if (!ticket.valid() || ticket.generation != currentStreamGeneration()) return PacketTicketState::Stale;
    return ticket.outcome->load(std::memory_order_acquire);
}

bool PacketStreamer::isPacketTicketStale(PacketTicket const& ticket) const noexcept {
    return packetTicketState(ticket) == PacketTicketState::Stale;
}

bool PacketStreamer::isPacketTicketCompleted(PacketTicket const& ticket) const noexcept {
    return packetTicketState(ticket) == PacketTicketState::Completed;
}

std::optional<PacketStreamer::PacketTicket> PacketStreamer::enqueueTrackedPacket(
    uint16_t         packetId,
    std::string_view payload,
    bool             isConfiguration,
    bool             isLocalPlayer,
    bool             bulkSeek,
    bool             allowSeekParticles
) {
    if (!hasActiveStream()) return std::nullopt;
    if (isConfiguration && packetId != protocol::PacketIds::StartGame) {
        std::lock_guard lock(streamerLifetimeMutex);
        auto const      decision = mConfigFilter.evaluate(packetId, payload);
        if (decision != ConfigPacketDecision::Apply) {
            if (decision == ConfigPacketDecision::SkipNonConfig) (void)mConfigFilter.markUnknownSeen(packetId);
            return std::nullopt;
        }
    }
    // Bulk catch-up is a per-packet filter. Leaving it does not end the seek or cancel its drain.
    if (bulkSeek && shouldDropPacketDuringSeekCatchUp(packetId, payload, allowSeekParticles)) {
        return std::nullopt;
    }

    // StartGame still seeds the roster even though it is never injected.
    bool const inject = shouldInjectReplayPacket(packetId, mInExternalSnapshot);
    if (!inject && packetId != protocol::PacketIds::StartGame) {
        return std::nullopt;
    }
    PacketEvent event{
        .packetId        = packetId,
        .payload         = std::string(payload),
        .isSnapshot      = mInExternalSnapshot,
        .isLocalPlayer   = isLocalPlayer,
        .isConfiguration = isConfiguration,
        .outcome = inject ? std::make_shared<std::atomic<PacketTicketState>>(PacketTicketState::Pending) : nullptr,
    };
    if (mInExternalSnapshot) {
        mExternalSnapshotBuffer.push_back(std::move(event));
        if (!inject) return std::nullopt;
        return PacketTicket{currentStreamGeneration(), 0, mExternalSnapshotBuffer.back().outcome};
    }
    enqueueFilteredPackets(std::span{&event, 1}, /*isInitialSnapshot=*/false, /*deferSubChunks=*/false);
    if (!inject) return std::nullopt;
    return PacketTicket{currentStreamGeneration(), event.postOrderSeq, std::move(event.outcome)};
}

void PacketStreamer::endExternalSnapshot() {
    if (!mInExternalSnapshot) {
        return;
    }
    bool const isFirst = !mFirstExternalSnapshotDone;
    enqueueFilteredPackets(mExternalSnapshotBuffer, isFirst, /*deferSubChunks=*/true);
    if (isFirst) {
        mInitialSnapshotQueued = true;
    }
    mFirstExternalSnapshotDone = true;
    mExternalSnapshotBuffer.clear();
    // Requests received while buffering the snapshot can only be resolved against the completed index.
    std::erase_if(mQueuedSubChunkRequests, [this](auto const& req) { return discardUnserviceableRequest(req); });
    {
        std::lock_guard lock(streamerLifetimeMutex);
        mInExternalSnapshot = false;
    }
    mHost.system().log(
        game::LogLevel::Info,
        std::format(
            "PacketStreamer: queued external snapshot packets count={} deferred_subchunks={} indexed_subchunks={}",
            mPendingInjectQueue.size(),
            mDeferredSnapshotSubChunkCount,
            mSubChunkIndex.size()
        )
    );
}

void PacketStreamer::pushExternalEntityMoves(
    std::span<format::EntityMoveSample const> moves,
    int                                       tick,
    bool                                      snapTeleport
) {
    if (moves.empty()) {
        return;
    }
    {
        std::lock_guard rosterLock(mRosterMutex);
        observeRosterMoves(moves);
    }
    enqueueEntityMoves(moves, tick, /*isInitialSnapshot=*/false, snapTeleport);
}

void PacketStreamer::setExternalAppliedTick(int tick) noexcept { mAppliedTick = tick; }

void PacketStreamer::finishSubChunkResponse(QueuedPacket const& packet, bool accepted) {
    for (auto const& coord : packet.subChunkCoords) {
        auto node = mPendingSubChunks.extract(coord);
        if (accepted && !node.empty()) mAnsweredSubChunks.insert(std::move(node));
    }
}

bool PacketStreamer::discardUnserviceableRequest(protocol::DecodedSubChunkRequest const& request) {
    if (!mSubChunkIndex.empty() && !request.offsets.empty()) {
        bool indexed = false;
        {
            std::lock_guard lifetimeLock(streamerLifetimeMutex);
            for (auto const& off : request.offsets) {
                auto const coord = requestCoord(request, off);
                if (!mSubChunkIndex.contains(coord)) continue;
                if (!mAnsweredSubChunks.contains(coord) && !mPendingSubChunks.contains(coord)) return false;
                indexed = true;
            }
        }
        if (!indexed) logUnmatchedSubChunkRequest(request, request.offsets);
    }
    ++mDiscardedSubChunkRequests;
    return true;
}

void PacketStreamer::bindNativeTerrain(ChunkInjectionQueue* queue, game::WorldGuard guard) noexcept {
    std::lock_guard lock(streamerLifetimeMutex);
    mNativeTerrain      = queue;
    mNativeTerrainGuard = guard;
}

void PacketStreamer::refreshMissingSections(protocol::DecodedSubChunkRequest const& request) {
    auto const generation = currentStreamGeneration();
    auto const guard = mHost.clientSession().sessionState().guard;
    if (!guard.sessionId || guard.dimensionId != request.dimension || (mNativeTerrain && guard != mNativeTerrainGuard))
        return;
    for (auto const& off : request.offsets) {
        auto const coord = requestCoord(request, off);
        if (!std::in_range<int8_t>(coord.y)) continue;
        auto const y = static_cast<int8_t>(coord.y);
        if (!mNativeTerrain) {
            std::lock_guard lock(streamerLifetimeMutex);
            if (guard != mAnsweredGuard) return;
            if (!mSubChunkIndex.contains(coord) || !mAnsweredSubChunks.contains(coord) || mPendingSubChunks.contains(coord))
                continue;
        }
        // Native reads can re-enter the driver; never hold the callback lifetime lock across them.
        game::ColumnKey key{coord.x, coord.z};
        auto presence = mPresenceProbe ? mPresenceProbe(guard, key, y) : mHost.terrain().readSubChunkPresence(guard, key, y);
        if (generation != currentStreamGeneration() || mHost.clientSession().sessionState().guard != guard) return;
        bool const needsRecovery =
            presence.state == game::SubChunkResidency::Missing || presence.needsRequest;
        if (!needsRecovery) continue;
        if (mNativeTerrain) {
            if (mNativeTerrainGuard != guard) return;
            bool const allowUnreceipted = presence.needsRequest;
            if (!mNativeTerrain->canReload(coord.dimension, coord.x, coord.z, y, allowUnreceipted)) continue;
            mNativeTerrain->reloadMissing(
                coord.dimension, coord.x, coord.z, y, presence.columnMissing, allowUnreceipted
            );
        } else {
            std::lock_guard lock(streamerLifetimeMutex);
            if (generation == currentStreamGeneration() && mSubChunkIndex.contains(coord) && !mPendingSubChunks.contains(coord))
                mAnsweredSubChunks.erase(coord);
        }
    }
}

bool PacketStreamer::tryQueueIndexedSubChunkRequest(std::string_view payload, int32_t dimension) {
    auto decoded = protocol::decodeSubChunkRequestPacket(payload);
    if (!decoded || decoded->dimension != dimension || decoded->offsets.empty()) return false;

    // A send may re-enter the driver. Only admit from the completed index, without native calls or
    // the archive owner lock. Partial matches must still reach the server for the missing offsets.
    std::lock_guard lock(streamerLifetimeMutex);
    if (!mStreamActive->load(std::memory_order_acquire) || mInExternalSnapshot || mNativeTerrain
        || mQueuedSubChunkRequests.size() >= kMaxQueuedSubChunkRequests) return false;
    for (auto const& off : decoded->offsets) {
        if (!validRequestOffset(*decoded, off)) return false;
        auto const coord = requestCoord(*decoded, off);
        if (!mSubChunkIndex.contains(coord) || mAnsweredSubChunks.contains(coord) || mPendingSubChunks.contains(coord))
            return false;
    }
    mQueuedSubChunkRequests.push_back(std::move(*decoded));
    return true;
}

void PacketStreamer::queueSubChunkRequest(std::string const& rawReq) {
    if (rawReq.empty() || mQueuedSubChunkRequests.size() >= kMaxQueuedSubChunkRequests
        || (!mNativeTerrain && !mInExternalSnapshot && mSubChunkIndex.empty())) {
        ++mDiscardedSubChunkRequests;
        return;
    }
    auto decoded = protocol::decodeSubChunkRequestPacket(rawReq);
    if (!decoded) {
        ++mDiscardedSubChunkRequests;
        if (!mSubChunkDecodeFailedLogged) {
            mSubChunkDecodeFailedLogged = true;
            mHost.system().log(
                game::LogLevel::Warn,
                std::format("PacketStreamer: failed to decode SubChunkRequestPacket (size={})", rawReq.size())
            );
        }
        return;
    }
    std::erase_if(decoded->offsets, [&](auto const& off) { return !validRequestOffset(*decoded, off); });
    if (!mInExternalSnapshot) {
        auto const generation = currentStreamGeneration();
        refreshMissingSections(*decoded);
        if (generation != currentStreamGeneration() || mNativeTerrain || discardUnserviceableRequest(*decoded)) return;
        // A presence probe can re-enter the send hook and fill the remaining slots.
        if (mQueuedSubChunkRequests.size() >= kMaxQueuedSubChunkRequests) {
            ++mDiscardedSubChunkRequests;
            return;
        }
    }
    mQueuedSubChunkRequests.push_back(std::move(*decoded));
}

void PacketStreamer::tickSubChunkWaves(
    float                        dtSeconds,
    uint64_t                     currentSubChunkReqCount,
    std::span<std::string const> pendingSubChunkRequests
) {
    if (!hasActiveStream()) {
        return;
    }

    float const dt = std::isfinite(dtSeconds) ? std::max(0.0f, dtSeconds) : 0.0f;

    for (auto const& rawReq : pendingSubChunkRequests) {
        queueSubChunkRequest(rawReq);
    }

    // Phase 1 completion: all LevelChunk and non-SubChunk snapshot packets drained.
    if (!mInExternalSnapshot && mSnapshotOrSeekPrimed && !mSnapshotLevelChunksDone && mPendingInjectQueue.empty()
        && mInjectInFlight->load(std::memory_order_acquire) == 0) {
        mSnapshotLevelChunksDone = true;
        if (!mPhase1DoneLogged) {
            mPhase1DoneLogged = true;
            mHost.system().log(
                game::LogLevel::Info,
                std::format(
                    "PacketStreamer: phase1 levelChunks/snapshot done ok={} fail={} (holding {} subChunk packets, "
                    "indexed_subchunks={})",
                    static_cast<unsigned long long>(mInjectedOkCount.load(std::memory_order_acquire)),
                    static_cast<unsigned long long>(mInjectedFailCount.load(std::memory_order_acquire)),
                    mFallbackSubChunks.size(),
                    mSubChunkIndex.size()
                )
            );
        }
    }

    if (drainState().phase1Pending) {
        return;
    }

    // Phase 2A: Request-matched responses remain deduplicated until confirmed eviction.
    // Do not reuse an invalidated coordinate until the posted callback has retired.
    if (!mSubChunkIndex.empty() && !hasInFlight()) {
        while (!mQueuedSubChunkRequests.empty()) {
            auto decoded = std::move(mQueuedSubChunkRequests.front());
            mQueuedSubChunkRequests.pop_front();
            // An indexed all-air entry is valid; an unrecorded offset must not overwrite live terrain.
            std::vector<protocol::SubChunkRequestOffset> filteredOffsets;
            filteredOffsets.reserve(decoded.offsets.size());
            QueuedPacket packet{.packetId = protocol::PacketIds::SubChunkPacket};
            packet.subChunkCoords.reserve(decoded.offsets.size());
            {
                std::lock_guard lifetimeLock(streamerLifetimeMutex);
                for (auto const& off : decoded.offsets) {
                    auto const coord = requestCoord(decoded, off);
                    if (!mSubChunkIndex.contains(coord) || mAnsweredSubChunks.contains(coord)
                        || !mPendingSubChunks.insert(coord).second) continue;
                    filteredOffsets.push_back(off);
                    packet.subChunkCoords.push_back(coord);
                }
            }
            if (filteredOffsets.empty()) {
                ++mDiscardedSubChunkRequests;
                continue;
            }

            std::size_t matchedCount = 0;
            std::size_t allAirCount  = 0;
            packet.payload           = protocol::encodeSubChunkResponsePacket(
                decoded.dimension,
                decoded.centerX,
                decoded.centerY,
                decoded.centerZ,
                filteredOffsets,
                mSubChunkIndex,
                &matchedCount,
                &allAirCount
            );
            if (packet.payload.empty() || matchedCount == 0) {
                ++mDiscardedSubChunkRequests;
                std::lock_guard lifetimeLock(streamerLifetimeMutex);
                finishSubChunkResponse(packet, false);
                continue;
            }
            mPendingSubChunkQueue.push_back(std::move(packet));
            ++mSubChunkWaveCount;
            if (mSubChunkWaveCount <= 8 || (mSubChunkWaveCount % 20) == 0) {
                mHost.system().log(
                    game::LogLevel::Info,
                    std::format(
                        "PacketStreamer: queued SubChunkRequest wave={} reqOffsets={} matched={} emptyAir={}",
                        mSubChunkWaveCount,
                        filteredOffsets.size(),
                        matchedCount,
                        allAirCount
                    )
                );
            }
        }
    }

    // Phase 2B: Only unindexed originals need injection, even in a partially indexed snapshot.
    // Prefer a quiet window, but repeated unanswerable requests must not starve the one-shot fallback.
    if (!mFallbackSubChunks.empty()) {
        constexpr float quietWindowSec  = 1.5f;
        mFallbackSubChunkWaitSec       += dt;
        if (currentSubChunkReqCount != mSubChunkLastReqCount) {
            mSubChunkLastReqCount     = currentSubChunkReqCount;
            mFallbackSubChunkTimerSec = 0.0f;
        } else {
            mFallbackSubChunkTimerSec += dt;
        }

        if (mPendingInjectQueue.empty() && mPendingSubChunkQueue.empty()
            && mInjectInFlight->load(std::memory_order_acquire) == 0
            && (mFallbackSubChunkTimerSec >= quietWindowSec || mFallbackSubChunkWaitSec >= 2.0f * quietWindowSec)) {
            ++mSubChunkWaveCount;
            for (auto& packet : mFallbackSubChunks) {
                mPendingSubChunkQueue.push_back(std::move(packet));
            }
            mHost.system().log(
                game::LogLevel::Info,
                std::format(
                    "PacketStreamer: fallback subChunk dispatch once (reqCount={}, packets={})",
                    static_cast<unsigned long long>(currentSubChunkReqCount),
                    mFallbackSubChunks.size()
                )
            );
            mFallbackSubChunks.clear();
        }
    }
}

void PacketStreamer::discardQueuedDispatches() noexcept {
    std::lock_guard lifetimeLock(streamerLifetimeMutex);
    std::lock_guard rosterLock(mRosterMutex);
    clearPendingQueuesLocked();
    mEntityRoster      = mAcceptedRoster;
    mPlayerUuidChoices = mAcceptedPlayerUuidChoices;
}

void PacketStreamer::clearPendingQueuesLocked() noexcept {
    mStreamGeneration->fetch_add(1, std::memory_order_acq_rel);
    mRecordedArmorMode  = protocol::ArmorWireMode::Unknown;
    mRecordedArmorSlots = {};
    mHasRecordedArmor   = false;
    mInExternalSnapshot   = false;
    mSnapshotOrSeekPrimed = false;
    mNextPostOrderSeq     = 0;
    mExternalSnapshotBuffer.clear();
    mRosterCheckpoint.reset();
    mPendingInjectQueue.clear();
    mPlayerSkinBatchPending = false;
    mQueuedSubChunkRequests.clear();
    mPendingSubChunkQueue.clear();
    mPendingSubChunks.clear();
    mFallbackSubChunks.clear();
    mDeferredSnapshotSubChunkCount = 0;
    mInitialSnapshotRemaining      = 0;
}

uint64_t PacketStreamer::entityBindingRevision() const noexcept {
    std::lock_guard rosterLock(mRosterMutex);
    // Both counters advance even on clear and assignment (including checkpoint rollback).
    return mEntityRoster.bindingRevision() + mAcceptedRoster.bindingRevision();
}

std::optional<int> PacketStreamer::recordedHotbarSlot() const noexcept {
    std::lock_guard rosterLock(mRosterMutex);
    return mRecordedHotbarSlot;
}

std::optional<uint8_t> PacketStreamer::hotbarSlotForRuntimeId(uint64_t runtimeId) const noexcept {
    std::lock_guard rosterLock(mRosterMutex);
    auto const it = mEntityHotbarSlots.find(runtimeId);
    if (it == mEntityHotbarSlots.end()) return std::nullopt;
    return it->second;
}

void PacketStreamer::observeEntityHotbarSlot(uint64_t runtimeId, uint8_t slot) noexcept {
    auto* observation = EquipmentObservation::current;
    if (!observation || !runtimeId || slot >= 9) return;
    observation->runtimeId = runtimeId;
    observation->slot      = slot;
}

void PacketStreamer::clearAcceptedNativeEntities() noexcept {
    std::lock_guard rosterLock(mRosterMutex);
    ++mNativeWorldGeneration;
    mRecordedHotbarSlot.reset();
    mEntityHotbarSlots.clear();
    mRecordedArmorMode  = protocol::ArmorWireMode::Unknown;
    mRecordedArmorSlots = {};
    mHasRecordedArmor   = false;
    mAcceptedRoster.clear();
    mAcceptedPlayerUuidChoices.clear();
}

void PacketStreamer::resetDimensionScopedState(uint64_t currentSubChunkReqCount) noexcept {
    {
        std::lock_guard lifetimeLock(streamerLifetimeMutex);
        std::lock_guard rosterLock(mRosterMutex);
        clearPendingQueuesLocked();
        mRecordedHotbarSlot.reset();
        mEntityHotbarSlots.clear();
        resetSubChunkWaveState(currentSubChunkReqCount);
        mEntityRoster.clear();
        mPlayerUuidChoices.clear();
    }
}

std::vector<PacketStreamer::QueuedPacket>
PacketStreamer::takeInjectBatch(std::size_t maxNormal, std::size_t maxSubChunk) {
    std::vector<QueuedPacket> batch;
    if (!mPendingInjectQueue.empty()) {
        // Only AddPlayer needs to wait for a preceding skin batch to finish.
        if (!hasInFlight()) mPlayerSkinBatchPending = false;
        std::size_t const count = std::min(maxNormal, mPendingInjectQueue.size());
        batch.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            auto const id = mPendingInjectQueue.front().packetId;
            if (mPlayerSkinBatchPending && id == protocol::PacketIds::AddPlayer) break;
            auto item = std::move(mPendingInjectQueue.front());
            mPendingInjectQueue.pop_front();
            if (id == protocol::PacketIds::PlayerList || id == protocol::PacketIds::PlayerSkin) {
                mPlayerSkinBatchPending = true;
            }
            if (item.isInitialSnapshot && mInitialSnapshotRemaining > 0) {
                --mInitialSnapshotRemaining;
            }
            batch.push_back(
                QueuedPacket{
                    .packetId        = item.packetId,
                    .payload         = std::move(item.payload),
                    .postOrderSeq    = item.postOrderSeq,
                    .outcome         = std::move(item.outcome),
                    .rosterTicket    = item.rosterTicket,
                    .isLocalPlayer   = item.isLocalPlayer,
                    .isConfiguration = item.isConfiguration,
                }
            );
        }
    } else if (!mPendingSubChunkQueue.empty()) {
        std::size_t const count = std::min(maxSubChunk, mPendingSubChunkQueue.size());
        batch.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            batch.push_back(std::move(mPendingSubChunkQueue.front()));
            mPendingSubChunkQueue.pop_front();
        }
    }
    return batch;
}

bool PacketStreamer::dispatchBatch(game::WorldGuard guard, bool canInject, bool direct) {
    if (!canInject || !hasActiveStream()) {
        return false;
    }
    // A synchronous batch must never overtake a posted one.
    if (direct && hasInFlight()) return false;
    if (mInjectInFlight->load(std::memory_order_acquire) >= kMaxInjectInFlight) {
        return false;
    }

    auto batch = takeInjectBatch(kDefaultMaxNormalBatch, kDefaultMaxSubChunkBatch);
    if (batch.empty()) {
        return false;
    }

    auto           alive            = mAlive;
    auto           streamActive     = mStreamActive;
    auto           streamGeneration = mStreamGeneration;
    uint64_t const generation       = streamGeneration->load(std::memory_order_acquire);
    auto           inFlight         = mInjectInFlight;
    uint64_t const worldGeneration  = [this] {
        std::lock_guard rosterLock(mRosterMutex);
        return mNativeWorldGeneration;
    }();
    int32_t const protocolVersion = mHost.system().protocolVersion();
    struct Dispatch {
        std::vector<QueuedPacket> packets;
        std::size_t               next{0};
    };
    auto pending    = std::make_shared<Dispatch>(Dispatch{std::move(batch)});
    auto completion = [this, alive, streamGeneration, generation, pending, inFlight](game::TaskOutcome) {
        std::lock_guard lifetimeLock(streamerLifetimeMutex);
        if (alive->load(std::memory_order_acquire) && streamGeneration->load(std::memory_order_acquire) == generation
            && pending->next < pending->packets.size()) {
            std::lock_guard rosterLock(mRosterMutex);
            for (; pending->next < pending->packets.size(); ++pending->next) {
                auto const& pkt = pending->packets[pending->next];
                finishSubChunkResponse(pkt, false);
                if (pkt.rosterTicket) finishRosterTicket(pkt.rosterTicket, false);
                if (pkt.outcome) pkt.outcome->store(PacketTicketState::Rejected, std::memory_order_release);
                mInjectedFailCount.fetch_add(1, std::memory_order_relaxed);
            }
        }
        inFlight->fetch_sub(1, std::memory_order_acq_rel);
    };
    auto task = [this,
                 &host = mHost,
                 guard,
                 alive,
                 streamActive,
                 streamGeneration,
                 generation,
                 worldGeneration,
                 protocolVersion,
                 pending] {
        auto const streamIsStale = [&] {
            return !alive->load(std::memory_order_acquire) || !streamActive->load(std::memory_order_acquire)
                || streamGeneration->load(std::memory_order_acquire) != generation;
        };
        for (; pending->next < pending->packets.size(); ++pending->next) {
            auto const& pkt = pending->packets[pending->next];
            if (streamIsStale()) {
                break;
            }
            bool const needsSubChunkCheck     = !pkt.subChunkCoords.empty();
            bool const isSingleBlockUpdate    = isUpdateBlockPacket(pkt.packetId);
            bool const isSubChunkBlocksUpdate = isUpdateSubChunkBlocksPacket(pkt.packetId);
            bool const needsBlockOverrideCheck =
                (isSingleBlockUpdate || isSubChunkBlocksUpdate) && mHasBlockOverrides.load(std::memory_order_acquire);
            bool             suppressBlock = false;
            std::string      rewrittenPayload;
            std::string_view effectivePayload = pkt.payload;
            if (needsSubChunkCheck || needsBlockOverrideCheck) {
                std::lock_guard lifetimeLock(streamerLifetimeMutex);
                if (streamIsStale()) break;
                if (needsSubChunkCheck
                    && !std::ranges::all_of(pkt.subChunkCoords, [this](auto const& coord) {
                           return mPendingSubChunks.contains(coord);
                       })) {
                    finishSubChunkResponse(pkt, false);
                    continue;
                }
                if (needsBlockOverrideCheck && mHasBlockOverrides.load(std::memory_order_acquire)) {
                    std::lock_guard rosterLock(mRosterMutex);
                    if (isSingleBlockUpdate) {
                        suppressBlock = shouldSuppressRecordedBlockPacket(
                            pkt.packetId,
                            pkt.payload,
                            guard.dimensionId,
                            protocolVersion,
                            mBlockOverrides
                        );
                    } else {
                        auto const filtered = filterUpdateSubChunkBlocksPacket(
                            pkt.packetId,
                            pkt.payload,
                            guard.dimensionId,
                            protocolVersion,
                            mBlockOverrides
                        );
                        if (filtered.suppressAll) {
                            suppressBlock = true;
                        } else if (filtered.changed) {
                            rewrittenPayload.assign(
                                reinterpret_cast<char const*>(filtered.rewrittenPayload.data()),
                                filtered.rewrittenPayload.size()
                            );
                            effectivePayload = rewrittenPayload;
                        }
                    }
                }
            }
            std::optional<EquipmentObservation> equipment;
            if (pkt.packetId == protocol::PacketIds::PlayerEquipment) equipment.emplace();
            bool accepted = suppressBlock;
            if (!accepted) {
                ScopedInternalBlockWriteGuard internalWriteGuard;
                accepted = game::isOk(host.worldPackets().applyPacket(guard, pkt.packetId, effectivePayload));
            }
            std::optional<std::string> synthesizedArmor;
            bool                       shouldBreak = false;
            {
                std::lock_guard lifetimeLock(streamerLifetimeMutex);
                if (!alive->load(std::memory_order_acquire)) break;
                bool const stale        = streamIsStale();
                bool const hasEquipment = !stale && accepted && equipment && equipment->runtimeId;
                // PlayerHotbar: a one-byte slot, Inventory container and an explicit selection request.
                bool const hasHotbar = !stale && accepted && pkt.packetId == kPlayerHotbar && pkt.payload.size() == 3
                                    && static_cast<uint8_t>(pkt.payload[0]) < 9 && pkt.payload[1] == 0
                                    && pkt.payload[2] == 1;
                bool const isArmorSource = !stale && accepted
                                        && (pkt.packetId == protocol::PacketIds::MobArmorEquipment
                                            || pkt.packetId == kInventorySlotId
                                            || pkt.packetId == kInventoryContentId);
                if (pkt.rosterTicket || hasEquipment || hasHotbar || isArmorSource) {
                    std::lock_guard rosterLock(mRosterMutex);
                    bool const      sameWorld = worldGeneration == mNativeWorldGeneration;
                    if (pkt.rosterTicket) {
                        // Cancellation can race the native call. Its side effects still belong to this world.
                        if (accepted && sameWorld) {
                            observeRosterPacket(
                                mAcceptedRoster,
                                mAcceptedPlayerUuidChoices,
                                pkt.packetId,
                                pkt.payload,
                                pkt.isLocalPlayer
                            );
                        }
                        if (!stale) finishRosterTicket(pkt.rosterTicket, accepted);
                    }
                    if (sameWorld) {
                        if (hasEquipment) mEntityHotbarSlots.insert_or_assign(equipment->runtimeId, equipment->slot);
                        if (hasHotbar) mRecordedHotbarSlot = pkt.payload[0];
                        if (isArmorSource) {
                            synthesizedArmor = updateRecordedArmorFromPacket(
                                mRecordedArmorMode,
                                mRecordedArmorSlots,
                                mHasRecordedArmor,
                                pkt.packetId,
                                pkt.payload,
                                protocolVersion
                            );
                        }
                    }
                }
                if (stale) break;
                if (accepted && pkt.isConfiguration) mConfigFilter.recordApplied(pkt.packetId, pkt.payload);
                if (accepted && !pkt.subChunkCoords.empty() && mAnsweredSubChunks.empty()) mAnsweredGuard = guard;
                finishSubChunkResponse(pkt, accepted);
                if (!synthesizedArmor) {
                    if (pkt.outcome) {
                        pkt.outcome->store(
                            accepted ? PacketTicketState::Completed : PacketTicketState::Rejected,
                            std::memory_order_release
                        );
                    }
                    if (accepted) {
                        mInjectedOkCount.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        mInjectedFailCount.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
            if (synthesizedArmor) {
                if (!streamIsStale()) {
                    (void)host.worldPackets().applyPacket(
                        guard, protocol::PacketIds::MobArmorEquipment, *synthesizedArmor
                    );
                }
                std::lock_guard lifetimeLock(streamerLifetimeMutex);
                if (!alive->load(std::memory_order_acquire)) break;
                if (streamIsStale()) {
                    shouldBreak = true;
                } else {
                    if (pkt.outcome) {
                        pkt.outcome->store(PacketTicketState::Completed, std::memory_order_release);
                    }
                    mInjectedOkCount.fetch_add(1, std::memory_order_relaxed);
                }
            }
            if (shouldBreak) break;
        }
    };
    inFlight->fetch_add(1, std::memory_order_acq_rel);
    if (direct) {
        task();
        completion(game::TaskOutcome::Executed);
    } else if (!game::isOk(mHost.clientSession().postToGameThread(guard, std::move(task), completion))) {
        // Synchronous rejection transfers neither callback to the context.
        completion(game::TaskOutcome::Rejected);
    }
    return true;
}

std::size_t PacketStreamer::pendingNormalCount() const noexcept { return mPendingInjectQueue.size(); }

std::size_t PacketStreamer::pendingSubChunkCount() const noexcept { return mPendingSubChunkQueue.size(); }

PacketStreamer::DrainState PacketStreamer::drainState() const noexcept {
    std::lock_guard lock(streamerLifetimeMutex);
    return {
        .phase1Pending                 = mInExternalSnapshot || (mSnapshotOrSeekPrimed && !mSnapshotLevelChunksDone),
        .queuedSubChunkRequestsPending = !mSubChunkIndex.empty() && !mQueuedSubChunkRequests.empty(),
        .injectionQueuePending         = !mPendingInjectQueue.empty() || !mPendingSubChunkQueue.empty()
                              || !mFallbackSubChunks.empty() || mInjectInFlight->load(std::memory_order_acquire) != 0,
    };
}

bool PacketStreamer::hasPendingWork() const noexcept { return drainState().anyPending(); }

bool PacketStreamer::isSettled() const noexcept { return !hasPendingWork(); }

uint64_t PacketStreamer::discardedSubChunkRequestCount() const noexcept { return mDiscardedSubChunkRequests; }

std::size_t PacketStreamer::deferredSnapshotSubChunkCount() const noexcept { return mDeferredSnapshotSubChunkCount; }

std::size_t PacketStreamer::indexedSubChunkCount() const noexcept { return mSubChunkIndex.size(); }

int PacketStreamer::subChunkWaveCount() const noexcept { return mSubChunkWaveCount; }

bool PacketStreamer::isInitialSnapshotDrained() const noexcept {
    return mInitialSnapshotQueued && mInitialSnapshotRemaining == 0 && isSettled();
}

int PacketStreamer::appliedTick() const noexcept { return mAppliedTick; }

uint64_t PacketStreamer::injectedOkCount() const noexcept { return mInjectedOkCount.load(std::memory_order_acquire); }

uint64_t PacketStreamer::injectedFailCount() const noexcept {
    return mInjectedFailCount.load(std::memory_order_acquire);
}

void PacketStreamer::resetInjectCounts() noexcept {
    mInjectedOkCount.store(0, std::memory_order_release);
    mInjectedFailCount.store(0, std::memory_order_release);
}

std::optional<int64_t> PacketStreamer::resolveSubjectRawId(std::string_view choice) const {
    if (choice.empty()) {
        if (hasActiveStream()) {
            return protocol::kRecordedPlayerUniqueId;
        }
        return std::nullopt;
    }
    // Explicit entity choices do not need access to the roster.
    if (auto const parsed = parseEntityChoice(choice)) {
        return parsed;
    }
    std::lock_guard rosterLock(mRosterMutex);
    if (auto const it = mPlayerUuidChoices.find(std::string(choice)); it != mPlayerUuidChoices.end()) {
        return it->second;
    }
    int64_t actorId      = 0;
    auto const [ptr, ec] = std::from_chars(choice.data(), choice.data() + choice.size(), actorId);
    if (ec == std::errc{} && ptr == choice.data() + choice.size()) {
        return actorId;
    }
    return std::nullopt;
}

void PacketStreamer::logUnmatchedSubChunkRequest(
    protocol::DecodedSubChunkRequest const&             decoded,
    std::vector<protocol::SubChunkRequestOffset> const& offsets
) {
    int const n = ++mSubChunkUnmatchedDiagCount;
    if (n > 3 && (n % 50) != 0) {
        return;
    }

    auto const& off = offsets.front();
    auto const  key = requestCoord(decoded, off);

    struct NearKey {
        double               dist{};
        protocol::SubChunkCoord coord{};
    };
    std::array<NearKey, 3> nearest{};
    int                    nearestCount = 0;
    int                    sameColumn   = 0;
    for (auto const& [coord, payload] : mSubChunkIndex) {
        (void)payload;
        if (coord.dimension == key.dimension && coord.x == key.x && coord.z == key.z) {
            ++sameColumn;
        }
        double const dx   = static_cast<double>(coord.x) - key.x;
        double const dz   = static_cast<double>(coord.z) - key.z;
        double const dist = dx * dx + dz * dz;
        int          slot = nearestCount;
        if (slot > 2) {
            slot = 2;
        }
        if (nearestCount < 3 || dist < nearest[2].dist) {
            while (slot > 0 && dist < nearest[static_cast<std::size_t>(slot - 1)].dist) {
                nearest[static_cast<std::size_t>(slot)] = nearest[static_cast<std::size_t>(slot - 1)];
                --slot;
            }
            nearest[static_cast<std::size_t>(slot)] = NearKey{dist, coord};
            if (nearestCount < 3) {
                ++nearestCount;
            }
        }
    }

    std::string near = "none";
    if (nearestCount > 0) {
        near.clear();
        for (int i = 0; i < nearestCount; ++i) {
            if (i > 0) {
                near += ',';
            }
            auto const& c  = nearest[static_cast<std::size_t>(i)].coord;
            near          += std::to_string(c.dimension) + ":" + std::to_string(c.x) + "," + std::to_string(c.y) + ","
                  + std::to_string(c.z);
        }
    }

    mHost.system().log(
        game::LogLevel::Info,
        std::format(
            "[SubDiag] #{} base=({},{},{}) dim={} firstOff=({},{},{}) key=({},{},{},{}) indexed={} sameColumn={} "
            "nearest=[{}]",
            n,
            decoded.centerX,
            decoded.centerY,
            decoded.centerZ,
            decoded.dimension,
            static_cast<int>(off.dx),
            static_cast<int>(off.dy),
            static_cast<int>(off.dz),
            key.dimension,
            key.x,
            key.y,
            key.z,
            mSubChunkIndex.size(),
            sameColumn,
            near
        )
    );
}

void PacketStreamer::resetSubChunkWaveState(uint64_t currentSubChunkReqCount) noexcept {
    mFallbackSubChunks.clear();
    mSubChunkIndex.clear();
    mAnsweredSubChunks.clear();
    mAnsweredGuard = {};
    mPendingSubChunks.clear();
    mNativeTerrain      = nullptr;
    mNativeTerrainGuard = {};
    mQueuedSubChunkRequests.clear();
    mPendingSubChunkQueue.clear();
    mDeferredSnapshotSubChunkCount = 0;

    mDiscardedSubChunkRequests  = 0;
    mSubChunkLastReqCount       = currentSubChunkReqCount;
    mSubChunkWaveCount          = 0;
    mFallbackSubChunkTimerSec   = 0.0f;
    mFallbackSubChunkWaitSec    = 0.0f;
    mSnapshotLevelChunksDone    = false;
    mSubChunkDecodeFailedLogged = false;
    mSubChunkUnmatchedDiagCount = 0;
}

void PacketStreamer::applySnapshotContext(format::PlaybackSnapshotContext const& ctx) noexcept {
    bool const hasView =
        ctx.hasView && std::isfinite(ctx.viewX) && std::isfinite(ctx.viewY) && std::isfinite(ctx.viewZ);
    bool const hasPos = std::isfinite(ctx.x) && std::isfinite(ctx.y) && std::isfinite(ctx.z);
    // Same rule as ReplayArchiveDispatch: without a view, a position outside the dimension is not a pose.
    bool const plausiblePos = core::camera::snapshotPoseIsPlausible(
        ctx.x,
        ctx.y,
        ctx.z,
        static_cast<float>(ctx.dimensionMinHeight),
        static_cast<float>(ctx.dimensionMaxHeight)
    );
    if (!hasView && (!hasPos || !plausiblePos)) {
        return;
    }

    float const x     = hasView ? ctx.viewX : ctx.x;
    float const y     = hasView ? ctx.viewY : ctx.y;
    float const z     = hasView ? ctx.viewZ : ctx.z;
    float const yaw   = sanitizeAngle(hasView ? ctx.viewYaw : ctx.yaw);
    float const pitch = sanitizePitch(hasView ? ctx.viewPitch : ctx.pitch);
    float const fov   = sanitizeFov(ctx.fov);

    mLatestPose    = keyframe::CameraRenderState{x, y, z, yaw, pitch, 0.0f, fov};
    mHasLatestPose = true;
}

void PacketStreamer::observeRosterMoves(std::span<format::EntityMoveSample const> moves, uint64_t ticket) {
    if (mRosterCheckpoint && !moves.empty()) {
        mRosterCheckpoint->changes.push_back({
            .ticket = ticket,
            .moves  = {moves.begin(), moves.end()}
        });
    }
    mEntityRoster.observeEntityMoves(moves);
}

void PacketStreamer::finishRosterTicket(uint64_t ticket, bool accepted) {
    if (!mRosterCheckpoint || ticket < mRosterCheckpoint->changes.front().ticket) {
        return;
    }
    auto& checkpoint = *mRosterCheckpoint;
    if (!accepted) {
        std::erase_if(checkpoint.changes, [ticket](auto const& change) { return change.ticket == ticket; });
        mEntityRoster      = checkpoint.roster;
        mPlayerUuidChoices = checkpoint.choices;
        for (auto const& change : checkpoint.changes) {
            if (change.moves.empty()) {
                auto const& evt = change.event;
                observeRosterPacket(mEntityRoster, mPlayerUuidChoices, evt.packetId, evt.payload, evt.isLocalPlayer);
            } else {
                mEntityRoster.observeEntityMoves(change.moves);
            }
        }
    }
    if (--checkpoint.pending == 0) {
        mRosterCheckpoint.reset();
    }
}

void PacketStreamer::enqueueFilteredPackets(
    std::span<PacketEvent> events,
    bool                   isInitialSnapshot,
    bool                   deferSubChunks
) {
    auto enqueueOne = [&](PacketEvent& evt) {
        uint64_t ticket = 0;
        using namespace protocol::PacketIds;
        if (isEntitySpawnPacketId(evt.packetId) || evt.packetId == RemoveActor || evt.packetId == PlayerList
            || evt.packetId == StartGame) {
            std::lock_guard rosterLock(mRosterMutex);
            if (shouldInjectReplayPacket(evt.packetId, evt.isSnapshot)) {
                if (!mRosterCheckpoint) {
                    mRosterCheckpoint.emplace(RosterCheckpoint{mEntityRoster, mPlayerUuidChoices, {}, 0});
                }
                ticket = ++mNextRosterTicket;
                ++mRosterCheckpoint->pending;
            }
            if (mRosterCheckpoint) {
                mRosterCheckpoint->changes.push_back({.ticket = ticket, .event = evt, .moves = {}});
            }
            observeRosterPacket(mEntityRoster, mPlayerUuidChoices, evt.packetId, evt.payload, evt.isLocalPlayer);
        }
        std::optional<uint64_t> teleportLocalRuntimeId;
        if (evt.packetId == protocol::PacketIds::AddPlayer) {
            if (auto const header = protocol::parseAddPlayerHeader(evt.payload)) {
                bool const isRecordedLocal =
                    evt.isLocalPlayer || header->runtimeId == protocol::kRecordedPlayerRuntimeId;
                if (isRecordedLocal && mHasLatestPose && std::abs(header->x) < 1e-3f && std::abs(header->z) < 1e-3f
                    && (std::abs(mLatestPose.x) > 1e-3f || std::abs(mLatestPose.z) > 1e-3f)) {
                    teleportLocalRuntimeId = header->runtimeId;
                }
            }
        }

        if (!shouldInjectReplayPacket(evt.packetId, evt.isSnapshot)) {
            return;
        }
        if (evt.packetId == protocol::PacketIds::SubChunkPacket) {
            std::vector<protocol::SubChunkEntryData> parsedEntries;
            if (deferSubChunks) ++mDeferredSnapshotSubChunkCount;
            if (protocol::parseSubChunkPacketEntries(evt.payload, parsedEntries) && !parsedEntries.empty()) {
                {
                    std::lock_guard lifetimeLock(streamerLifetimeMutex);
                    bool            invalidated = false;
                    for (auto const& entry : parsedEntries) {
                        mAnsweredSubChunks.erase(entry.coord);
                        if (mPendingSubChunks.erase(entry.coord)) invalidated = true;
                    }
                    if (invalidated) {
                        // A response is one encoded packet. Release its companions for retry as well.
                        std::erase_if(mPendingSubChunkQueue, [this](QueuedPacket const& packet) {
                            for (auto const& coord : packet.subChunkCoords) {
                                if (mPendingSubChunks.contains(coord)) continue;
                                finishSubChunkResponse(packet, false);
                                return true;
                            }
                            return false;
                        });
                    }
                    for (auto& entry : parsedEntries) {
                        mSubChunkIndex.insert_or_assign(entry.coord, std::move(entry));
                    }
                }
                if (deferSubChunks) {
                    // The cache consumes the original; later request responses are independent packets.
                    if (evt.outcome) evt.outcome->store(PacketTicketState::Indexed, std::memory_order_release);
                    return;
                }
            } else if (deferSubChunks) {
                mFallbackSubChunks.push_back(
                    QueuedPacket{
                        .packetId = evt.packetId,
                        .payload  = std::move(evt.payload),
                        .outcome  = evt.outcome,
                    }
                );
                return;
            }
        }
        evt.postOrderSeq = ++mNextPostOrderSeq;
        mPendingInjectQueue.push_back(
            InternalQueuedPacket{
                .packetId          = evt.packetId,
                .payload           = std::move(evt.payload),
                .isInitialSnapshot = isInitialSnapshot,
                .rosterTicket      = ticket,
                .postOrderSeq      = evt.postOrderSeq,
                .outcome           = evt.outcome,
                .isLocalPlayer     = evt.isLocalPlayer,
                .isConfiguration   = evt.isConfiguration,
            }
        );
        if (isInitialSnapshot) {
            ++mInitialSnapshotRemaining;
        }
        if (teleportLocalRuntimeId.has_value()) {
            format::EntityMoveSample recMove{};
            recMove.actorUniqueId = protocol::kRecordedPlayerUniqueId;
            recMove.x             = mLatestPose.x;
            recMove.y             = mLatestPose.y;
            recMove.z             = mLatestPose.z;
            recMove.pitch         = sanitizePitch(mLatestPose.pitch);
            recMove.yaw           = sanitizeAngle(mLatestPose.yaw);
            recMove.headYaw       = recMove.yaw;
            recMove.bodyYaw       = recMove.yaw;
            recMove.onGround      = true;
            recMove.isPlayer      = true;
            {
                std::lock_guard rosterLock(mRosterMutex);
                observeRosterMoves(std::span<format::EntityMoveSample const>{&recMove, 1}, ticket);
            }
            auto payload = protocol::encodeMovePlayer(
                protocol::MovePlayerSpec{
                    .runtimeId = *teleportLocalRuntimeId,
                    .x         = recMove.x,
                    .y         = recMove.y,
                    .z         = recMove.z,
                    .pitch     = recMove.pitch,
                    .yaw       = recMove.yaw,
                    .headYaw   = recMove.headYaw,
                    .onGround  = recMove.onGround,
                    .tick      = static_cast<uint64_t>(std::max(0, mAppliedTick)),
                    .teleport  = true,
                }
            );
            if (payload.empty()) {
                return;
            }
            mPendingInjectQueue.push_back(
                InternalQueuedPacket{
                    .packetId          = protocol::PacketIds::MovePlayer,
                    .payload           = std::move(payload),
                    .isInitialSnapshot = isInitialSnapshot,
                    .postOrderSeq      = ++mNextPostOrderSeq,
                }
            );
            if (isInitialSnapshot) {
                ++mInitialSnapshotRemaining;
            }
        }
    };

    bool const hasSnapshot =
        isInitialSnapshot || std::ranges::any_of(events, [](PacketEvent const& evt) { return evt.isSnapshot; });

    if (!hasSnapshot && !deferSubChunks) {
        for (auto& evt : events) {
            enqueueOne(evt);
        }
        return;
    }

    auto const isSnapshotDimensionData = [isInitialSnapshot](PacketEvent const& evt) {
        return (isInitialSnapshot || evt.isSnapshot) && evt.packetId == protocol::PacketIds::DimensionDataPacket;
    };

    for (auto& evt : events) {
        if (isSnapshotDimensionData(evt)) {
            enqueueOne(evt);
        }
    }

    if (deferSubChunks) {
        for (auto& evt : events) {
            if (isChunkPacketId(evt.packetId)) {
                enqueueOne(evt);
            }
        }
    }

    auto const isDeferredChunk = [deferSubChunks](PacketEvent const& evt) {
        return deferSubChunks && isChunkPacketId(evt.packetId);
    };

    // PlayerList registers skins before AddPlayer. Actor updates and links need all spawns in place.
    for (auto& evt : events) {
        bool const isSnap = isInitialSnapshot || evt.isSnapshot;
        if (isSnap && !isSnapshotDimensionData(evt) && !isDeferredChunk(evt) && !isEntitySpawnPacketId(evt.packetId)
            && !isPostEntitySpawnSnapshotPacketId(evt.packetId)) {
            enqueueOne(evt);
        }
    }
    for (auto& evt : events) {
        bool const isSnap = isInitialSnapshot || evt.isSnapshot;
        if (isSnap && !isDeferredChunk(evt) && isEntitySpawnPacketId(evt.packetId)) {
            enqueueOne(evt);
        }
    }
    for (auto& evt : events) {
        bool const isSnap = isInitialSnapshot || evt.isSnapshot;
        if (isSnap && !isSnapshotDimensionData(evt) && !isDeferredChunk(evt)
            && isPostEntitySpawnSnapshotPacketId(evt.packetId)) {
            enqueueOne(evt);
        }
    }
    if (!isInitialSnapshot) {
        for (auto& evt : events) {
            if (!evt.isSnapshot && !isDeferredChunk(evt)) {
                enqueueOne(evt);
            }
        }
    }
}

void PacketStreamer::enqueueEntityMoves(
    std::span<format::EntityMoveSample const> moves,
    int                                       tick,
    bool                                      isInitialSnapshot,
    bool                                      snapTeleport
) {
    uint64_t const  tickU64  = static_cast<uint64_t>(std::max(0, tick));
    bool const      teleport = snapTeleport || isInitialSnapshot;
    std::lock_guard rosterLock(mRosterMutex);
    for (auto const& move : moves) {
        if (!std::isfinite(move.x) || !std::isfinite(move.y) || !std::isfinite(move.z)) {
            continue;
        }
        auto const runtimeId = mEntityRoster.resolveRuntimeId(move.actorUniqueId);
        if (!runtimeId.has_value()) {
            continue;
        }
        bool const  isPlayer = move.isPlayer || mEntityRoster.isKnownPlayer(move.actorUniqueId);
        std::string payload;
        if (isPlayer) {
            payload = protocol::encodeMovePlayer(
                protocol::MovePlayerSpec{
                    .runtimeId = *runtimeId,
                    .x         = move.x,
                    .y         = move.y,
                    .z         = move.z,
                    .pitch     = sanitizePitch(move.pitch),
                    .yaw       = sanitizeAngle(move.yaw),
                    .headYaw   = sanitizeAngle(move.headYaw),
                    .onGround  = move.onGround,
                    .tick      = tickU64,
                    .teleport  = teleport,
                }
            );
        } else {
            payload = protocol::encodeMoveAbsoluteActor(
                protocol::MoveAbsoluteActorSpec{
                    .runtimeId = *runtimeId,
                    .x         = move.x,
                    .y         = move.y,
                    .z         = move.z,
                    .pitch     = sanitizePitch(move.pitch),
                    .yaw       = sanitizeAngle(move.yaw),
                    .headYaw   = sanitizeAngle(move.headYaw),
                    .onGround  = move.onGround,
                    .teleport  = teleport,
                }
            );
        }
        if (payload.empty()) {
            continue;
        }

        mPendingInjectQueue.push_back(
            InternalQueuedPacket{
                .packetId = isPlayer ? protocol::PacketIds::MovePlayer : protocol::PacketIds::MoveAbsoluteActor,
                .payload  = std::move(payload),
                .isInitialSnapshot = isInitialSnapshot,
                .postOrderSeq      = ++mNextPostOrderSeq,
            }
        );
        if (isInitialSnapshot) {
            ++mInitialSnapshotRemaining;
        }
    }
}

} // namespace playback::core::replay
