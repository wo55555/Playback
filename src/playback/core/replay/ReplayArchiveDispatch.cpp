#include "playback/core/replay/ReplayArchiveDispatch.h"

#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/replay/ReplayDimensionState.h"
#include "playback/core/replay/ReplayPacketPolicy.h"
#include "playback/core/replay/ReplayPacketStreamer.h"
#include "playback/core/replay/ReplayTypes.h"
#include "playback/ports/PacketCodec.h"
#include "playback/ports/PlatformHost.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <iterator>
#include <system_error>
#include <unordered_set>
#include <utility>

namespace playback::core::replay {

namespace {

// Limit acknowledgement to the calling backend and restore the outer batch on nested dispatch.
struct TerrainReceipt {
    ports::IReplayBackend&                     backend;
    TerrainCoverage&                           coverage;
    std::string_view                           payload{};
    static inline thread_local TerrainReceipt* active{};
    TerrainReceipt*                            previous = std::exchange(active, this);

    ~TerrainReceipt() { active = previous; }
};

bool dispatchCoveredTerrain(
    format::ReplayPacketEvent const&       pkt,
    TerrainCoverage const&                 coverage,
    format::PlaybackSnapshotContext const* context,
    ports::IReplayBackend&                 backend
) {
    auto const& codec = ports::packetCodec();
    if (pkt.packetId == protocol::PacketIds::FullChunkData) {
        auto const header = codec.parseLevelChunkHeader(pkt.payload);
        if (!header || !coverage.levelChunks.contains({header->dimension, header->chunkX, header->chunkZ}))
            return false;
        // Request-mode LevelChunk carries the column metadata; inline terrain needs every Y covered.
        if (header->requestMode) return true;
        if (!context || context->dimensionId != header->dimension
            || !isValidRecordedHeightRange(context->dimensionMinHeight, context->dimensionMaxHeight))
            return false;
        for (int32_t y = context->dimensionMinHeight / 16; y < context->dimensionMaxHeight / 16; ++y) {
            if (!coverage.subChunks.contains({header->dimension, header->chunkX, y, header->chunkZ})) return false;
        }
        return true;
    }

    if (coverage.subChunks.empty()) return false;
    ports::DecodedSubChunkPacket decoded;
    if (!codec.parseSubChunkPacket(pkt.payload, decoded) || decoded.entries.empty()) return false;
    auto const removed =
        std::erase_if(decoded.entries, [&](auto const& entry) { return coverage.subChunks.contains(entry.coord); });
    if (decoded.entries.empty()) return true;
    // The encoder cannot preserve cache references. Keep the original if splitting would lose data.
    if (!removed || decoded.cacheEnabled) return false;
    auto const remaining = codec.encodeSubChunkPacket(
        decoded.dimension,
        decoded.centerX,
        decoded.centerY,
        decoded.centerZ,
        decoded.entries
    );
    if (remaining.empty()) return false;
    backend.applyGamePacket(pkt.packetId, remaining);
    return true;
}

[[nodiscard]] bool isNativeChunkPacket(format::ReplayPacketEvent const& pkt) noexcept {
    return !pkt.isConfiguration
        && (pkt.packetId == protocol::PacketIds::FullChunkData || pkt.packetId == protocol::PacketIds::SubChunkPacket);
}

void setOptionalError(std::string* error, std::string message) {
    if (error != nullptr) {
        *error = std::move(message);
    }
}

[[nodiscard]] float sanitizeAngle(float value) noexcept { return std::isfinite(value) ? value : 0.0f; }

[[nodiscard]] float sanitizePitch(float value) noexcept {
    return std::clamp(std::isfinite(value) ? value : 0.0f, -89.9f, 89.9f);
}

[[nodiscard]] float sanitizeFov(float value) noexcept {
    return (std::isfinite(value) && value > 10.0f) ? value : 70.0f;
}

// Actor unique ids are not render keys. The low 32 bits stay unique for the ids this dispatch records.
[[nodiscard]] EntityRenderKey renderKeyFor(int64_t actorUniqueId) noexcept {
    return EntityRenderKey{
        static_cast<uint32_t>(static_cast<uint64_t>(actorUniqueId) >> 32U),
        static_cast<uint32_t>(static_cast<uint64_t>(actorUniqueId)),
    };
}

[[nodiscard]] EntityRenderPose poseFromAnchor(keyframe::CameraRenderState const& pose) noexcept {
    return EntityRenderPose{
        EntityRenderPosition{pose.x, pose.y, pose.z},
        pose.pitch,
        pose.yaw,
        pose.yaw,
        pose.yaw,
    };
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

[[nodiscard]] ports::ReplayModRecordEvent
toBackendModEvent(RoutedModRecord routed, int64_t tick, bool isBaseline, bool catchUp) {
    return ports::ReplayModRecordEvent{
        .channelName    = std::move(routed.channelName),
        .kind           = routed.kind,
        .version        = routed.version,
        .tick           = tick,
        .actorRuntimeId = routed.actorRuntimeId,
        .isLocalPlayer  = routed.isLocalPlayer,
        .isBaseline     = isBaseline,
        .payload        = std::move(routed.payload),
        .catchUp        = catchUp,
    };
}

void dispatchPersistentUpdates(auto const& batch, ports::IReplayBackend& backend, bool allowCrossVersionEdits) {
    // Falling back to native terrain does not disable cross-version block and item edits.
    if (!allowCrossVersionEdits) {
        return;
    }
    if (!batch.persistentBlockUpdateBatches.empty()) {
        for (auto const& blockBatch : batch.persistentBlockUpdateBatches) {
            backend.applyPersistentBlockUpdates(blockBatch);
        }
    } else {
        for (auto const& blockUpdate : batch.persistentBlockUpdates) {
            backend.applyPersistentBlockUpdate(blockUpdate);
        }
    }
    for (auto const& itemUpdate : batch.persistentItemUpdates) {
        backend.applyPersistentItemUpdate(itemUpdate);
    }
}

} // namespace

void acknowledgePersistentColumn(ports::IReplayBackend& backend, format::PersistentChunkColumn const& column) {
    auto* receipt = TerrainReceipt::active;
    if (!receipt || &receipt->backend != &backend) return;
    auto& coverage = receipt->coverage;
    coverage.levelChunks.emplace(column.dimensionId, column.chunkX, column.chunkZ);
    for (auto const& sub : column.subChunks) {
        auto const x = int64_t{column.chunkX} + sub.offsetX;
        auto const y = int64_t{column.minimumSubChunkY} + sub.offsetY;
        auto const z = int64_t{column.chunkZ} + sub.offsetZ;
        if (!std::in_range<int32_t>(x) || !std::in_range<int32_t>(y) || !std::in_range<int32_t>(z)) continue;
        coverage.subChunks.insert(
            {column.dimensionId, static_cast<int32_t>(x), static_cast<int32_t>(y), static_cast<int32_t>(z)}
        );
    }
}

void acknowledgePersistentColumn(
    ports::IReplayBackend& backend,
    int32_t                dimension,
    int32_t                x,
    int32_t                z,
    bool                   suppliedSubChunks
) {
    auto* receipt = TerrainReceipt::active;
    if (!receipt || &receipt->backend != &backend) return;
    if (!suppliedSubChunks) {
        receipt->coverage.levelChunks.emplace(dimension, x, z);
        return;
    }
    // Older backends acknowledge the current payload without passing its offsets.
    auto column = format::decodePersistentChunkColumn(receipt->payload);
    if (!column || column->chunkX != x || column->chunkZ != z) return;
    column->dimensionId = dimension;
    acknowledgePersistentColumn(backend, *column);
}

void ReplayArchiveDispatch::supplyTerrain(std::span<std::string const> chunks, ports::IReplayBackend& backend) {
    if (mTerrainCoverage || !mUsingPersistentChunks || chunks.empty()
        || !backend.capabilities().supportsPersistentChunks)
        return;
    TerrainReceipt receipt{backend, mTerrainCoverage.emplace()};
    for (auto const& payload : chunks) {
        receipt.payload = payload;
        backend.applyPersistentChunk(payload);
    }
}

bool ReplayArchiveDispatch::open(
    ports::IZipArchive&          zip,
    std::filesystem::path const& filePath,
    std::string_view             runtimeGameVersion,
    int                          runtimeProtocolVersion,
    std::string*                 error
) {
    (void)runtimeGameVersion;
    close();
    if (filePath.empty()) {
        setOptionalError(error, "ReplayArchiveDispatch: archive file path is empty");
        return false;
    }

    if (!mReader.open(zip, filePath, error) || !mReader.isOpen()) {
        close();
        return false;
    }

    mZip = &zip;

    auto const& archiveMeta   = mReader.meta();
    mCompatibilityReport      = {};
    mCompatibilityReport.mode = format::classifyReplayCompatibility(
        archiveMeta.schemaVersion,
        format::PlaybackMeta::SchemaVersion,
        archiveMeta.protocolVersion,
        runtimeProtocolVersion
    );
    mReader.setUnknownFramePolicy(format::unknownFramePolicyFor(mCompatibilityReport.mode));
    mUsingPersistentChunks = (mCompatibilityReport.mode != format::ReplayCompatibilityMode::SameProtocol)
                          && (archiveMeta.storageVersion > 0);

    std::string      scanErr;
    std::vector<int> transitions        = mReader.scanDimensionTransitionTicks(&scanErr);
    mCompatibilityReport.droppedFrames += mReader.takeDroppedUnknownFrames();
    if (!scanErr.empty()) {
        setOptionalError(error, std::move(scanErr));
        close();
        return false;
    }

    std::vector<format::PlaybackChunkMeta> chunkMetas;
    chunkMetas.reserve(archiveMeta.chunks.size());
    for (auto const& [chunkName, chunkMeta] : archiveMeta.chunks) {
        (void)chunkName;
        chunkMetas.push_back(chunkMeta);
    }
    // A single chunk discovered by the reader spans the entire unindexed archive.
    if (chunkMetas.empty() && mReader.chunkCount() == 1 && mReader.totalTicks() > 0) {
        chunkMetas.push_back(format::PlaybackChunkMeta{.duration = mReader.totalTicks()});
    }
    mSchedule.load(std::move(chunkMetas), mReader.totalTicks(), std::move(transitions));

    mConfigFilter.reset();
    mModRouter.resetChunkDictionary();
    mSoundCache.clear();
    mSeekMoveCoalescer.clear();
    mRoster.clear();

    mCurrentChunkIndex = 0;
    mChunkLoaded       = false;
    mCurrentTick       = 0;
    mAppliedTick       = 0;
    clearDeferredSnapshot();
    clearInFlightTick();
    mHasLatestPose = false;
    mLatestPose    = {};
    clearRecordedPoses();
    mEntityPoses.clear();
    mPlayerUuidChoices.clear();
    applySnapshotContext(mReader.initialContext());
    return true;
}

void ReplayArchiveDispatch::close() noexcept {
    mReader.close();
    mZip                   = nullptr;
    mCompatibilityReport   = {};
    mUsingPersistentChunks = false;
    mTerrainCoverage.reset();
    mSchedule.clear();
    mConfigFilter.reset();
    mModRouter.resetChunkDictionary();
    mSoundCache.clear();
    mSeekMoveCoalescer.clear();
    mRoster.clear();
    mCurrentChunkIndex = 0;
    mChunkLoaded       = false;
    mCurrentTick       = 0;
    mAppliedTick       = 0;
    clearDeferredSnapshot();
    clearInFlightTick();
    // The pose history is cleared with the session, matching PC's stop. The latest pose stays so a sample
    // taken after stop still has the fallback PC keeps beside the interpolator.
    clearRecordedPoses();
    mEntityPoses.clear();
    mPlayerUuidChoices.clear();
}

bool ReplayArchiveDispatch::isOpen() const noexcept { return mReader.isOpen(); }

std::filesystem::path const& ReplayArchiveDispatch::filePath() const noexcept { return mReader.filePath(); }

format::PlaybackMeta const& ReplayArchiveDispatch::meta() const noexcept { return mReader.meta(); }

format::PlaybackSnapshotContext const& ReplayArchiveDispatch::initialContext() const noexcept {
    return mReader.initialContext();
}

std::vector<format::PlaybackSnapshotContext> const& ReplayArchiveDispatch::snapshotContexts() const noexcept {
    return mReader.snapshotContexts();
}

format::ReplayCompatibilityReport const& ReplayArchiveDispatch::compatibilityReport() const noexcept {
    return mCompatibilityReport;
}

ReplayChunkSchedule const& ReplayArchiveDispatch::schedule() const noexcept { return mSchedule; }

ReplayEntityRoster const& ReplayArchiveDispatch::roster() const noexcept { return mRoster; }

// UUID choices and fallback subjects share the roster's revision, including its clear() on each reload.
uint64_t ReplayArchiveDispatch::bindingRevision() const noexcept { return mRoster.bindingRevision(); }

bool ReplayArchiveDispatch::usingPersistentChunks() const noexcept { return mUsingPersistentChunks; }

bool ReplayArchiveDispatch::hasPendingChunkBoundary() const noexcept {
    return isOpen() && mReader.hasPendingChunkBoundary();
}

int ReplayArchiveDispatch::currentChunkIndex() const noexcept { return static_cast<int>(mCurrentChunkIndex); }

int ReplayArchiveDispatch::chunkCount() const noexcept { return mReader.chunkCount(); }

bool ReplayArchiveDispatch::hasDeferredSnapshot() const noexcept { return mHasDeferredSnapshot; }

bool ReplayArchiveDispatch::hasInterruptedTick() const noexcept { return mHasInFlightTick || mWaitingForBoundary; }

bool ReplayArchiveDispatch::nextChunkForcesSnapshot() const noexcept {
    return isOpen() && mReader.nextForcedSnapshotChunk().has_value();
}

int ReplayArchiveDispatch::currentTick() const noexcept { return mCurrentTick; }

int ReplayArchiveDispatch::appliedTick() const noexcept { return mAppliedTick; }

std::optional<keyframe::CameraRenderState> ReplayArchiveDispatch::initialCameraPose() const noexcept {
    if (!isOpen()) {
        return std::nullopt;
    }

    auto const& ctx = mReader.initialContext();
    if (ctx.hasView && std::isfinite(ctx.viewX) && std::isfinite(ctx.viewY) && std::isfinite(ctx.viewZ)) {
        return keyframe::CameraRenderState{
            ctx.viewX,
            ctx.viewY,
            ctx.viewZ,
            sanitizeAngle(ctx.viewYaw),
            sanitizePitch(ctx.viewPitch),
            0.0f,
            sanitizeFov(ctx.fov),
        };
    }

    // ReplaySessionWorld.cpp:485 uses the snapshot position only when hasView is true. A position outside
    // the dimension height range is the recorder placeholder, so callers fall back to their own default.
    if (!core::camera::snapshotPoseIsPlausible(
            ctx.x,
            ctx.y,
            ctx.z,
            static_cast<float>(ctx.dimensionMinHeight),
            static_cast<float>(ctx.dimensionMaxHeight)
        )) {
        return std::nullopt;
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
    return keyframe::CameraRenderState{
        baseX,
        baseY,
        baseZ,
        sanitizeAngle(ctx.yaw),
        sanitizePitch(ctx.pitch),
        0.0f,
        sanitizeFov(ctx.fov),
    };
}

bool ReplayArchiveDispatch::loadInitialSnapshotPackets(
    std::vector<format::ReplayPacketEvent>& outPackets,
    std::string*                            error
) {
    outPackets.clear();
    if (!isOpen()) {
        setOptionalError(error, "ReplayArchiveDispatch: archive is not open");
        return false;
    }
    bool const ok                       = mReader.loadChunkSnapshot(0, outPackets, nullptr, error);
    mCompatibilityReport.droppedFrames += mReader.takeDroppedUnknownFrames();
    return ok;
}

bool ReplayArchiveDispatch::primeInitialSnapshot(ports::IReplayBackend& backend, std::string* error) {
    if (!isOpen()) {
        setOptionalError(error, "ReplayArchiveDispatch: archive is not open");
        return false;
    }

    mConfigFilter.reset();
    mSeekMoveCoalescer.clear();
    return dispatchSnapshot(0, backend, error);
}

bool ReplayArchiveDispatch::beginChunkSnapshot(int chunkIndex, ports::IReplayBackend& backend, std::string* error) {
    if (!isOpen()) {
        setOptionalError(error, "ReplayArchiveDispatch: archive is not open");
        return false;
    }

    return dispatchSnapshot(chunkIndex, backend, error);
}

bool ReplayArchiveDispatch::flushDeferredSnapshot(ports::IReplayBackend& backend, std::string* error) {
    if (!isOpen()) {
        setOptionalError(error, "ReplayArchiveDispatch: archive is not open");
        return false;
    }
    if (!mHasDeferredSnapshot) {
        return true;
    }

    auto const prep = backend.prepareSnapshot(mDeferredSnapshotChunk, mDeferredSnapshot.context);
    if (prep == ports::SnapshotPrepareResult::Deferred) {
        return true;
    }
    if (prep == ports::SnapshotPrepareResult::Failed) {
        int const failedChunk = mDeferredSnapshotChunk;
        clearDeferredSnapshot();
        setOptionalError(
            error,
            "ReplayArchiveDispatch: backend failed to prepare deferred snapshot for chunk "
                + std::to_string(failedChunk)
        );
        return false;
    }

    int const                   chunkIndex = mDeferredSnapshotChunk;
    format::ReplaySnapshotBatch snap       = std::move(mDeferredSnapshot);
    clearDeferredSnapshot();
    applyLoadedSnapshot(chunkIndex, snap, backend);
    return true;
}

bool ReplayArchiveDispatch::stepOneTick(
    ports::IReplayBackend& backend,
    bool                   bulkSeek,
    bool&                  outReachedEnd,
    std::string*           error
) {
    outReachedEnd = false;
    if (!isOpen()) {
        setOptionalError(error, "ReplayArchiveDispatch: archive is not open");
        return false;
    }
    if (hasDeferredSnapshot()) {
        return true;
    }

    if (mHasInFlightTick) {
        format::ReplayTickBatch batch    = std::move(mInFlightBatch);
        std::size_t const       startIdx = mInFlightNextPacketIndex;
        int const               postTick = mInFlightPostTick;
        clearInFlightTick();
        dispatchTickBatch(batch, backend, bulkSeek, startIdx, postTick);
        return true;
    }

    // A wait interrupts the step before reading any packets. Retry the same reader boundary on resume.
    mWaitingForBoundary     = false;
    std::size_t forcedGuard = 0;
    while (auto const forcedChunk = mReader.nextForcedSnapshotChunk()) {
        if (++forcedGuard > mSchedule.chunkCount()) {
            break;
        }
        auto const gate = backend.prepareMutationForSnapshot();
        if (gate == ports::MutationGateStatus::Wait) {
            mWaitingForBoundary = true;
            return true;
        }
        if (gate == ports::MutationGateStatus::Failed) {
            setOptionalError(
                error,
                "ReplayArchiveDispatch: backend failed to prepare mutation for chunk boundary snapshot"
            );
            return false;
        }
        if (!beginChunkSnapshot(*forcedChunk, backend, error)) {
            return false;
        }
        if (hasDeferredSnapshot()) {
            return true;
        }
    }

    format::ReplayTickBatch batch;
    bool                    reachedEnd  = false;
    bool const              readOk      = mReader.readNextTick(batch, reachedEnd, error);
    mCompatibilityReport.droppedFrames += mReader.takeDroppedUnknownFrames();
    if (!readOk) {
        return false;
    }
    if (reachedEnd) {
        outReachedEnd = true;
        return true;
    }

    mChunkLoaded = true;
    if (auto const loc = mSchedule.locateTick(batch.tickIndex); loc.valid) {
        mCurrentChunkIndex = loc.chunkIndex;
    }
    dispatchTickBatch(batch, backend, bulkSeek, 0, mReader.currentTick());
    return true;
}

bool ReplayArchiveDispatch::stepTicks(
    int                    count,
    ports::IReplayBackend& backend,
    bool                   bulkSeek,
    std::string*           error,
    int*                   outCommittedSteps,
    bool*                  outReachedEnd
) {
    if (outCommittedSteps) {
        *outCommittedSteps = 0;
    }
    if (outReachedEnd) {
        *outReachedEnd = false;
    }
    if (!isOpen()) {
        setOptionalError(error, "ReplayArchiveDispatch: archive is not open");
        return false;
    }
    if (hasDeferredSnapshot()) {
        return true;
    }

    int committed = 0;
    while (committed < count) {
        bool reachedEnd = false;
        if (!stepOneTick(backend, bulkSeek, reachedEnd, error)) {
            if (outCommittedSteps) {
                *outCommittedSteps = committed;
            }
            return false;
        }
        if (hasInterruptedTick() || hasDeferredSnapshot()) {
            break;
        }
        if (reachedEnd) {
            if (outReachedEnd) {
                *outReachedEnd = true;
            }
            break;
        }
        ++committed;
    }

    if (outCommittedSteps) {
        *outCommittedSteps = committed;
    }
    return true;
}

void ReplayArchiveDispatch::flushCoalescedSeekMoves(ports::IReplayBackend& backend) {
    if (!mSeekMoveCoalescer.empty()) {
        auto moves = mSeekMoveCoalescer.takeLatestMoves();
        if (!moves.empty()) {
            backend.applyEntityMoves(moves);
        }
    }
}

void ReplayArchiveDispatch::clearCoalescedSeekMoves() noexcept { mSeekMoveCoalescer.clear(); }

void ReplayArchiveDispatch::clearRecordedPosesForSeek() noexcept { clearRecordedPoses(); }

bool ReplayArchiveDispatch::seekToTick(int targetTick, ports::IReplayBackend& backend, std::string* error) {
    return seekToTick(targetTick, backend, SeekOptions{}, error);
}

bool ReplayArchiveDispatch::seekToTick(
    int                    targetTick,
    ports::IReplayBackend& backend,
    SeekOptions            options,
    std::string*           error
) {
    if (!isOpen()) {
        setOptionalError(error, "ReplayArchiveDispatch: archive is not open");
        return false;
    }

    SeekPlan plan = mSchedule.planSeek(mCurrentChunkIndex, mCurrentTick, targetTick, mChunkLoaded);
    // An export-initialization seek rebuilds the landing snapshot instead of fast-forwarding, matching the PC
    // session's forceExportSnapshot path.
    if (options.forceSnapshot
        && (plan.strategy == SeekStrategy::NoOp || plan.strategy == SeekStrategy::InPlaceForward)) {
        plan.strategy = SeekStrategy::ReloadChunkSnapshot;
    }
    if (plan.strategy == SeekStrategy::NoOp) {
        return true;
    }

    mSeekMoveCoalescer.clear();
    clearInFlightTick();
    mTerrainCoverage.reset();
    // PC beginSeek drops the interpolator before either an in-place catch-up or a snapshot reload, so a sample
    // taken during the seek cannot blend toward the pose the playhead just left.
    clearRecordedPoses();

    if (plan.strategy == SeekStrategy::InPlaceForward) {
        int const stepsNeeded = std::max(0, plan.clampedGlobalTick - mCurrentTick);
        return stepAndFlushBulkSeek(stepsNeeded, plan.clampedGlobalTick, options.exportSeek, backend, error);
    }

    // ReloadChunkSnapshot
    if (!dispatchSnapshot(static_cast<int>(plan.targetChunkIndex), backend, error)) {
        return false;
    }
    if (hasDeferredSnapshot()) {
        return true;
    }

    // The snapshot already occupies its start tick, so catch-up plays only the ticks after it. Stepping the local tick
    // itself would land one tick past the target, unlike the PC session's snapshot seek.
    int const catchUpTicks = std::max(0, plan.clampedGlobalTick - mCurrentTick);
    if (catchUpTicks == 0) {
        return true;
    }
    return stepAndFlushBulkSeek(catchUpTicks, plan.clampedGlobalTick, options.exportSeek, backend, error);
}

bool ReplayArchiveDispatch::resumeSeekToTick(int targetTick, ports::IReplayBackend& backend, std::string* error) {
    return resumeSeekToTick(targetTick, backend, SeekOptions{}, error);
}

bool ReplayArchiveDispatch::resumeSeekToTick(
    int                    targetTick,
    ports::IReplayBackend& backend,
    SeekOptions            options,
    std::string*           error
) {
    if (!isOpen()) {
        setOptionalError(error, "ReplayArchiveDispatch: archive is not open");
        return false;
    }
    if (hasDeferredSnapshot()) {
        return true;
    }
    int const maxTick       = std::max(0, mSchedule.totalTicks());
    int const clampedTarget = std::clamp(targetTick, 0, maxTick);
    if (!mHasInFlightTick && clampedTarget <= mCurrentTick) {
        return true;
    }
    int const steps = mHasInFlightTick ? (1 + std::max(0, clampedTarget - mInFlightPostTick))
                                       : std::max(0, clampedTarget - mCurrentTick);
    return stepAndFlushBulkSeek(steps, clampedTarget, options.exportSeek, backend, error);
}

bool ReplayArchiveDispatch::readersExhausted() const noexcept { return isOpen() && mReader.readersExhausted(); }

bool ReplayArchiveDispatch::dispatchSnapshot(int chunkIndex, ports::IReplayBackend& backend, std::string* error) {
    clearInFlightTick();
    mTerrainCoverage.reset();
    clearDeferredSnapshot();

    format::ReplaySnapshotBatch snap;
    bool const                  loaded  = mReader.loadChunkSnapshot(chunkIndex, snap, error);
    mCompatibilityReport.droppedFrames += mReader.takeDroppedUnknownFrames();
    if (!loaded) {
        return false;
    }

    // Older snapshots may omit the local player. Validate every supplied action, including duplicates,
    // before preparing the world or replacing the roster, even if application will be deferred.
    for (auto const& pkt : snap.packets) {
        if (pkt.isLocalPlayer && (pkt.payload.empty() || !ports::packetCodec().parseAddPlayerHeader(pkt.payload))) {
            setOptionalError(
                error,
                "ReplayArchiveDispatch: invalid CreateLocalPlayer in chunk " + std::to_string(chunkIndex)
            );
            return false;
        }
    }

    auto const prep = backend.prepareSnapshot(chunkIndex, snap.context);
    if (prep == ports::SnapshotPrepareResult::Failed) {
        setOptionalError(
            error,
            "ReplayArchiveDispatch: backend failed to prepare snapshot for chunk " + std::to_string(chunkIndex)
        );
        return false;
    }
    if (prep == ports::SnapshotPrepareResult::Deferred) {
        mDeferredSnapshotChunk = chunkIndex;
        mDeferredSnapshot      = std::move(snap);
        mHasDeferredSnapshot   = true;
        mCurrentChunkIndex     = static_cast<std::size_t>(std::max(0, chunkIndex));
        return true;
    }

    applyLoadedSnapshot(chunkIndex, snap, backend);
    return true;
}

void ReplayArchiveDispatch::applyLoadedSnapshot(
    int                                chunkIndex,
    format::ReplaySnapshotBatch const& snap,
    ports::IReplayBackend&             backend
) {
    mRoster.clear();
    mEntityPoses.clear();
    clearRecordedPoses();
    mPlayerUuidChoices.clear();
    mModRouter.resetChunkDictionary();

    mCurrentChunkIndex = static_cast<std::size_t>(std::max(0, chunkIndex));
    mChunkLoaded       = true;
    mCurrentTick       = mReader.currentTick();
    mAppliedTick       = mCurrentTick;
    applySnapshotContext(snap.context);

    backend.beginSnapshot(chunkIndex, snap.context);
    mTerrainCoverage.reset();

    bool localPlayerApplied = false;
    for (auto const& pkt : snap.packets) {
        if (pkt.isLocalPlayer && std::exchange(localPlayerApplied, true)) {
            ++mCompatibilityReport.droppedFrames;
            continue;
        }
        if (isNativeChunkPacket(pkt)) supplyTerrain(snap.persistentChunks, backend);
        dispatchPacket(pkt, backend);
    }

    dispatchModDataBatch(
        snap.modChannelDict,
        snap.modStateBaselines,
        {},
        static_cast<int64_t>(mCurrentTick),
        false,
        backend
    );

    supplyTerrain(snap.persistentChunks, backend);
    mTerrainCoverage.reset();
    dispatchPersistentUpdates(
        snap,
        backend,
        mCompatibilityReport.mode != format::ReplayCompatibilityMode::SameProtocol
    );

    backend.endSnapshot(chunkIndex);
}

void ReplayArchiveDispatch::dispatchTickBatch(
    format::ReplayTickBatch const& batch,
    ports::IReplayBackend&         backend,
    bool                           bulkSeek,
    std::size_t                    startPacketIndex,
    int                            postTick
) {
    if (startPacketIndex == 0) mTerrainCoverage.reset();
    for (std::size_t i = startPacketIndex; i < batch.packets.size(); ++i) {
        if (isNativeChunkPacket(batch.packets[i])) supplyTerrain(batch.persistentChunks, backend);
        dispatchPacket(batch.packets[i], backend);
        if (backend.shouldInterruptCurrentTick()) {
            mInFlightBatch           = batch;
            mInFlightNextPacketIndex = i + 1;
            mInFlightPostTick        = postTick;
            mHasInFlightTick         = true;
            return;
        }
    }

    mCurrentTick = postTick;
    mAppliedTick = postTick;

    applyTickPose(batch);
    // ReplayEntityInterpolator.cpp:1062 commits the applied tick, spanning [tick - 1, tick].
    commitRecordedPoses(static_cast<int64_t>(mCurrentTick));
    if (!batch.entityMoves.empty()) {
        if (bulkSeek) {
            mSeekMoveCoalescer.recordMoves(batch.entityMoves);
        } else {
            backend.applyEntityMoves(batch.entityMoves);
        }
    }

    if (batch.localCamera.has_value()) {
        auto const& cam = *batch.localCamera;
        backend.onLocalCameraOffset(
            ports::ReplayCameraOffsetEvent{
                .offsetX   = cam.offsetX,
                .offsetY   = cam.offsetY,
                .offsetZ   = cam.offsetZ,
                .fov       = cam.fov,
                .hasView   = cam.hasView,
                .viewX     = cam.viewX,
                .viewY     = cam.viewY,
                .viewZ     = cam.viewZ,
                .viewYaw   = cam.viewYaw,
                .viewPitch = cam.viewPitch,
            }
        );
    }

    if (!bulkSeek) {
        if (!batch.localViewSamples.empty()) {
            std::vector<LocalViewSample> recorded;
            recorded.reserve(batch.localViewSamples.size());
            for (auto const& sample : batch.localViewSamples) {
                recorded.push_back(LocalViewSample{sample.fraction, sample.pitch, sample.yaw});
            }
            mPoseHistory.queueLocalViewSamples(renderKeyFor(protocol::kRecordedPlayerUniqueId), std::move(recorded));

            std::vector<ports::ReplayLocalViewSample> samples;
            samples.reserve(batch.localViewSamples.size());
            for (auto const& s : batch.localViewSamples) {
                samples.push_back(
                    ports::ReplayLocalViewSample{
                        .fraction = s.fraction,
                        .pitch    = s.pitch,
                        .yaw      = s.yaw,
                    }
                );
            }
            backend.onLocalViewSamples(samples);
        }

        if (backend.shouldDispatchMemorySounds()) {
            for (auto const& sound : batch.memorySounds) {
                std::vector<uint8_t> const* blob = nullptr;
                if (mZip != nullptr) {
                    blob = mSoundCache.getOrLoadFromArchive(*mZip, mReader.filePath(), sound.contentHash);
                }
                backend.onMemorySound(
                    ports::ReplayMemorySoundEvent{
                        .soundName            = sound.soundName,
                        .contentHash          = sound.contentHash,
                        .is3D                 = sound.is3D,
                        .minDistance          = sound.minDistance,
                        .maxDistance          = sound.maxDistance,
                        .volume               = sound.volume,
                        .pitch                = sound.pitch,
                        .useLegacyMaxDistance = sound.useLegacyMaxDistance,
                        .isTTS                = sound.isTTS,
                        .blob                 = blob,
                    }
                );
            }
        }
    }

    if (batch.resetModChannelDict) {
        mModRouter.resetChunkDictionary();
    }
    dispatchModDataBatch(
        batch.modChannelDict,
        batch.modStateBaselines,
        batch.modData,
        static_cast<int64_t>(batch.tickIndex),
        bulkSeek,
        backend
    );

    supplyTerrain(batch.persistentChunks, backend);
    mTerrainCoverage.reset();
    dispatchPersistentUpdates(
        batch,
        backend,
        mCompatibilityReport.mode != format::ReplayCompatibilityMode::SameProtocol
    );

    backend.onTickAdvanced(mCurrentTick, bulkSeek);
}

void ReplayArchiveDispatch::dispatchPacket(format::ReplayPacketEvent const& pkt, ports::IReplayBackend& backend) {
    if (mTerrainCoverage && !mTerrainCoverage->levelChunks.empty() && isNativeChunkPacket(pkt)) {
        auto const& contexts = mReader.snapshotContexts();
        auto const* context  = mCurrentChunkIndex < contexts.size() ? &contexts[mCurrentChunkIndex] : nullptr;
        if (dispatchCoveredTerrain(pkt, *mTerrainCoverage, context, backend)) return;
    }
    if (mTerrainCoverage && !pkt.isConfiguration && pkt.packetId == protocol::PacketIds::ChangeDimension) {
        // The streamer resets its dimension-scoped queues. Keep the batch marked as already supplied.
        mTerrainCoverage.emplace();
    }

    observeReplayRosterPacket(mRoster, mPlayerUuidChoices, pkt.packetId, pkt.payload, pkt.isLocalPlayer);
    if (pkt.packetId == protocol::PacketIds::RemoveActor) {
        if (auto const uid = ports::packetCodec().parseRemoveActorUniqueId(pkt.payload)) {
            if (mEntityPoses.erase(*uid)) mRoster.bumpBindingRevision();
            mPoseHistory.remove(renderKeyFor(*uid));
        }
    }

    if (pkt.isConfiguration) {
        auto const decision = mConfigFilter.evaluate(pkt.packetId, pkt.payload);
        if (decision == ConfigPacketDecision::Apply) {
            backend.applyConfigurationPacket(pkt.packetId, pkt.payload);
            mConfigFilter.recordApplied(pkt.packetId, pkt.payload);
        } else if (decision == ConfigPacketDecision::SkipNonConfig) {
            (void)mConfigFilter.markUnknownSeen(pkt.packetId);
        }
    } else if (pkt.isLocalPlayer) {
        backend.applyLocalPlayerPayload(pkt.payload);
    } else {
        backend.applyGamePacket(pkt.packetId, pkt.payload);
    }
}

void ReplayArchiveDispatch::dispatchModDataBatch(
    std::span<format::ModChannelDictEntry const> dict,
    std::span<format::ModDataEntry const>        baselines,
    std::span<format::ModDataEntry const>        records,
    int64_t                                      tick,
    bool                                         catchUp,
    ports::IReplayBackend&                       backend
) {
    for (auto const& entry : dict) {
        mModRouter.registerChannel(entry);
    }

    int64_t const localActorRuntimeId = static_cast<int64_t>(
        mRoster.resolveRuntimeId(protocol::kRecordedPlayerUniqueId).value_or(protocol::kRecordedPlayerRuntimeId)
    );
    for (auto const& baseline : baselines) {
        if (auto routed = mModRouter.resolveBaseline(baseline, localActorRuntimeId)) {
            backend.onModData(toBackendModEvent(std::move(*routed), tick, true, catchUp));
        }
    }
    for (auto const& modEntry : records) {
        if (auto routed = mModRouter.resolveRecord(modEntry, localActorRuntimeId)) {
            backend.onModData(toBackendModEvent(std::move(*routed), tick, false, catchUp));
        }
    }
}

bool ReplayArchiveDispatch::stepAndFlushBulkSeek(
    int                    steps,
    int                    targetTick,
    bool                   exportSeek,
    ports::IReplayBackend& backend,
    std::string*           error
) {
    bool bulkActive = false;
    bool ok         = true;
    for (int i = 0; i < steps; ++i) {
        bool const nextBulk = isBulkSeekCatchUpTick(mCurrentTick, targetTick, exportSeek);
        if (bulkActive != nextBulk) {
            if (bulkActive) {
                flushCoalescedSeekMoves(backend);
            }
            backend.setBulkSeekMode(nextBulk);
            bulkActive = nextBulk;
        }
        backend.beforeSeekCatchUpTick(mCurrentTick, targetTick, exportSeek, nextBulk);
        bool reachedEnd = false;
        if (!stepOneTick(backend, nextBulk, reachedEnd, error)) {
            ok = false;
            break;
        }
        if (reachedEnd || hasInterruptedTick() || hasDeferredSnapshot()) {
            break;
        }
    }
    flushCoalescedSeekMoves(backend);
    backend.setBulkSeekMode(false);
    return ok;
}

void ReplayArchiveDispatch::clearInFlightTick() noexcept {
    mWaitingForBoundary      = false;
    mHasInFlightTick         = false;
    mInFlightBatch           = {};
    mInFlightNextPacketIndex = 0;
    mInFlightPostTick        = 0;
}

void ReplayArchiveDispatch::clearDeferredSnapshot() noexcept {
    mHasDeferredSnapshot   = false;
    mDeferredSnapshotChunk = 0;
    mDeferredSnapshot      = {};
}

void ReplayArchiveDispatch::applySnapshotContext(format::PlaybackSnapshotContext const& ctx) noexcept {
    bool const hasView =
        ctx.hasView && std::isfinite(ctx.viewX) && std::isfinite(ctx.viewY) && std::isfinite(ctx.viewZ);
    bool const hasPos = std::isfinite(ctx.x) && std::isfinite(ctx.y) && std::isfinite(ctx.z);
    // ReplaySessionWorld.cpp:464 queues the snapshot view only when hasView is true. Without a view, a
    // position outside the dimension height range is the recorder placeholder and must not become the pose.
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

    // PC seeds the interpolator from the snapshot view and keeps it pending until the first tick commits it.
    EntityRenderPose const seeded = poseFromAnchor(mLatestPose);
    queueRecordedPose(protocol::kRecordedPlayerUniqueId, seeded, seeded);
    if (ctx.hasView) {
        queueRecordedCamera(
            format::ReplayLocalCameraSample{
                .offsetX   = ctx.cameraOffsetX,
                .offsetY   = ctx.cameraOffsetY,
                .offsetZ   = ctx.cameraOffsetZ,
                .fov       = ctx.fov,
                .hasView   = true,
                .viewX     = ctx.viewX,
                .viewY     = ctx.viewY,
                .viewZ     = ctx.viewZ,
                .viewYaw   = ctx.viewYaw,
                .viewPitch = ctx.viewPitch,
            },
            true
        );
    }
}

void ReplayArchiveDispatch::applyTickPose(format::ReplayTickBatch const& batch) {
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
        if (!mHasLatestPose && !mRoster.resolveRuntimeId(protocol::kRecordedPlayerUniqueId)) {
            mRoster.bumpBindingRevision();
        }
        mHasLatestPose = true;
        queueRecordedCamera(cam, true);
    } else if (batch.localCamera.has_value()) {
        queueRecordedCamera(*batch.localCamera, false);
    } else if (mHasLatestPose) {
        // CameraAndAudioActionHandlers.cpp:40 only queues a view when this tick has one. Holding the
        // snapshot view would keep viewWeight at 1 (EntityPoseInterpolation.cpp:180) and hide the motion.
        queueRecordedCamera(
            format::ReplayLocalCameraSample{
                .fov = mLatestPose.fov,
            },
            false
        );
    }

    mRoster.observeEntityMoves(batch.entityMoves);
    for (auto const& move : batch.entityMoves) {
        if (!std::isfinite(move.x) || !std::isfinite(move.y) || !std::isfinite(move.z)) {
            continue;
        }
        bool const                        isPlayer  = move.isPlayer || mRoster.isKnownPlayer(move.actorUniqueId);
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
        // A snapshot seed is still pending. Replacing its current keeps the first tick a point, which is what
        // PC's first movement does to the pose queued by AddPlayer.
        auto const previous = mEntityPoses.find(move.actorUniqueId);
        // A move can introduce a fallback subject without a preceding spawn packet.
        if ((previous == mEntityPoses.end() || previous->second.isPlayer != isPlayer)
            && !mRoster.resolveRuntimeId(move.actorUniqueId)) {
            mRoster.bumpBindingRevision();
        }
        auto const seeded =
            previous == mEntityPoses.end() ? poseFromAnchor(anchorPose) : poseFromAnchor(previous->second.anchorPose);
        queueRecordedPose(move.actorUniqueId, seeded, poseFromAnchor(anchorPose));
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

    // PC commits every tick, including one where an entity never moved. A seed stays pending until the first
    // commit, so only a pose that has already been committed needs a held sample on a tick it did not move.
    if (!mHasLatestPose || !mRecorderPoseCommitted) {
        return;
    }
    bool sawRecorder = false;
    for (auto const& move : batch.entityMoves) {
        if (move.actorUniqueId == protocol::kRecordedPlayerUniqueId) {
            sawRecorder = true;
            break;
        }
    }
    if (!sawRecorder) {
        EntityRenderPose const held = poseFromAnchor(mLatestPose);
        queueRecordedPose(protocol::kRecordedPlayerUniqueId, held, held);
    }
}

void ReplayArchiveDispatch::commitRecordedPoses(int64_t tick) {
    if (tick < 0 || tick == mPoseCommitTick) {
        return;
    }
    mPoseHistory.commit(tick);
    mPoseCommitTick = tick;
    if (mHasLatestPose) {
        mRecorderPoseCommitted = true;
    }
}

void ReplayArchiveDispatch::clearRecordedPoses() noexcept {
    mPoseHistory.clear();
    mPoseCommitTick        = -1;
    mRecorderPoseCommitted = false;
}

void ReplayArchiveDispatch::queueRecordedPose(
    int64_t          actorUniqueId,
    EntityRenderPose previous,
    EntityRenderPose current
) {
    mPoseHistory.queuePose(renderKeyFor(actorUniqueId), previous, current);
}

void ReplayArchiveDispatch::queueRecordedCamera(format::ReplayLocalCameraSample const& camera, bool hasViewPose) {
    std::optional<EntityRenderPose> view;
    if (hasViewPose) {
        view = EntityRenderPose{
            EntityRenderPosition{camera.viewX, camera.viewY, camera.viewZ},
            sanitizePitch(camera.viewPitch),
            sanitizeAngle(camera.viewYaw),
            sanitizeAngle(camera.viewYaw),
            sanitizeAngle(camera.viewYaw),
        };
    }
    mPoseHistory.queueCameraOffset(
        EntityRenderPosition{camera.offsetX, camera.offsetY, camera.offsetZ},
        camera.fov,
        std::move(view)
    );
}

std::optional<keyframe::CameraRenderState>
ReplayArchiveDispatch::sampleRecordedPose(int64_t actorUniqueId, ReplaySampleTime const& time, bool recorder) const {
    auto const it     = mEntityPoses.find(actorUniqueId);
    bool const player = it != mEntityPoses.end() ? it->second.isPlayer : recorder;
    // ReplayEntityInterpolator.cpp:1269 adds the camera offset to the actor pose, then fades the
    // recorded view in by viewWeight. sample() is that composition; sampleCamera also folds in the FOV.
    if (recorder) {
        if (auto const camera = mPoseHistory.sampleCamera(renderKeyFor(actorUniqueId), time)) {
            return camera;
        }
    } else if (auto const pose = mPoseHistory.sample(renderKeyFor(actorUniqueId), time, false, player, 0.0f, 0.0f)) {
        return keyframe::CameraRenderState{
            pose->position.x,
            pose->position.y,
            pose->position.z,
            pose->yaw,
            pose->pitch,
            0.0f,
            70.0f,
        };
    }
    return std::nullopt;
}

std::optional<keyframe::CameraRenderState>
ReplayArchiveDispatch::sampleEntityAnchor(ReplaySampleTime const& time, std::string_view choice) const {
    if (choice.empty()) {
        if (auto const sampled = sampleRecordedPose(protocol::kRecordedPlayerUniqueId, time, true)) {
            return sampled;
        }
        if (mHasLatestPose) {
            return mLatestPose;
        }
        if (auto const it = mEntityPoses.find(protocol::kRecordedPlayerUniqueId); it != mEntityPoses.end()) {
            return it->second.anchorPose;
        }
    } else if (auto const rawId = resolveSubjectRawId(choice)) {
        bool const recorder = *rawId == protocol::kRecordedPlayerUniqueId;
        if (auto const sampled = sampleRecordedPose(*rawId, time, recorder)) {
            return sampled;
        }
        if (auto const it = mEntityPoses.find(*rawId); it != mEntityPoses.end()) {
            return it->second.anchorPose;
        }
        if (recorder && mHasLatestPose) {
            return mLatestPose;
        }
    }

    auto const worldEntities = mRoster.toWorldEntities();
    for (auto const& snap : worldEntities) {
        if (choice.empty() ? snap.recorder : (snap.choice == choice)) {
            float const eyeOffset = snap.player ? core::camera::kPlayerEyeHeight : core::camera::kDefaultMobEyeHeight;
            // ReplaySessionObserver.cpp:675 drops a non-finite AddPlayer fallback. The synthetic local player
            // written with the recorder placeholder is finite but outside the dimension, so it is not a pose.
            if (!core::camera::snapshotPoseIsPlausible(snap.x, snap.y + eyeOffset, snap.z)) {
                continue;
            }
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

std::optional<int64_t> ReplayArchiveDispatch::resolveSubjectRawId(std::string_view choice) const {
    if (choice.empty()) {
        if (isOpen()) {
            return protocol::kRecordedPlayerUniqueId;
        }
        return std::nullopt;
    }
    if (auto const parsed = parseEntityChoice(choice)) {
        return *parsed;
    }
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

std::vector<ports::ReplayPlayerInfo> ReplayArchiveDispatch::replayPlayers() const {
    std::vector<ports::ReplayPlayerInfo> out;
    if (!isOpen()) {
        return out;
    }

    auto const                           worldEntities = mRoster.toWorldEntities();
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

std::vector<ports::ReplayEntityInfo> ReplayArchiveDispatch::replayEntities() const {
    std::vector<ports::ReplayEntityInfo> out;
    if (!isOpen()) {
        return out;
    }

    float const camX = mHasLatestPose ? mLatestPose.x : 0.0f;
    float const camY = mHasLatestPose ? mLatestPose.y : 0.0f;
    float const camZ = mHasLatestPose ? mLatestPose.z : 0.0f;

    auto const                  worldEntities = mRoster.toWorldEntities();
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
        float const dist = mHasLatestPose ? computeDistance(snap.x, snap.y, snap.z, camX, camY, camZ) : 0.0f;
        out.push_back(
            ports::ReplayEntityInfo{
                .choice   = snap.choice,
                .label    = snap.label,
                .filter   = snap.filter,
                .x        = snap.x,
                .y        = snap.y,
                .z        = snap.z,
                .height   = snap.height,
                .distance = dist,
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
        float const y    = tracked.isPlayer ? (tracked.y - core::camera::kPlayerEyeHeight) : tracked.y;
        float const dist = mHasLatestPose ? computeDistance(tracked.x, y, tracked.z, camX, camY, camZ) : 0.0f;
        out.push_back(
            ports::ReplayEntityInfo{
                .choice   = makeEntityChoice(actorId),
                .label    = (tracked.isPlayer ? "Player #" : "Entity #") + std::to_string(actorId),
                .filter   = 0,
                .x        = tracked.x,
                .y        = y,
                .z        = tracked.z,
                .height   = tracked.isPlayer ? 1.8f : 1.5f,
                .distance = dist,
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

std::vector<ports::WorldEntitySnapshot> ReplayArchiveDispatch::snapshotWorldEntities() const {
    return mRoster.toWorldEntities();
}

} // namespace playback::core::replay
