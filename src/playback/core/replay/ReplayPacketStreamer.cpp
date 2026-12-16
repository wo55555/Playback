#include "playback/core/replay/ReplayPacketStreamer.h"

#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/replay/ReplayDimensionState.h"
#include "playback/core/replay/ReplayPacketPolicy.h"
#include "playback/core/replay/ReplayTypes.h"
#include "playback/ports/PacketCodec.h"
#include "playback/ports/PlatformHost.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <iterator>
#include <system_error>
#include <unordered_set>
#include <utility>

namespace playback::core::replay {

namespace {

// Serialize callback access to the streamer with teardown. Never hold this across runtime injection.
std::mutex streamerLifetimeMutex;

// Offsets are checked for overflow once, when the request enters the queue.
ports::SubChunkCoord requestCoord(ports::DecodedSubChunkRequest const& req, ports::SubChunkRequestOffset const& off) {
    return {req.dimension, req.centerX + off.dx, req.centerY + off.dy, req.centerZ + off.dz};
}

[[nodiscard]] float sanitizeAngle(float value) noexcept { return std::isfinite(value) ? value : 0.0f; }

[[nodiscard]] float sanitizePitch(float value) noexcept {
    return std::clamp(std::isfinite(value) ? value : 0.0f, -89.9f, 89.9f);
}

[[nodiscard]] float sanitizeFov(float value) noexcept {
    return (std::isfinite(value) && value > 10.0f) ? value : 70.0f;
}

[[nodiscard]] float computeDistance(float ax, float ay, float az, float bx, float by, float bz) noexcept {
    if (!std::isfinite(bx) || !std::isfinite(by) || !std::isfinite(bz)) {
        return 0.0f;
    }
    float const dx   = ax - bx;
    float const dy   = ay - by;
    float const dz   = az - bz;
    float const dist = std::sqrt(dx * dx + dy * dy + dz * dz);
    return std::isfinite(dist) ? dist : 0.0f;
}

} // namespace

ReplayPacketStreamer::ReplayPacketStreamer()
: mAlive(std::make_shared<std::atomic<bool>>(true)),
  mStreamActive(std::make_shared<std::atomic<bool>>(false)),
  mStreamGeneration(std::make_shared<std::atomic<uint64_t>>(1)),
  mInjectInFlight(std::make_shared<std::atomic<int>>(0)) {}

ReplayPacketStreamer::~ReplayPacketStreamer() {
    std::lock_guard lifetimeLock(streamerLifetimeMutex);
    mStreamGeneration->fetch_add(1, std::memory_order_acq_rel);
    mAlive->store(false, std::memory_order_release);
    mStreamActive->store(false, std::memory_order_release);
}

bool ReplayPacketStreamer::shouldInjectReplayPacket(uint16_t packetId) noexcept {
    return shouldInjectReplayPacket(packetId, false);
}

bool ReplayPacketStreamer::shouldInjectReplayPacket(uint16_t packetId, bool isSnapshot) noexcept {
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

bool ReplayPacketStreamer::isChunkPacketId(uint16_t packetId) noexcept {
    using namespace protocol::PacketIds;
    return packetId == FullChunkData || packetId == SubChunkPacket;
}

bool ReplayPacketStreamer::isEntitySpawnPacketId(uint16_t packetId) noexcept {
    using namespace protocol::PacketIds;
    return packetId == AddPlayer || packetId == AddActor || packetId == AddItemActor || packetId == AddPainting;
}

ReplayPacketStreamer::SpawnAndCameraSeed ReplayPacketStreamer::computeSafeSpawnAndInitialCamera(
    std::optional<format::PlaybackSnapshotContext> const& pose
) noexcept {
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
    // ReplaySession.cpp:305 builds BlockPos from the recorded position, and BlockPos floors toward -inf.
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

void ReplayPacketStreamer::beginExternalStream() noexcept {
    mExternalStreamActive = true;
    resetStreamState(true);
}

void ReplayPacketStreamer::endExternalStream() noexcept {
    mExternalStreamActive = false;
    resetStreamState(false);
    clearAcceptedNativeEntities();
}

void ReplayPacketStreamer::resetStreamState(bool streamActive) noexcept {
    mInExternalSnapshot        = false;
    mFirstExternalSnapshotDone = false;
    mExternalSnapshotBuffer.clear();
    resetDimensionScopedState(0);
    mStreamActive->store(streamActive, std::memory_order_release);
    mInitialSnapshotQueued = false;
    mSnapshotOrSeekPrimed  = false;
    mPhase1DoneLogged      = false;
    mAppliedTick           = 0;
    mHasLatestPose         = false;
    mLatestPose            = {};
    resetInjectCounts();
}

bool ReplayPacketStreamer::hasActiveStream() const noexcept { return mExternalStreamActive; }

void ReplayPacketStreamer::beginExternalSnapshot(
    uint64_t                               currentSubChunkReqCount,
    format::PlaybackSnapshotContext const& ctx
) {
    mInExternalSnapshot = true;
    std::vector<int64_t> staleActorIds;
    {
        std::lock_guard lifetimeLock(streamerLifetimeMutex);
        std::lock_guard rosterLock(mRosterMutex);
        clearPendingQueuesLocked();
        staleActorIds = mAcceptedRoster.spawnedEntityUniqueIds();
        mEntityRoster.clear();
        mPlayerUuidChoices.clear();
        mEntityPoses.clear();
    }
    resetSubChunkWaveState(currentSubChunkReqCount);
    for (int64_t uid : staleActorIds) {
        auto payload = ports::packetCodec().encodeRemoveActor(uid);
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

uint64_t ReplayPacketStreamer::currentStreamGeneration() const noexcept {
    return mStreamGeneration->load(std::memory_order_acquire);
}

ReplayPacketStreamer::PacketTicketState
ReplayPacketStreamer::packetTicketState(PacketTicket const& ticket) const noexcept {
    if (!ticket.valid() || ticket.generation != currentStreamGeneration()) return PacketTicketState::Stale;
    return ticket.outcome->load(std::memory_order_acquire);
}

bool ReplayPacketStreamer::isPacketTicketStale(PacketTicket const& ticket) const noexcept {
    return packetTicketState(ticket) == PacketTicketState::Stale;
}

bool ReplayPacketStreamer::isPacketTicketCompleted(PacketTicket const& ticket) const noexcept {
    return packetTicketState(ticket) == PacketTicketState::Completed;
}

std::optional<ReplayPacketStreamer::PacketTicket> ReplayPacketStreamer::pushExternalPacket(
    uint16_t         packetId,
    std::string_view payload,
    bool             isConfiguration,
    bool             isLocalPlayer,
    bool             bulkSeek,
    bool             allowSeekParticles
) {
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

void ReplayPacketStreamer::endExternalSnapshot() {
    if (!mInExternalSnapshot) {
        return;
    }
    bool const isFirst = !mFirstExternalSnapshotDone;
    enqueueFilteredPackets(mExternalSnapshotBuffer, isFirst, /*deferSubChunks=*/true);
    if (isFirst) {
        mInitialSnapshotQueued = true;
    }
    mFirstExternalSnapshotDone = true;
    mInExternalSnapshot        = false;
    mExternalSnapshotBuffer.clear();
    // Requests received while buffering the snapshot can only be resolved against the completed index.
    std::erase_if(mQueuedSubChunkRequests, [this](auto const& req) { return discardUnserviceableRequest(req); });
    ports::logInfo(
        "ReplayPacketStreamer: queued external snapshot packets count={} deferred_subchunks={} indexed_subchunks={}",
        mPendingInjectQueue.size(),
        mDeferredSnapshotSubChunkCount,
        mSubChunkIndex.size()
    );
}

void ReplayPacketStreamer::pushExternalEntityMoves(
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

void ReplayPacketStreamer::setExternalAppliedTick(int tick) noexcept { mAppliedTick = tick; }

bool ReplayPacketStreamer::discardUnserviceableRequest(ports::DecodedSubChunkRequest const& request) {
    if (!mSubChunkIndex.empty() && !request.offsets.empty()) {
        bool indexed = false;
        for (auto const& off : request.offsets) {
            auto const coord = requestCoord(request, off);
            if (!mSubChunkIndex.contains(coord)) continue;
            if (!mAnsweredSubChunks.contains(coord)) return false;
            indexed = true;
        }
        if (!indexed) logUnmatchedSubChunkRequest(request, request.offsets);
    }
    ++mDiscardedSubChunkRequests;
    return true;
}

void ReplayPacketStreamer::queueSubChunkRequest(std::string const& rawReq) {
    if (rawReq.empty() || mQueuedSubChunkRequests.size() >= 512u || (!mInExternalSnapshot && mSubChunkIndex.empty())) {
        ++mDiscardedSubChunkRequests;
        return;
    }
    auto decoded = ports::packetCodec().decodeSubChunkRequestPacket(rawReq);
    if (!decoded) {
        ++mDiscardedSubChunkRequests;
        if (!mSubChunkDecodeFailedLogged) {
            mSubChunkDecodeFailedLogged = true;
            ports::logWarn("ReplayPacketStreamer: failed to decode SubChunkRequestPacket (size={})", rawReq.size());
        }
        return;
    }
    std::erase_if(decoded->offsets, [&](auto const& off) {
        return !std::in_range<int32_t>(int64_t{decoded->centerX} + off.dx)
            || !std::in_range<int32_t>(int64_t{decoded->centerY} + off.dy)
            || !std::in_range<int32_t>(int64_t{decoded->centerZ} + off.dz);
    });
    if (!mInExternalSnapshot && discardUnserviceableRequest(*decoded)) return;
    mQueuedSubChunkRequests.push_back(std::move(*decoded));
}

void ReplayPacketStreamer::tickSubChunkWaves(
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
            ports::logInfo(
                "ReplayPacketStreamer: phase1 levelChunks/snapshot done ok={} fail={} (holding {} subChunk packets, "
                "indexed_subchunks={})",
                static_cast<unsigned long long>(mInjectedOkCount.load(std::memory_order_acquire)),
                static_cast<unsigned long long>(mInjectedFailCount.load(std::memory_order_acquire)),
                mFallbackSubChunks.size(),
                mSubChunkIndex.size()
            );
        }
    }

    if (drainState().phase1Pending) {
        return;
    }

    // Phase 2A: Request-matched, once-per-subchunk response dispatch.
    if (!mSubChunkIndex.empty()) {
        while (!mQueuedSubChunkRequests.empty()) {
            auto decoded = std::move(mQueuedSubChunkRequests.front());
            mQueuedSubChunkRequests.pop_front();
            // Preserve all-air companions in a mixed request, but never emit an entirely unmatched wave.
            std::vector<ports::SubChunkRequestOffset> filteredOffsets;
            filteredOffsets.reserve(decoded.offsets.size());
            for (auto const& off : decoded.offsets) {
                if (mAnsweredSubChunks.insert(requestCoord(decoded, off)).second) {
                    filteredOffsets.push_back(off);
                }
            }
            if (filteredOffsets.empty()) {
                ++mDiscardedSubChunkRequests;
                continue;
            }

            std::size_t matchedCount = 0;
            std::size_t allAirCount  = 0;
            std::string response     = ports::packetCodec().encodeSubChunkResponsePacket(
                decoded.dimension,
                decoded.centerX,
                decoded.centerY,
                decoded.centerZ,
                filteredOffsets,
                mSubChunkIndex,
                &matchedCount,
                &allAirCount
            );
            if (response.empty() || matchedCount == 0) {
                ++mDiscardedSubChunkRequests;
                for (auto const& off : filteredOffsets) {
                    mAnsweredSubChunks.erase(requestCoord(decoded, off));
                }
                continue;
            }
            mPendingSubChunkQueue.push_back(QueuedPacket{protocol::PacketIds::SubChunkPacket, std::move(response)});
            ++mSubChunkWaveCount;
            if (mSubChunkWaveCount <= 8 || (mSubChunkWaveCount % 20) == 0) {
                ports::logInfo(
                    "ReplayPacketStreamer: answered SubChunkRequest wave={} reqOffsets={} matched={} emptyAir={} "
                    "(totalAnswered={})",
                    mSubChunkWaveCount,
                    filteredOffsets.size(),
                    matchedCount,
                    allAirCount,
                    mAnsweredSubChunks.size()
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
            ports::logInfo(
                "ReplayPacketStreamer: fallback subChunk dispatch once (reqCount={}, packets={})",
                static_cast<unsigned long long>(currentSubChunkReqCount),
                mFallbackSubChunks.size()
            );
            mFallbackSubChunks.clear();
        }
    }
}

void ReplayPacketStreamer::clearPendingQueues() noexcept {
    std::lock_guard lifetimeLock(streamerLifetimeMutex);
    std::lock_guard rosterLock(mRosterMutex);
    clearPendingQueuesLocked();
    mEntityRoster      = mAcceptedRoster;
    mPlayerUuidChoices = mAcceptedPlayerUuidChoices;
}

void ReplayPacketStreamer::clearPendingQueuesLocked() noexcept {
    mStreamGeneration->fetch_add(1, std::memory_order_acq_rel);
    mNextPostOrderSeq = 0;
    mExternalSnapshotBuffer.clear();
    mRosterCheckpoint.reset();
    mPendingInjectQueue.clear();
    mQueuedSubChunkRequests.clear();
    mPendingSubChunkQueue.clear();
    mFallbackSubChunks.clear();
    mDeferredSnapshotSubChunkCount = 0;
    mInitialSnapshotRemaining      = 0;
}

uint64_t ReplayPacketStreamer::bindingRevision() const noexcept {
    std::lock_guard rosterLock(mRosterMutex);
    // Both counters advance even on clear and assignment (including checkpoint rollback).
    return mEntityRoster.bindingRevision() + mAcceptedRoster.bindingRevision();
}

void ReplayPacketStreamer::clearAcceptedNativeEntities() noexcept {
    std::lock_guard rosterLock(mRosterMutex);
    ++mNativeWorldGeneration;
    mAcceptedRoster.clear();
    mAcceptedPlayerUuidChoices.clear();
}

void ReplayPacketStreamer::resetDimensionScopedState(uint64_t currentSubChunkReqCount) noexcept {
    resetSubChunkWaveState(currentSubChunkReqCount);
    {
        std::lock_guard lifetimeLock(streamerLifetimeMutex);
        std::lock_guard rosterLock(mRosterMutex);
        clearPendingQueuesLocked();
        mEntityPoses.clear();
        mEntityRoster.clear();
        mPlayerUuidChoices.clear();
    }
}

std::vector<ReplayPacketStreamer::QueuedPacket>
ReplayPacketStreamer::popNextInjectBatch(std::size_t maxNormal, std::size_t maxSubChunk) {
    auto batch = takeInjectBatch(maxNormal, maxSubChunk);
    // A raw dequeue has no native acknowledgement path.
    std::lock_guard rosterLock(mRosterMutex);
    for (auto const& packet : batch) {
        if (packet.rosterTicket) finishRosterTicket(packet.rosterTicket, false);
        if (packet.outcome) packet.outcome->store(PacketTicketState::Rejected, std::memory_order_release);
    }
    return batch;
}

std::vector<ReplayPacketStreamer::QueuedPacket>
ReplayPacketStreamer::takeInjectBatch(std::size_t maxNormal, std::size_t maxSubChunk) {
    std::vector<QueuedPacket> batch;
    if (!mPendingInjectQueue.empty()) {
        std::size_t const count = std::min(maxNormal, mPendingInjectQueue.size());
        batch.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            auto item = std::move(mPendingInjectQueue.front());
            mPendingInjectQueue.pop_front();
            if (item.isInitialSnapshot && mInitialSnapshotRemaining > 0) {
                --mInitialSnapshotRemaining;
            }
            batch.push_back(
                QueuedPacket{
                    .packetId      = item.packetId,
                    .payload       = std::move(item.payload),
                    .postOrderSeq  = item.postOrderSeq,
                    .outcome       = std::move(item.outcome),
                    .rosterTicket  = item.rosterTicket,
                    .isLocalPlayer = item.isLocalPlayer,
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

void ReplayPacketStreamer::dispatchInjectBatch(ports::IGameRuntime& runtime, bool canInject) {
    if (!canInject || !hasActiveStream()) {
        return;
    }
    if (mInjectInFlight->load(std::memory_order_acquire) >= kMaxInjectInFlight) {
        return;
    }

    auto batch = takeInjectBatch(kDefaultMaxNormalBatch, kDefaultMaxSubChunkBatch);
    if (batch.empty()) {
        return;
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
    struct Dispatch {
        std::vector<QueuedPacket> packets;
        std::size_t               next{0};
    };
    auto pending = std::make_shared<Dispatch>(Dispatch{std::move(batch)});
    auto completion =
        std::make_shared<ports::GameThreadOnceGuard>([this, alive, streamGeneration, generation, pending, inFlight] {
            std::lock_guard lifetimeLock(streamerLifetimeMutex);
            if (alive->load(std::memory_order_acquire)
                && streamGeneration->load(std::memory_order_acquire) == generation
                && pending->next < pending->packets.size()) {
                std::lock_guard rosterLock(mRosterMutex);
                for (; pending->next < pending->packets.size(); ++pending->next) {
                    auto const& pkt = pending->packets[pending->next];
                    if (pkt.rosterTicket) finishRosterTicket(pkt.rosterTicket, false);
                    if (pkt.outcome) pkt.outcome->store(PacketTicketState::Rejected, std::memory_order_release);
                }
            }
            inFlight->fetch_sub(1, std::memory_order_acq_rel);
        });
    inFlight->fetch_add(1, std::memory_order_acq_rel);

    runtime.enqueueGameThread([this,
                               &runtime,
                               alive            = std::move(alive),
                               streamActive     = std::move(streamActive),
                               streamGeneration = std::move(streamGeneration),
                               generation,
                               worldGeneration,
                               completion = std::move(completion),
                               pending    = std::move(pending)]() mutable {
        auto const streamIsStale = [&] {
            return !alive->load(std::memory_order_acquire) || !streamActive->load(std::memory_order_acquire)
                || streamGeneration->load(std::memory_order_acquire) != generation;
        };
        for (; pending->next < pending->packets.size(); ++pending->next) {
            auto const& pkt = pending->packets[pending->next];
            if (streamIsStale()) {
                break;
            }
            bool const      accepted = runtime.injectPacketOnGameThread(pkt.packetId, pkt.payload);
            std::lock_guard lifetimeLock(streamerLifetimeMutex);
            if (!alive->load(std::memory_order_acquire)) break;
            if (pkt.rosterTicket) {
                std::lock_guard rosterLock(mRosterMutex);
                // Cancellation can race the native call. Its side effects still belong to this world.
                if (accepted && worldGeneration == mNativeWorldGeneration) {
                    observeReplayRosterPacket(
                        mAcceptedRoster,
                        mAcceptedPlayerUuidChoices,
                        pkt.packetId,
                        pkt.payload,
                        pkt.isLocalPlayer
                    );
                    if (pkt.packetId == protocol::PacketIds::RemoveActor) {
                        if (auto uid = ports::packetCodec().parseRemoveActorUniqueId(pkt.payload)) {
                            mEntityPoses.erase(*uid);
                        }
                    }
                }
                if (!streamIsStale()) finishRosterTicket(pkt.rosterTicket, accepted);
            }
            if (streamIsStale()) break;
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
        completion->finish();
    });
}

std::size_t ReplayPacketStreamer::pendingNormalCount() const noexcept { return mPendingInjectQueue.size(); }

std::size_t ReplayPacketStreamer::pendingSubChunkCount() const noexcept { return mPendingSubChunkQueue.size(); }

ReplayPacketStreamer::DrainState ReplayPacketStreamer::drainState() const noexcept {
    return {
        .phase1Pending                 = mInExternalSnapshot || (mSnapshotOrSeekPrimed && !mSnapshotLevelChunksDone),
        .queuedSubChunkRequestsPending = !mSubChunkIndex.empty() && !mQueuedSubChunkRequests.empty(),
        .injectionQueuePending         = !mPendingInjectQueue.empty() || !mPendingSubChunkQueue.empty()
                              || !mFallbackSubChunks.empty() || mInjectInFlight->load(std::memory_order_acquire) != 0,
    };
}

bool ReplayPacketStreamer::hasPendingWork() const noexcept { return drainState().anyPending(); }

bool ReplayPacketStreamer::isSettled() const noexcept { return !hasPendingWork(); }

uint64_t ReplayPacketStreamer::discardedSubChunkRequestCount() const noexcept { return mDiscardedSubChunkRequests; }

std::size_t ReplayPacketStreamer::deferredSnapshotSubChunkCount() const noexcept {
    return mDeferredSnapshotSubChunkCount;
}

std::size_t ReplayPacketStreamer::indexedSubChunkCount() const noexcept { return mSubChunkIndex.size(); }

int ReplayPacketStreamer::subChunkWaveCount() const noexcept { return mSubChunkWaveCount; }

bool ReplayPacketStreamer::isInitialSnapshotDrained() const noexcept {
    return mInitialSnapshotQueued && mInitialSnapshotRemaining == 0 && isSettled();
}

int ReplayPacketStreamer::appliedTick() const noexcept { return mAppliedTick; }

uint64_t ReplayPacketStreamer::injectedOkCount() const noexcept {
    return mInjectedOkCount.load(std::memory_order_acquire);
}

uint64_t ReplayPacketStreamer::injectedFailCount() const noexcept {
    return mInjectedFailCount.load(std::memory_order_acquire);
}

void ReplayPacketStreamer::resetInjectCounts() noexcept {
    mInjectedOkCount.store(0, std::memory_order_release);
    mInjectedFailCount.store(0, std::memory_order_release);
}

std::optional<keyframe::CameraRenderState> ReplayPacketStreamer::sampleEntityAnchor(std::string_view subject) const {
    if (subject.empty()) {
        if (mHasLatestPose) {
            return mLatestPose;
        }
        std::lock_guard rosterLock(mRosterMutex);
        if (auto const it = mEntityPoses.find(protocol::kRecordedPlayerUniqueId); it != mEntityPoses.end()) {
            return it->second.anchorPose;
        }
    } else if (auto const rawId = resolveSubjectRawId(subject)) {
        std::lock_guard rosterLock(mRosterMutex);
        if (auto const it = mEntityPoses.find(*rawId); it != mEntityPoses.end()) {
            return it->second.anchorPose;
        }
        if (*rawId == protocol::kRecordedPlayerUniqueId && mHasLatestPose) {
            return mLatestPose;
        }
    }

    std::vector<ports::WorldEntitySnapshot> worldEntities;
    {
        std::lock_guard rosterLock(mRosterMutex);
        worldEntities = mEntityRoster.toWorldEntities();
    }
    for (auto const& snap : worldEntities) {
        if (subject.empty() ? snap.recorder : (snap.choice == subject)) {
            float const eyeOffset = snap.player ? core::camera::kPlayerEyeHeight : core::camera::kDefaultMobEyeHeight;
            return keyframe::CameraRenderState{
                snap.x,
                snap.y + eyeOffset,
                snap.z,
                0.0f,
                0.0f,
                0.0f,
                70.0f,
            };
        }
    }
    return std::nullopt;
}

std::optional<int64_t> ReplayPacketStreamer::resolveSubjectRawId(std::string_view choice) const {
    if (choice.empty()) {
        if (hasActiveStream()) {
            return protocol::kRecordedPlayerUniqueId;
        }
        return std::nullopt;
    }
    if (auto const parsed = parseEntityChoice(choice)) {
        return *parsed;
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

std::vector<ports::WorldEntitySnapshot> ReplayPacketStreamer::snapshotWorldEntities() const {
    std::lock_guard rosterLock(mRosterMutex);
    return mEntityRoster.toWorldEntities();
}

std::vector<ports::ReplayPlayerInfo> ReplayPacketStreamer::replayPlayers() const {
    std::vector<ports::ReplayPlayerInfo> out;
    if (!hasActiveStream()) {
        return out;
    }

    std::vector<ports::WorldEntitySnapshot> worldEntities;
    {
        std::lock_guard rosterLock(mRosterMutex);
        worldEntities = mEntityRoster.toWorldEntities();
    }
    std::unordered_set<int64_t>          seenIds;
    bool                                 hasRecorder = false;
    std::vector<ports::ReplayPlayerInfo> others;

    for (auto const& snap : worldEntities) {
        if (!snap.player) {
            continue;
        }
        if (snap.recorder) {
            hasRecorder = true;
            seenIds.insert(protocol::kRecordedPlayerUniqueId);
            out.push_back(
                ports::ReplayPlayerInfo{
                    .uuid     = {},
                    .name     = snap.label.empty() ? std::string("Recorder") : snap.label,
                    .recorder = true,
                    .present  = true,
                }
            );
            continue;
        }
        if (auto const rawId = resolveSubjectRawId(snap.choice)) {
            seenIds.insert(*rawId);
        }
        others.push_back(
            ports::ReplayPlayerInfo{
                .uuid     = snap.choice,
                .name     = snap.label,
                .recorder = false,
                .present  = true,
            }
        );
    }

    if (!hasRecorder && mHasLatestPose) {
        out.insert(
            out.begin(),
            ports::ReplayPlayerInfo{
                .uuid     = {},
                .name     = "Recorder",
                .recorder = true,
                .present  = true,
            }
        );
    }

    std::lock_guard rosterLock(mRosterMutex);
    for (auto const& [actorId, tracked] : mEntityPoses) {
        if (!tracked.isPlayer || actorId == protocol::kRecordedPlayerUniqueId || seenIds.contains(actorId)) {
            continue;
        }
        others.push_back(
            ports::ReplayPlayerInfo{
                .uuid     = makeEntityChoice(actorId),
                .name     = "Player #" + std::to_string(actorId),
                .recorder = false,
                .present  = true,
            }
        );
    }
    std::sort(others.begin(), others.end(), [](ports::ReplayPlayerInfo const& a, ports::ReplayPlayerInfo const& b) {
        return a.name < b.name;
    });
    out.insert(out.end(), std::make_move_iterator(others.begin()), std::make_move_iterator(others.end()));
    return out;
}

std::vector<ports::ReplayEntityInfo> ReplayPacketStreamer::replayEntities(float camX, float camY, float camZ) const {
    std::vector<ports::ReplayEntityInfo> out;
    if (!hasActiveStream()) {
        return out;
    }

    std::vector<ports::WorldEntitySnapshot> worldEntities;
    {
        std::lock_guard rosterLock(mRosterMutex);
        worldEntities = mEntityRoster.toWorldEntities();
    }
    std::unordered_set<int64_t> seenIds;
    bool                        hasRecorder = false;

    out.reserve(worldEntities.size() + 1);
    for (auto const& snap : worldEntities) {
        if (snap.recorder) {
            hasRecorder = true;
            seenIds.insert(protocol::kRecordedPlayerUniqueId);
        } else if (auto const rawId = resolveSubjectRawId(snap.choice)) {
            seenIds.insert(*rawId);
        }
        float const y = snap.y;
        out.push_back(
            ports::ReplayEntityInfo{
                .choice   = snap.choice,
                .label    = snap.label,
                .filter   = snap.filter,
                .x        = snap.x,
                .y        = y,
                .z        = snap.z,
                .height   = snap.height,
                .distance = computeDistance(snap.x, y, snap.z, camX, camY, camZ),
                .recorder = snap.recorder,
                .player   = snap.player,
                .mob      = snap.mob,
            }
        );
    }

    if (!hasRecorder && mHasLatestPose) {
        float const recY = mLatestPose.y - core::camera::kPlayerEyeHeight;
        out.push_back(
            ports::ReplayEntityInfo{
                .choice   = {},
                .label    = "Recorder",
                .filter   = 0,
                .x        = mLatestPose.x,
                .y        = recY,
                .z        = mLatestPose.z,
                .height   = 1.8f,
                .distance = computeDistance(mLatestPose.x, recY, mLatestPose.z, camX, camY, camZ),
                .recorder = true,
                .player   = true,
                .mob      = false,
            }
        );
    }

    std::lock_guard rosterLock(mRosterMutex);
    for (auto const& [actorId, tracked] : mEntityPoses) {
        if (actorId == protocol::kRecordedPlayerUniqueId || seenIds.contains(actorId)) {
            continue;
        }
        float const y = tracked.isPlayer ? (tracked.y - core::camera::kPlayerEyeHeight) : tracked.y;
        out.push_back(
            ports::ReplayEntityInfo{
                .choice   = makeEntityChoice(actorId),
                .label    = (tracked.isPlayer ? "Player #" : "Entity #") + std::to_string(actorId),
                .filter   = 0,
                .x        = tracked.x,
                .y        = y,
                .z        = tracked.z,
                .height   = tracked.isPlayer ? 1.8f : 1.5f,
                .distance = computeDistance(tracked.x, y, tracked.z, camX, camY, camZ),
                .recorder = false,
                .player   = tracked.isPlayer,
                .mob      = !tracked.isPlayer,
            }
        );
    }

    std::sort(out.begin(), out.end(), [](ports::ReplayEntityInfo const& a, ports::ReplayEntityInfo const& b) {
        return a.distance < b.distance;
    });
    return out;
}

void ReplayPacketStreamer::logUnmatchedSubChunkRequest(
    ports::DecodedSubChunkRequest const&             decoded,
    std::vector<ports::SubChunkRequestOffset> const& offsets
) {
    int const n = ++mSubChunkUnmatchedDiagCount;
    if (n > 3 && (n % 50) != 0) {
        return;
    }

    auto const& off = offsets.front();
    auto const  key = requestCoord(decoded, off);

    struct NearKey {
        double               dist{};
        ports::SubChunkCoord coord{};
    };
    std::array<NearKey, 3> nearest{};
    int                    nearestCount = 0;
    int                    sameColumn   = 0;
    for (auto const& [coord, payload] : mSubChunkIndex) {
        (void)payload;
        if (coord.dimension == key.dimension && coord.x == key.x && coord.z == key.z) {
            ++sameColumn;
        }
        double const  dx   = static_cast<double>(coord.x) - key.x;
        double const  dz   = static_cast<double>(coord.z) - key.z;
        double const  dist = dx * dx + dz * dz;
        int           slot = nearestCount;
        if (slot > 2) {
            slot = 2;
        }
        if (nearestCount < 3 || dist < nearest[2].dist) {
            while (slot > 0 && dist < nearest[slot - 1].dist) {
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

    ports::logInfo(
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
    );
}

void ReplayPacketStreamer::resetSubChunkWaveState(uint64_t currentSubChunkReqCount) noexcept {
    mFallbackSubChunks.clear();
    mSubChunkIndex.clear();
    mAnsweredSubChunks.clear();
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

void ReplayPacketStreamer::applySnapshotContext(format::PlaybackSnapshotContext const& ctx) noexcept {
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

void ReplayPacketStreamer::observeRosterMoves(std::span<format::EntityMoveSample const> moves, uint64_t ticket) {
    if (mRosterCheckpoint && !moves.empty()) {
        mRosterCheckpoint->changes.push_back({
            .ticket = ticket,
            .moves  = {moves.begin(), moves.end()}
        });
    }
    mEntityRoster.observeEntityMoves(moves);
}

void ReplayPacketStreamer::finishRosterTicket(uint64_t ticket, bool accepted) {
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
                observeReplayRosterPacket(
                    mEntityRoster,
                    mPlayerUuidChoices,
                    evt.packetId,
                    evt.payload,
                    evt.isLocalPlayer
                );
            } else {
                mEntityRoster.observeEntityMoves(change.moves);
            }
        }
    }
    if (--checkpoint.pending == 0) {
        mRosterCheckpoint.reset();
    }
}

void observeReplayRosterPacket(
    ReplayEntityRoster&                       roster,
    std::unordered_map<std::string, int64_t>& choices,
    uint16_t                                  packetId,
    std::string_view                          payload,
    bool                                      isLocalPlayer
) {
    // ReplayEntityRoster also decodes simple item/painting spawns and actor removals.
    roster.observePacket(packetId, payload, isLocalPlayer);
    if (packetId == protocol::PacketIds::PlayerList) {
        std::vector<ports::PlayerListEntrySummary> entries;
        if (ports::packetCodec().parsePlayerListEntries(payload, entries)) {
            for (auto const& entry : entries) {
                if (!protocol::isNonZeroUuid(entry.uuid)) {
                    continue;
                }
                auto uuidStr = protocol::formatUuidString(entry.uuid);
                if (entry.isRemove) {
                    if (choices.erase(uuidStr)) roster.bumpBindingRevision();
                } else {
                    auto [it, inserted] = choices.try_emplace(std::move(uuidStr), entry.uniqueId);
                    // A list refresh supersedes runtime fallbacks but never the recorded-local binding.
                    if (!inserted
                        && (it->second == protocol::kRecordedPlayerUniqueId || it->second == entry.uniqueId)) {
                        continue;
                    }
                    it->second = entry.uniqueId;
                    roster.bumpBindingRevision();
                }
            }
        }
    } else if (packetId == protocol::PacketIds::AddPlayer) {
        auto const header = ports::packetCodec().parseAddPlayerHeader(payload);
        if (header && protocol::isNonZeroUuid(header->uuid)) {
            auto       uuidStr  = protocol::formatUuidString(header->uuid);
            bool const local    = isLocalPlayer || header->runtimeId == protocol::kRecordedPlayerRuntimeId;
            auto const uid      = local ? protocol::kRecordedPlayerUniqueId : static_cast<int64_t>(header->runtimeId);
            auto [it, inserted] = choices.try_emplace(std::move(uuidStr), uid);
            if (inserted || (local && it->second != uid)) {
                it->second = uid;
                roster.bumpBindingRevision();
            }
        }
    }
}

void ReplayPacketStreamer::enqueueFilteredPackets(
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
            observeReplayRosterPacket(mEntityRoster, mPlayerUuidChoices, evt.packetId, evt.payload, evt.isLocalPlayer);
        }
        std::optional<uint64_t> teleportLocalRuntimeId;
        if (evt.packetId == protocol::PacketIds::AddPlayer) {
            if (auto const header = ports::packetCodec().parseAddPlayerHeader(evt.payload)) {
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
            std::vector<ports::SubChunkEntryData> parsedEntries;
            if (deferSubChunks) ++mDeferredSnapshotSubChunkCount;
            if (ports::packetCodec().parseSubChunkPacketEntries(evt.payload, parsedEntries) && !parsedEntries.empty()) {
                for (auto& entry : parsedEntries) {
                    mSubChunkIndex.insert_or_assign(entry.coord, std::move(entry));
                }
                if (deferSubChunks) {
                    // The cache consumes the original; later request responses are independent packets.
                    if (evt.outcome) evt.outcome->store(PacketTicketState::Completed, std::memory_order_release);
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
                .payload           = evt.payload,
                .isInitialSnapshot = isInitialSnapshot,
                .rosterTicket      = ticket,
                .postOrderSeq      = evt.postOrderSeq,
                .outcome           = evt.outcome,
                .isLocalPlayer     = evt.isLocalPlayer,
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
            auto payload = ports::packetCodec().encodeMovePlayer(
                ports::MovePlayerSpec{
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

    for (auto& evt : events) {
        bool const isSnap = isInitialSnapshot || evt.isSnapshot;
        if (isSnap && !isSnapshotDimensionData(evt) && !isDeferredChunk(evt) && !isEntitySpawnPacketId(evt.packetId)) {
            enqueueOne(evt);
        }
    }
    for (auto& evt : events) {
        bool const isSnap = isInitialSnapshot || evt.isSnapshot;
        if (isSnap && !isDeferredChunk(evt) && isEntitySpawnPacketId(evt.packetId)) {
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

void ReplayPacketStreamer::enqueueEntityMoves(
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
            payload = ports::packetCodec().encodeMovePlayer(
                ports::MovePlayerSpec{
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
            payload = ports::packetCodec().encodeMoveAbsoluteActor(
                ports::MoveAbsoluteActorSpec{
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
