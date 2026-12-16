#include "playback/core/replay/ReplayPacketStreamer.h"

#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/replay/ReplayDimensionState.h"
#include "playback/core/replay/ReplayPacketPolicy.h"
#include "playback/core/replay/ReplayTypes.h"
#include "playback/ports/PacketCodec.h"
#include "playback/ports/PlatformHost.h"
#include "playback/ports/ZipArchive.h"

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

void setOptionalError(std::string* outError, std::string message) {
    if (outError != nullptr) {
        *outError = std::move(message);
    }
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
  mInjectInFlight(std::make_shared<std::atomic<int>>(0)) {}

ReplayPacketStreamer::~ReplayPacketStreamer() {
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
    return packetId == AddPlayer || packetId == AddActor;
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

bool ReplayPacketStreamer::openArchive(std::filesystem::path const& filePath, std::string* outError) {
    close();
    if (filePath.empty()) {
        setOptionalError(outError, "ReplayPacketStreamer: archive file path is empty");
        return false;
    }

    if (!mArchiveReader.open(ports::zipArchive(), filePath, outError) || !mArchiveReader.isOpen()) {
        close();
        return false;
    }

    mStreamActive->store(true, std::memory_order_release);
    mAppliedTick = 0;

    auto const seed = computeSafeSpawnAndInitialCamera(mArchiveReader.initialContext());
    mLatestPose     = keyframe::CameraRenderState{
        seed.camX,
        seed.camY,
        seed.camZ,
        seed.camYaw,
        seed.camPitch,
        0.0f,
        seed.camFov,
    };
    // The default seed is not a recorded pose. applySnapshotContext promotes a real snapshot position.
    mHasLatestPose = false;
    applySnapshotContext(mArchiveReader.initialContext());
    return true;
}

void ReplayPacketStreamer::close() noexcept {
    mExternalStreamActive = false;
    mArchiveReader.close();
    resetStreamState(false);
}

bool ReplayPacketStreamer::isOpen() const noexcept { return mArchiveReader.isOpen(); }

void ReplayPacketStreamer::beginExternalStream() noexcept {
    mExternalStreamActive = true;
    resetStreamState(true);
}

void ReplayPacketStreamer::endExternalStream() noexcept {
    mExternalStreamActive = false;
    resetStreamState(mArchiveReader.isOpen());
}

void ReplayPacketStreamer::resetStreamState(bool streamActive) noexcept {
    mInExternalSnapshot        = false;
    mFirstExternalSnapshotDone = false;
    mExternalSnapshotBuffer.clear();
    mStreamActive->store(streamActive, std::memory_order_release);
    clearPendingQueues();
    resetSubChunkWaveState(0);
    mInitialSnapshotQueued = false;
    mSnapshotOrSeekPrimed  = false;
    mPhase1DoneLogged      = false;
    mAppliedTick           = 0;
    mHasLatestPose         = false;
    mLatestPose            = {};
    mEntityPoses.clear();
    {
        std::lock_guard rosterLock(mRosterMutex);
        mEntityRoster.clear();
        mPlayerUuidChoices.clear();
    }
    mInjectedOkCount.store(0, std::memory_order_release);
    mInjectedFailCount.store(0, std::memory_order_release);
}

bool ReplayPacketStreamer::hasActiveStream() const noexcept { return isOpen() || mExternalStreamActive; }

void ReplayPacketStreamer::beginExternalSnapshot(
    uint64_t                               currentSubChunkReqCount,
    format::PlaybackSnapshotContext const& ctx
) {
    mInExternalSnapshot = true;
    mExternalSnapshotBuffer.clear();
    clearPendingQueues();
    resetSubChunkWaveState(currentSubChunkReqCount);
    mSnapshotOrSeekPrimed = true;
    mPhase1DoneLogged     = false;
    if (!mFirstExternalSnapshotDone) {
        mInitialSnapshotQueued = false;
        mInjectedOkCount.store(0, std::memory_order_release);
        mInjectedFailCount.store(0, std::memory_order_release);
    }
    applySnapshotContext(ctx);
    mEntityPoses.clear();
    {
        std::lock_guard rosterLock(mRosterMutex);
        mEntityRoster.clear();
        mPlayerUuidChoices.clear();
    }
}

void ReplayPacketStreamer::pushExternalPacket(
    uint16_t         packetId,
    std::string_view payload,
    bool             isConfiguration,
    bool             isLocalPlayer,
    bool             bulkSeek
) {
    if (mInExternalSnapshot) {
        mExternalSnapshotBuffer.push_back(
            format::ReplayPacketEvent{
                .packetId        = packetId,
                .payload         = std::string(payload),
                .isSnapshot      = true,
                .isLocalPlayer   = isLocalPlayer,
                .isConfiguration = isConfiguration,
            }
        );
        return;
    }

    if (bulkSeek && shouldDropPacketDuringSeekCatchUp(packetId, payload)) {
        return;
    }

    std::vector<format::ReplayPacketEvent> singleEvent;
    singleEvent.push_back(
        format::ReplayPacketEvent{
            .packetId        = packetId,
            .payload         = std::string(payload),
            .isSnapshot      = false,
            .isLocalPlayer   = isLocalPlayer,
            .isConfiguration = isConfiguration,
        }
    );
    enqueueFilteredPackets(singleEvent, /*isInitialSnapshot=*/false, /*deferSubChunks=*/false);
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
    ports::logInfo(
        "ReplayPacketStreamer: queued external snapshot packets count={} deferred_subchunks={} indexed_subchunks={}",
        mPendingInjectQueue.size(),
        mSnapshotSubChunks.size(),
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

format::PlaybackMeta const& ReplayPacketStreamer::meta() const noexcept { return mArchiveReader.meta(); }

format::ReplayCompatibilityReport ReplayPacketStreamer::compatibilityReport(int currentProtocolVersion) const {
    format::ReplayCompatibilityReport report{};
    if (!mArchiveReader.isOpen()) {
        report.mode = format::ReplayCompatibilityMode::Incompatible;
        return report;
    }
    auto const& archiveMeta = mArchiveReader.meta();
    if (currentProtocolVersion > 0 && archiveMeta.protocolVersion > 0) {
        report.mode = format::classifyReplayCompatibility(
            archiveMeta.schemaVersion,
            format::PlaybackMeta::SchemaVersion,
            archiveMeta.protocolVersion,
            currentProtocolVersion
        );
    } else {
        report.mode = format::ReplayCompatibilityMode::SameProtocol;
    }
    return report;
}

std::optional<format::PlaybackSnapshotContext> ReplayPacketStreamer::initialCameraPose() const noexcept {
    if (!mArchiveReader.isOpen()) {
        return std::nullopt;
    }
    return mArchiveReader.initialContext();
}

bool ReplayPacketStreamer::primeInitialSnapshot(uint64_t currentSubChunkReqCount, std::string* outError) {
    if (!mArchiveReader.isOpen()) {
        setOptionalError(outError, "ReplayPacketStreamer: archive is not open");
        return false;
    }

    clearPendingQueues();
    resetSubChunkWaveState(currentSubChunkReqCount);
    mInitialSnapshotQueued = false;
    mSnapshotOrSeekPrimed  = true;
    mPhase1DoneLogged      = false;
    mEntityPoses.clear();
    {
        std::lock_guard rosterLock(mRosterMutex);
        mEntityRoster.clear();
        mPlayerUuidChoices.clear();
    }
    mInjectedOkCount.store(0, std::memory_order_release);
    mInjectedFailCount.store(0, std::memory_order_release);

    std::vector<format::ReplayPacketEvent> snapshotPkts;
    format::PlaybackSnapshotContext        snapCtx{};
    if (!mArchiveReader.loadChunkSnapshot(0, snapshotPkts, &snapCtx, outError)) {
        mInitialSnapshotQueued   = true;
        mSnapshotLevelChunksDone = true;
        mPhase1DoneLogged        = true;
        return false;
    }

    applySnapshotContext(snapCtx);
    enqueueFilteredPackets(snapshotPkts, /*isInitialSnapshot=*/true, /*deferSubChunks=*/true);
    mInitialSnapshotQueued = true;
    mAppliedTick           = mArchiveReader.currentTick();
    ports::logInfo(
        "ReplayPacketStreamer: queued phase1 snapshot packets count={} deferred_subchunks={} indexed_subchunks={} "
        "(from {} packets, filtered from {})",
        mPendingInjectQueue.size(),
        mSnapshotSubChunks.size(),
        mSubChunkIndex.size(),
        mSnapshotSubChunks.size(),
        snapshotPkts.size()
    );
    return true;
}

bool ReplayPacketStreamer::seekToTick(int targetTick, uint64_t currentSubChunkReqCount, std::string* outError) {
    if (!mArchiveReader.isOpen()) {
        setOptionalError(outError, "ReplayPacketStreamer: archive is not open");
        return false;
    }

    int const maxTick     = std::max(0, mArchiveReader.totalTicks());
    int const clampedTick = std::clamp(targetTick, 0, maxTick);

    clearPendingQueues();
    resetSubChunkWaveState(currentSubChunkReqCount);
    mSnapshotOrSeekPrimed = true;
    mEntityPoses.clear();
    {
        std::lock_guard rosterLock(mRosterMutex);
        mEntityRoster.clear();
        mPlayerUuidChoices.clear();
    }

    std::vector<format::ReplayPacketEvent> catchupPkts;
    format::PlaybackSnapshotContext        ctx{};
    if (!mArchiveReader.seekToTick(clampedTick, catchupPkts, &ctx, outError)) {
        return false;
    }

    applySnapshotContext(ctx);
    enqueueFilteredPackets(catchupPkts, /*isInitialSnapshot=*/false, /*deferSubChunks=*/true, /*dropSeekCatchUp=*/true);
    mAppliedTick = mArchiveReader.currentTick();

    if (clampedTick > 0 && mHasLatestPose) {
        format::EntityMoveSample recMove{};
        recMove.actorUniqueId = protocol::kRecordedPlayerUniqueId;
        recMove.x             = mLatestPose.x;
        recMove.y             = mLatestPose.y;
        recMove.z             = mLatestPose.z;
        recMove.pitch         = mLatestPose.pitch;
        recMove.yaw           = mLatestPose.yaw;
        recMove.headYaw       = mLatestPose.yaw;
        recMove.bodyYaw       = mLatestPose.yaw;
        recMove.onGround      = true;
        recMove.isPlayer      = true;
        std::vector<format::EntityMoveSample> singleMove{recMove};
        {
            std::lock_guard rosterLock(mRosterMutex);
            observeRosterMoves(singleMove);
        }
        enqueueEntityMoves(singleMove, mAppliedTick, /*isInitialSnapshot=*/false, /*snapTeleport=*/true);
    }
    return true;
}

int ReplayPacketStreamer::stepTicks(int steps, bool wrappedToStart, uint64_t currentSubChunkReqCount) {
    if (!mArchiveReader.isOpen()) {
        return mAppliedTick;
    }

    if (wrappedToStart) {
        std::string seekErr;
        if (!seekToTick(0, currentSubChunkReqCount, &seekErr)) {
            ports::logWarn(
                "ReplayPacketStreamer: wrap seekToTick(0) failed: {}",
                seekErr.empty() ? "unknown error" : seekErr
            );
            return mAppliedTick;
        }
    }

    int const                                clampedSteps = std::max(0, steps);
    std::vector<format::EntityMoveSample>    latestMoves;
    std::unordered_map<int64_t, std::size_t> latestMoveIndexByActor;
    int                                      lastMoveTick = mAppliedTick;

    for (int i = 0; i < clampedSteps; ++i) {
        format::ReplayTickBatch tickBatch;
        bool                    reachedEnd = false;
        std::string             readErr;
        if (!mArchiveReader.readNextTick(tickBatch, reachedEnd, &readErr)) {
            ports::logWarn(
                "ReplayPacketStreamer: readNextTick failed at tick {}: {}",
                mAppliedTick,
                readErr.empty() ? "unknown error" : readErr
            );
            break;
        }
        if (reachedEnd) {
            break;
        }
        applyTickPose(tickBatch);
        enqueueFilteredPackets(tickBatch.packets, /*isInitialSnapshot=*/false, /*deferSubChunks=*/false);
        mAppliedTick = mArchiveReader.currentTick();
        lastMoveTick = tickBatch.tickIndex;

        if (clampedSteps == 1) {
            enqueueEntityMoves(
                tickBatch.entityMoves,
                tickBatch.tickIndex,
                /*isInitialSnapshot=*/false,
                /*snapTeleport=*/false
            );
        } else {
            for (auto const& move : tickBatch.entityMoves) {
                if (auto const it = latestMoveIndexByActor.find(move.actorUniqueId);
                    it != latestMoveIndexByActor.end()) {
                    latestMoves[it->second] = move;
                } else {
                    latestMoveIndexByActor.emplace(move.actorUniqueId, latestMoves.size());
                    latestMoves.push_back(move);
                }
            }
        }
    }

    if (clampedSteps > 1 && !latestMoves.empty()) {
        enqueueEntityMoves(latestMoves, lastMoveTick, /*isInitialSnapshot=*/false, /*snapTeleport=*/true);
    }

    return mAppliedTick;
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
        if (!rawReq.empty() && mQueuedSubChunkRequests.size() < 512u) {
            mQueuedSubChunkRequests.push_back(rawReq);
        }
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
                mSnapshotSubChunks.size(),
                mSubChunkIndex.size()
            );
        }
    }

    if (!mSnapshotLevelChunksDone) {
        return;
    }

    // Phase 2A: Request-matched, once-per-subchunk response dispatch.
    if (!mSubChunkIndex.empty()) {
        while (!mQueuedSubChunkRequests.empty()) {
            std::string rawReq = std::move(mQueuedSubChunkRequests.front());
            mQueuedSubChunkRequests.pop_front();

            auto const decoded = ports::packetCodec().decodeSubChunkRequestPacket(rawReq);
            if (!decoded) {
                if (!mSubChunkDecodeFailedLogged) {
                    mSubChunkDecodeFailedLogged = true;
                    ports::logWarn(
                        "ReplayPacketStreamer: failed to decode SubChunkRequestPacket (size={})",
                        rawReq.size()
                    );
                }
                continue;
            }
            if (decoded->offsets.empty()) {
                continue;
            }

            auto const coordFor = [&](ports::SubChunkRequestOffset const& off) {
                return ports::SubChunkCoord{
                    .dimension = decoded->dimension,
                    .x         = static_cast<int32_t>(static_cast<int64_t>(decoded->centerX) + off.dx),
                    .y         = static_cast<int32_t>(static_cast<int64_t>(decoded->centerY) + off.dy),
                    .z         = static_cast<int32_t>(static_cast<int64_t>(decoded->centerZ) + off.dz),
                };
            };
            std::vector<ports::SubChunkRequestOffset> filteredOffsets;
            filteredOffsets.reserve(decoded->offsets.size());
            for (auto const& off : decoded->offsets) {
                if (mAnsweredSubChunks.insert(coordFor(off)).second) {
                    filteredOffsets.push_back(off);
                }
            }
            if (filteredOffsets.empty()) {
                continue;
            }

            std::size_t matchedCount = 0;
            std::size_t allAirCount  = 0;
            std::string response     = ports::packetCodec().encodeSubChunkResponsePacket(
                decoded->dimension,
                decoded->centerX,
                decoded->centerY,
                decoded->centerZ,
                filteredOffsets,
                mSubChunkIndex,
                &matchedCount,
                &allAirCount
            );
            if (response.empty()) {
                for (auto const& off : filteredOffsets) {
                    mAnsweredSubChunks.erase(coordFor(off));
                }
                continue;
            }
            if (matchedCount == 0) {
                logUnmatchedSubChunkRequest(*decoded, filteredOffsets);
            }
            mPendingSubChunkQueue.push_back(std::move(response));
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
        return;
    }

    // Phase 2B: Fallback ONLY when subchunk packets could not be indexed (legacy/unparseable format).
    // Wait >= 1.5s after requests stabilize, then inject deferred packets ONCE without re-blasting.
    if (!mSnapshotSubChunks.empty() && !mFallbackSubChunkDispatched) {
        mQueuedSubChunkRequests.clear();
        if (currentSubChunkReqCount != mSubChunkLastReqCount) {
            mSubChunkLastReqCount     = currentSubChunkReqCount;
            mFallbackSubChunkTimerSec = 0.0f;
        } else {
            mFallbackSubChunkTimerSec += dt;
        }

        if (mPendingInjectQueue.empty() && mPendingSubChunkQueue.empty()
            && mInjectInFlight->load(std::memory_order_acquire) == 0 && mFallbackSubChunkTimerSec >= 1.5f) {
            mFallbackSubChunkDispatched = true;
            ++mSubChunkWaveCount;
            for (auto const& payload : mSnapshotSubChunks) {
                mPendingSubChunkQueue.push_back(payload);
            }
            ports::logInfo(
                "ReplayPacketStreamer: fallback subChunk dispatch once (reqCount={}, packets={})",
                static_cast<unsigned long long>(currentSubChunkReqCount),
                mSnapshotSubChunks.size()
            );
        }
    }
}

void ReplayPacketStreamer::clearPendingQueues() noexcept {
    std::lock_guard rosterLock(mRosterMutex);
    mRosterCheckpoint.reset();
    mPendingInjectQueue.clear();
    mPendingSubChunkQueue.clear();
    mSnapshotSubChunks.clear();
    mInitialSnapshotRemaining = 0;
}

std::vector<ReplayPacketStreamer::QueuedPacket>
ReplayPacketStreamer::popNextInjectBatch(std::size_t maxNormal, std::size_t maxSubChunk) {
    return takeInjectBatch(maxNormal, maxSubChunk, nullptr);
}

std::vector<ReplayPacketStreamer::QueuedPacket> ReplayPacketStreamer::takeInjectBatch(
    std::size_t maxNormal, std::size_t maxSubChunk, std::vector<uint64_t>* tickets
) {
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
            if (item.rosterTicket) {
                if (tickets) {
                    tickets->resize(count);
                    (*tickets)[i] = item.rosterTicket;
                } else {
                    finishRosterTicket(item.rosterTicket, true);
                }
            }
            batch.push_back(QueuedPacket{.packetId = item.packetId, .payload = std::move(item.payload)});
        }
    } else if (!mPendingSubChunkQueue.empty()) {
        std::size_t const count = std::min(maxSubChunk, mPendingSubChunkQueue.size());
        batch.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            batch.push_back(
                QueuedPacket{
                    .packetId = protocol::PacketIds::SubChunkPacket,
                    .payload  = std::move(mPendingSubChunkQueue.front()),
                }
            );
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

    std::vector<uint64_t> tickets;
    auto batch = takeInjectBatch(kDefaultMaxNormalBatch, kDefaultMaxSubChunkBatch, &tickets);
    if (batch.empty()) {
        return;
    }

    auto alive        = mAlive;
    auto streamActive = mStreamActive;
    auto inFlight     = mInjectInFlight;
    inFlight->fetch_add(1, std::memory_order_acq_rel);

    runtime.enqueueGameThread([this,
                               &runtime,
                               alive        = std::move(alive),
                               streamActive = std::move(streamActive),
                               inFlight     = std::move(inFlight),
                               tickets      = std::move(tickets),
                               batch        = std::move(batch)]() mutable {
        struct InFlightGuard {
            std::shared_ptr<std::atomic<int>> counter;
            ~InFlightGuard() {
                if (counter) {
                    counter->fetch_sub(1, std::memory_order_acq_rel);
                }
            }
        } guard{std::move(inFlight)};

        if (!alive->load(std::memory_order_acquire)) {
            return;
        }
        for (std::size_t i = 0; i < batch.size(); ++i) {
            auto const& pkt = batch[i];
            if (!streamActive->load(std::memory_order_acquire)) {
                break;
            }
            bool const accepted = runtime.injectPacketOnGameThread(pkt.packetId, pkt.payload);
            if (!tickets.empty() && tickets[i]) {
                finishRosterTicket(tickets[i], accepted);
            }
            if (accepted) {
                mInjectedOkCount.fetch_add(1, std::memory_order_relaxed);
            } else {
                mInjectedFailCount.fetch_add(1, std::memory_order_relaxed);
            }
        }
    });
}

std::size_t ReplayPacketStreamer::pendingNormalCount() const noexcept { return mPendingInjectQueue.size(); }

std::size_t ReplayPacketStreamer::pendingSubChunkCount() const noexcept { return mPendingSubChunkQueue.size(); }

bool ReplayPacketStreamer::isSettled() const noexcept {
    return mPendingInjectQueue.empty() && mPendingSubChunkQueue.empty()
        && mInjectInFlight->load(std::memory_order_acquire) == 0;
}

std::size_t ReplayPacketStreamer::deferredSnapshotSubChunkCount() const noexcept { return mSnapshotSubChunks.size(); }

std::size_t ReplayPacketStreamer::indexedSubChunkCount() const noexcept { return mSubChunkIndex.size(); }

int ReplayPacketStreamer::subChunkWaveCount() const noexcept { return mSubChunkWaveCount; }

bool ReplayPacketStreamer::isInitialSnapshotDrained() const noexcept {
    return mInitialSnapshotQueued && mInitialSnapshotRemaining == 0;
}

int ReplayPacketStreamer::appliedTick() const noexcept { return mAppliedTick; }

int ReplayPacketStreamer::totalTicks() const noexcept { return mArchiveReader.totalTicks(); }

uint64_t ReplayPacketStreamer::injectedOkCount() const noexcept {
    return mInjectedOkCount.load(std::memory_order_acquire);
}

uint64_t ReplayPacketStreamer::injectedFailCount() const noexcept {
    return mInjectedFailCount.load(std::memory_order_acquire);
}

std::optional<keyframe::CameraRenderState> ReplayPacketStreamer::sampleEntityAnchor(std::string_view subject) const {
    if (subject.empty()) {
        if (mHasLatestPose) {
            return mLatestPose;
        }
        if (auto const it = mEntityPoses.find(protocol::kRecordedPlayerUniqueId); it != mEntityPoses.end()) {
            return it->second.anchorPose;
        }
    } else if (auto const rawId = resolveSubjectRawId(subject)) {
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

    out.reserve(worldEntities.size() + mEntityPoses.size() + 1);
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

    auto const&                   off = offsets.front();
    ports::SubChunkCoord const key{
        .dimension = decoded.dimension,
        .x         = static_cast<int32_t>(static_cast<int64_t>(decoded.centerX) + off.dx),
        .y         = static_cast<int32_t>(static_cast<int64_t>(decoded.centerY) + off.dy),
        .z         = static_cast<int32_t>(static_cast<int64_t>(decoded.centerZ) + off.dz),
    };

    struct NearKey {
        int64_t              dist{};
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
        int64_t const dx   = static_cast<int64_t>(coord.x) - key.x;
        int64_t const dz   = static_cast<int64_t>(coord.z) - key.z;
        int64_t const dist = dx * dx + dz * dz;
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
    mSnapshotSubChunks.clear();
    mSubChunkIndex.clear();
    mAnsweredSubChunks.clear();
    mQueuedSubChunkRequests.clear();
    mPendingSubChunkQueue.clear();
    mSubChunkLastReqCount       = currentSubChunkReqCount;
    mSubChunkWaveCount          = 0;
    mFallbackSubChunkTimerSec   = 0.0f;
    mFallbackSubChunkDispatched = false;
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

void ReplayPacketStreamer::applyTickPose(format::ReplayTickBatch const& batch) {
    bool const hasViewPose = batch.localCamera.has_value() && batch.localCamera->hasView
                          && std::isfinite(batch.localCamera->viewX) && std::isfinite(batch.localCamera->viewY)
                          && std::isfinite(batch.localCamera->viewZ);
    if (hasViewPose) {
        auto const& cam = *batch.localCamera;
        mLatestPose     = keyframe::CameraRenderState{
            cam.viewX,
            cam.viewY,
            cam.viewZ,
            sanitizeAngle(cam.viewYaw),
            sanitizePitch(cam.viewPitch),
            0.0f,
            sanitizeFov(cam.fov),
        };
        mHasLatestPose = true;
    }

    std::lock_guard rosterLock(mRosterMutex);
    observeRosterMoves(batch.entityMoves);
    for (auto const& move : batch.entityMoves) {
        if (!std::isfinite(move.x) || !std::isfinite(move.y) || !std::isfinite(move.z)) {
            continue;
        }
        bool const                        isPlayer  = move.isPlayer || mEntityRoster.isKnownPlayer(move.actorUniqueId);
        float const                       eyeOffset = isPlayer ? 0.0f : core::camera::kDefaultMobEyeHeight;
        keyframe::CameraRenderState const anchorPose{
            move.x,
            move.y + eyeOffset,
            move.z,
            sanitizeAngle(move.yaw),
            sanitizePitch(move.pitch),
            0.0f,
            70.0f,
        };
        if (!hasViewPose && move.actorUniqueId == protocol::kRecordedPlayerUniqueId) {
            mLatestPose = keyframe::CameraRenderState{
                anchorPose.x,
                anchorPose.y,
                anchorPose.z,
                anchorPose.yaw,
                anchorPose.pitch,
                0.0f,
                mHasLatestPose ? mLatestPose.fov : 70.0f,
            };
            mHasLatestPose = true;
        }
        mEntityPoses.insert_or_assign(
            move.actorUniqueId,
            TrackedEntityPose{
                .anchorPose = anchorPose,
                .x          = move.x,
                .y          = move.y,
                .z          = move.z,
                .isPlayer   = isPlayer,
            }
        );
    }
}

void ReplayPacketStreamer::observeRosterMoves(std::span<format::EntityMoveSample const> moves, uint64_t ticket) {
    if (mRosterCheckpoint && !moves.empty()) {
        mRosterCheckpoint->changes.push_back({.ticket = ticket, .moves = {moves.begin(), moves.end()}});
    }
    mEntityRoster.observeEntityMoves(moves);
}

void ReplayPacketStreamer::finishRosterTicket(uint64_t ticket, bool accepted) {
    std::lock_guard rosterLock(mRosterMutex);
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
                observeRosterPacket(change.event);
            } else {
                mEntityRoster.observeEntityMoves(change.moves);
            }
        }
    }
    if (--checkpoint.pending == 0) {
        mRosterCheckpoint.reset();
    }
}

void ReplayPacketStreamer::observeRosterPacket(format::ReplayPacketEvent const& evt) {
    mEntityRoster.observePacket(evt.packetId, evt.payload, evt.isLocalPlayer);
    if (evt.packetId == protocol::PacketIds::PlayerList) {
        for (auto const& entry : ports::packetCodec().parsePlayerListEntries(evt.payload)) {
            if (!protocol::isNonZeroUuid(entry.uuid)) {
                continue;
            }
            auto uuidStr = protocol::formatUuidString(entry.uuid);
            if (entry.isRemove) {
                mPlayerUuidChoices.erase(uuidStr);
            } else {
                mPlayerUuidChoices.insert_or_assign(std::move(uuidStr), entry.uniqueId);
            }
        }
    } else if (evt.packetId == protocol::PacketIds::AddPlayer) {
        auto const header = ports::packetCodec().parseAddPlayerHeader(evt.payload);
        if (header && protocol::isNonZeroUuid(header->uuid)) {
            auto uuidStr = protocol::formatUuidString(header->uuid);
            if (evt.isLocalPlayer || header->runtimeId == protocol::kRecordedPlayerRuntimeId) {
                mPlayerUuidChoices.insert_or_assign(std::move(uuidStr), protocol::kRecordedPlayerUniqueId);
            } else {
                mPlayerUuidChoices.try_emplace(std::move(uuidStr), static_cast<int64_t>(header->runtimeId));
            }
        }
    }
}

void ReplayPacketStreamer::enqueueFilteredPackets(
    std::vector<format::ReplayPacketEvent> const& events,
    bool                                          isInitialSnapshot,
    bool                                          deferSubChunks,
    bool                                          dropSeekCatchUp
) {
    auto enqueueOne = [&](format::ReplayPacketEvent const& evt) {
        if (dropSeekCatchUp && !evt.isSnapshot && shouldDropPacketDuringSeekCatchUp(evt.packetId, evt.payload)) {
            return;
        }
        uint64_t ticket = 0;
        using namespace protocol::PacketIds;
        if (evt.packetId == AddPlayer || evt.packetId == AddActor || evt.packetId == RemoveActor
            || evt.packetId == PlayerList || evt.packetId == StartGame) {
            std::lock_guard rosterLock(mRosterMutex);
            if (evt.packetId == AddPlayer && shouldInjectReplayPacket(evt.packetId, evt.isSnapshot)) {
                if (!mRosterCheckpoint) {
                    mRosterCheckpoint.emplace(RosterCheckpoint{mEntityRoster, mPlayerUuidChoices, {}, 0});
                }
                ticket = ++mNextRosterTicket;
                ++mRosterCheckpoint->pending;
            }
            if (mRosterCheckpoint) {
                mRosterCheckpoint->changes.push_back({.ticket = ticket, .event = evt, .moves = {}});
            }
            observeRosterPacket(evt);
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
        } else if (evt.packetId == protocol::PacketIds::RemoveActor) {
            if (auto const uid = ports::packetCodec().parseRemoveActorUniqueId(evt.payload)) {
                mEntityPoses.erase(*uid);
            }
        }

        if (!shouldInjectReplayPacket(evt.packetId, evt.isSnapshot)) {
            return;
        }
        if (evt.packetId == protocol::PacketIds::SubChunkPacket) {
            std::vector<ports::SubChunkEntryData> parsedEntries;
            if (ports::packetCodec().parseSubChunkPacketEntries(evt.payload, parsedEntries)) {
                for (auto& entry : parsedEntries) {
                    mSubChunkIndex.insert_or_assign(entry.coord, std::move(entry));
                }
            }
            if (deferSubChunks) {
                mSnapshotSubChunks.push_back(evt.payload);
                return;
            }
        }
        mPendingInjectQueue.push_back(
            InternalQueuedPacket{
                .packetId          = evt.packetId,
                .payload           = evt.payload,
                .isInitialSnapshot = isInitialSnapshot,
                .rosterTicket      = ticket,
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
            auto payload = ports::packetCodec().encodeMovePlayer(ports::MovePlayerSpec{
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
            });
            if (payload.empty()) {
                return;
            }
            mPendingInjectQueue.push_back(
                InternalQueuedPacket{
                    .packetId          = protocol::PacketIds::MovePlayer,
                    .payload           = std::move(payload),
                    .isInitialSnapshot = isInitialSnapshot,
                }
            );
            if (isInitialSnapshot) {
                ++mInitialSnapshotRemaining;
            }
        }
    };

    bool const hasSnapshot = isInitialSnapshot || std::ranges::any_of(events, [](format::ReplayPacketEvent const& evt) {
                                 return evt.isSnapshot;
                             });

    if (!hasSnapshot && !deferSubChunks) {
        for (auto const& evt : events) {
            enqueueOne(evt);
        }
        return;
    }

    auto const isSnapshotDimensionData = [isInitialSnapshot](format::ReplayPacketEvent const& evt) {
        return (isInitialSnapshot || evt.isSnapshot) && evt.packetId == protocol::PacketIds::DimensionDataPacket;
    };

    for (auto const& evt : events) {
        if (isSnapshotDimensionData(evt)) {
            enqueueOne(evt);
        }
    }

    if (deferSubChunks) {
        for (auto const& evt : events) {
            if (isChunkPacketId(evt.packetId)) {
                enqueueOne(evt);
            }
        }
    }

    auto const isDeferredChunk = [deferSubChunks](format::ReplayPacketEvent const& evt) {
        return deferSubChunks && isChunkPacketId(evt.packetId);
    };

    for (auto const& evt : events) {
        bool const isSnap = isInitialSnapshot || evt.isSnapshot;
        if (isSnap && !isSnapshotDimensionData(evt) && !isDeferredChunk(evt) && !isEntitySpawnPacketId(evt.packetId)) {
            enqueueOne(evt);
        }
    }
    for (auto const& evt : events) {
        bool const isSnap = isInitialSnapshot || evt.isSnapshot;
        if (isSnap && !isDeferredChunk(evt) && isEntitySpawnPacketId(evt.packetId)) {
            enqueueOne(evt);
        }
    }
    if (!isInitialSnapshot) {
        for (auto const& evt : events) {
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
            payload = ports::packetCodec().encodeMovePlayer(ports::MovePlayerSpec{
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
            });
        } else {
            payload = ports::packetCodec().encodeMoveAbsoluteActor(ports::MoveAbsoluteActorSpec{
                .runtimeId = *runtimeId,
                .x         = move.x,
                .y         = move.y,
                .z         = move.z,
                .pitch     = sanitizePitch(move.pitch),
                .yaw       = sanitizeAngle(move.yaw),
                .headYaw   = sanitizeAngle(move.headYaw),
                .onGround  = move.onGround,
                .teleport  = teleport,
            });
        }
        if (payload.empty()) {
            continue;
        }

        mPendingInjectQueue.push_back(
            InternalQueuedPacket{
                .packetId = isPlayer ? protocol::PacketIds::MovePlayer : protocol::PacketIds::MoveAbsoluteActor,
                .payload  = std::move(payload),
                .isInitialSnapshot = isInitialSnapshot,
            }
        );
        if (isInitialSnapshot) {
            ++mInitialSnapshotRemaining;
        }
    }
}

} // namespace playback::core::replay
