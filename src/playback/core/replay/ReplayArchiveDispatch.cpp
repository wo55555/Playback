#include "playback/core/replay/ReplayArchiveDispatch.h"

#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/protocol/BedrockWireCodec.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/model/PacketIds.h"
#include "playback/core/protocol/PlayerNametagCodec.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/replay/PacketStreamer.h"
#include "playback/core/replay/ReplayDimensionState.h"
#include "playback/core/replay/ReplayPacketPolicy.h"
#include "playback/core/replay/ReplayTypes.h"
#include "playback/core/replay/WorldDriver.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace playback::core::replay {

namespace {

bool dispatchCoveredTerrain(
    format::ReplayPacketEvent const&       pkt,
    TerrainCoverage const&                 coverage,
    format::PlaybackSnapshotContext const* context,
    WorldDriver&                           driver
) {
    if (pkt.packetId == protocol::PacketIds::FullChunkData) {
        auto const header = protocol::parseLevelChunkHeader(pkt.payload);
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
    protocol::DecodedSubChunkPacket decoded;
    if (!protocol::parseSubChunkPacket(pkt.payload, decoded) || decoded.entries.empty()) return false;
    auto const removed =
        std::erase_if(decoded.entries, [&](auto const& entry) { return coverage.subChunks.contains(entry.coord); });
    if (decoded.entries.empty()) return true;
    // The encoder cannot preserve cache references. Keep the original if splitting would lose data.
    if (!removed || decoded.cacheEnabled) return false;
    auto const remaining = protocol::encodeSubChunkPacket(
        decoded.dimension,
        decoded.centerX,
        decoded.centerY,
        decoded.centerZ,
        decoded.entries
    );
    if (remaining.empty()) return false;
    driver.injectGamePacket(pkt.packetId, remaining);
    return true;
}

[[nodiscard]] bool archiveUsesDuplicateDataItemType(
    format::PlaybackMeta const& meta,
    std::string_view            runtimeGameVersion
) noexcept {
    if (!meta.gameVersion.empty()) {
        return protocol::isGameVersionAtLeast(meta.gameVersion, 60);
    }
    if (meta.protocolVersion > 0) {
        return meta.protocolVersion >= 2225;
    }
    if (!runtimeGameVersion.empty()) {
        return protocol::isGameVersionAtLeast(runtimeGameVersion, 60);
    }
    return false;
}

[[nodiscard]] bool isNativeChunkPacket(format::ReplayPacketEvent const& pkt) noexcept {
    return !pkt.isConfiguration && PacketStreamer::isChunkPacketId(pkt.packetId);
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

[[nodiscard]] std::optional<EntityRenderPose> recordedCameraView(format::ReplayLocalCameraSample const& camera) {
    if (!camera.hasView) return std::nullopt;
    float const yaw = sanitizeAngle(camera.viewYaw);
    return EntityRenderPose{
        EntityRenderPosition{camera.viewX, camera.viewY, camera.viewZ},
        sanitizePitch(camera.viewPitch),
        yaw,
        yaw,
        yaw,
    };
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

[[nodiscard]] ReplayModRecordEvent
toDriverModEvent(RoutedModRecord routed, int64_t tick, bool isBaseline, bool catchUp) {
    return ReplayModRecordEvent{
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

void dispatchPersistentUpdates(
    auto const&   batch,
    WorldDriver&  driver,
    bool          allowPersistentBlockEdits,
    bool          allowCrossVersionEdits
) {
    // Same-protocol replays apply persistent block updates idempotently as a fallback for dropped
    // raw block updates (e.g. sand falling on paused seek), while item updates stay cross-version only.
    if (allowPersistentBlockEdits) {
        if (!batch.persistentBlockUpdateBatches.empty()) {
            for (auto const& blockBatch : batch.persistentBlockUpdateBatches) {
                driver.applyPersistentBlockUpdates(blockBatch);
            }
        } else {
            for (auto const& blockUpdate : batch.persistentBlockUpdates) {
                driver.applyPersistentBlockUpdate(blockUpdate);
            }
        }
    }
    if (allowCrossVersionEdits) {
        for (auto const& itemUpdate : batch.persistentItemUpdates) {
            driver.applyPersistentItemUpdate(itemUpdate);
        }
    }
}

void recordTerrainCoverage(TerrainCoverage& coverage, format::PersistentChunkColumn const& column) {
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

} // namespace

void ReplayArchiveDispatch::supplyTerrain(std::span<std::string const> chunks, WorldDriver& driver) {
    if (mTerrainCoverage || !mUsingPersistentChunks || chunks.empty()
        || !driver.capabilities().supportsPersistentChunks)
        return;
    auto& coverage = mTerrainCoverage.emplace();
    for (auto const& payload : chunks) {
        auto column = format::decodePersistentChunkColumn(payload);
        if (!column) {
            // Preserve the driver's malformed-column accounting.
            (void)driver.applyPersistentChunk(payload);
            continue;
        }
        if (!driver.supplyTerrainChunks(*column)) continue;
        if (column->dimensionId < 0) {
            auto const dimension = driver.sync().currentDimensionId();
            if (!dimension) continue;
            column->dimensionId = *dimension;
        }
        recordTerrainCoverage(coverage, *column);
    }
}

bool ReplayArchiveDispatch::open(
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

    if (!mReader.open(filePath, error) || !mReader.isOpen()) {
        close();
        return false;
    }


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
    mDuplicateDataItemType = archiveUsesDuplicateDataItemType(archiveMeta, runtimeGameVersion);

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
    clearRecordedPoses();
    mEntityPoses.clear();
    mPlayerUuidChoices.clear();
    mActorStatusFlags.clear();
    applySnapshotContext(mReader.initialContext());
    return true;
}

void ReplayArchiveDispatch::close() noexcept {
    mReader.close();
    mCompatibilityReport   = {};
    mUsingPersistentChunks = false;
    mDuplicateDataItemType = false;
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
    mRecordedCamera = {};
    mEntityPoses.clear();
    mPlayerUuidChoices.clear();
    mActorStatusFlags.clear();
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

bool ReplayArchiveDispatch::primeInitialSnapshot(WorldDriver& driver, std::string* error) {
    if (!isOpen()) {
        setOptionalError(error, "ReplayArchiveDispatch: archive is not open");
        return false;
    }

    mConfigFilter.reset();
    mSeekMoveCoalescer.clear();
    return dispatchSnapshot(0, driver, error);
}

bool ReplayArchiveDispatch::beginChunkSnapshot(int chunkIndex, WorldDriver& driver, std::string* error) {
    if (!isOpen()) {
        setOptionalError(error, "ReplayArchiveDispatch: archive is not open");
        return false;
    }

    return dispatchSnapshot(chunkIndex, driver, error);
}

bool ReplayArchiveDispatch::flushDeferredSnapshot(WorldDriver& driver, std::string* error) {
    if (!isOpen()) {
        setOptionalError(error, "ReplayArchiveDispatch: archive is not open");
        return false;
    }
    if (!mHasDeferredSnapshot) {
        return true;
    }

    auto const prep = driver.prepareSnapshot(mDeferredSnapshotChunk, mDeferredSnapshot.context);
    if (prep == SnapshotPrepareResult::Deferred) {
        return true;
    }
    if (prep == SnapshotPrepareResult::Failed) {
        int const failedChunk = mDeferredSnapshotChunk;
        clearDeferredSnapshot();
        setOptionalError(
            error,
            "ReplayArchiveDispatch: driver failed to prepare deferred snapshot for chunk " + std::to_string(failedChunk)
        );
        return false;
    }

    int const                   chunkIndex = mDeferredSnapshotChunk;
    format::ReplaySnapshotBatch snap       = std::move(mDeferredSnapshot);
    clearDeferredSnapshot();
    applyLoadedSnapshot(chunkIndex, snap, driver);
    return true;
}

bool ReplayArchiveDispatch::stepOneTick(WorldDriver& driver, bool bulkSeek, bool& outReachedEnd, std::string* error) {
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
        dispatchTickBatch(batch, driver, bulkSeek, startIdx, postTick);
        return true;
    }

    // A wait interrupts the step before reading any packets. Retry the same reader boundary on resume.
    mWaitingForBoundary     = false;
    std::size_t forcedGuard = 0;
    while (auto const forcedChunk = mReader.nextForcedSnapshotChunk()) {
        if (++forcedGuard > mSchedule.chunkCount()) {
            break;
        }
        auto const gate = driver.prepareMutationForSnapshot();
        if (gate == MutationGateStatus::Wait) {
            mWaitingForBoundary = true;
            return true;
        }
        if (gate == MutationGateStatus::Failed) {
            setOptionalError(
                error,
                "ReplayArchiveDispatch: driver failed to prepare mutation for chunk boundary snapshot"
            );
            return false;
        }
        if (!beginChunkSnapshot(*forcedChunk, driver, error)) {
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
    // Ordinary boundaries skip the world snapshot. Restore mod state once, before the first
    // timeline packet, so an interrupted tick resumes without delivering the baseline twice.
    if (batch.resetModChannelDict) {
        mModRouter.resetChunkDictionary();
        auto const startTick = mSchedule.chunkStartTick(static_cast<std::size_t>(mReader.currentChunkIndex()));
        dispatchModDataBatch(batch.modChannelDict, batch.modStateBaselines, {}, startTick, bulkSeek, driver);
        batch.modChannelDict.clear();
        batch.modStateBaselines.clear();
    }
    dispatchTickBatch(batch, driver, bulkSeek, 0, mReader.currentTick());
    return true;
}

bool ReplayArchiveDispatch::stepTicks(
    int          count,
    WorldDriver& driver,
    bool         bulkSeek,
    std::string* error,
    int*         outCommittedSteps,
    bool*        outReachedEnd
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
        if (!stepOneTick(driver, bulkSeek, reachedEnd, error)) {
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

void ReplayArchiveDispatch::flushCoalescedSeekMoves(WorldDriver& driver) {
    if (!mSeekMoveCoalescer.empty()) {
        auto moves = mSeekMoveCoalescer.takeLatestMoves();
        if (!moves.empty()) {
            driver.applyEntityMoves(moves);
            driver.commitEntityPoses(static_cast<int64_t>(mCurrentTick));
        }
    }
}

void ReplayArchiveDispatch::clearCoalescedSeekMoves() noexcept { mSeekMoveCoalescer.clear(); }

void ReplayArchiveDispatch::clearRecordedPosesForSeek() noexcept { clearRecordedPoses(); }

bool ReplayArchiveDispatch::seekToTick(int targetTick, WorldDriver& driver, std::string* error) {
    return seekToTick(targetTick, driver, SeekOptions{}, error);
}

bool ReplayArchiveDispatch::seekToTick(int targetTick, WorldDriver& driver, SeekOptions options, std::string* error) {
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
        return stepAndFlushBulkSeek(stepsNeeded, plan.clampedGlobalTick, options.exportSeek, driver, error);
    }

    // ReloadChunkSnapshot
    if (!dispatchSnapshot(static_cast<int>(plan.targetChunkIndex), driver, error)) {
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
    return stepAndFlushBulkSeek(catchUpTicks, plan.clampedGlobalTick, options.exportSeek, driver, error);
}

bool ReplayArchiveDispatch::resumeSeekToTick(int targetTick, WorldDriver& driver, std::string* error) {
    return resumeSeekToTick(targetTick, driver, SeekOptions{}, error);
}

bool ReplayArchiveDispatch::resumeSeekToTick(
    int          targetTick,
    WorldDriver& driver,
    SeekOptions  options,
    std::string* error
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
    return stepAndFlushBulkSeek(steps, clampedTarget, options.exportSeek, driver, error);
}

bool ReplayArchiveDispatch::readersExhausted() const noexcept { return isOpen() && mReader.readersExhausted(); }

bool ReplayArchiveDispatch::dispatchSnapshot(int chunkIndex, WorldDriver& driver, std::string* error) {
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
        if (pkt.isLocalPlayer && (pkt.payload.empty() || !protocol::parseAddPlayerHeader(pkt.payload))) {
            setOptionalError(
                error,
                "ReplayArchiveDispatch: invalid CreateLocalPlayer in chunk " + std::to_string(chunkIndex)
            );
            return false;
        }
    }

    auto const prep = driver.prepareSnapshot(chunkIndex, snap.context);
    if (prep == SnapshotPrepareResult::Failed) {
        setOptionalError(
            error,
            "ReplayArchiveDispatch: driver failed to prepare snapshot for chunk " + std::to_string(chunkIndex)
        );
        return false;
    }
    if (prep == SnapshotPrepareResult::Deferred) {
        mDeferredSnapshotChunk = chunkIndex;
        mDeferredSnapshot      = std::move(snap);
        mHasDeferredSnapshot   = true;
        mCurrentChunkIndex     = static_cast<std::size_t>(std::max(0, chunkIndex));
        return true;
    }

    applyLoadedSnapshot(chunkIndex, snap, driver);
    return true;
}

void ReplayArchiveDispatch::applyLoadedSnapshot(
    int                                chunkIndex,
    format::ReplaySnapshotBatch const& snap,
    WorldDriver&                       driver
) {
    mRoster.clear();
    mEntityPoses.clear();
    clearRecordedPoses();
    mPlayerUuidChoices.clear();
    mActorStatusFlags.clear();
    mModRouter.resetChunkDictionary();

    mCurrentChunkIndex = static_cast<std::size_t>(std::max(0, chunkIndex));
    mChunkLoaded       = true;
    mCurrentTick       = mReader.currentTick();
    mAppliedTick       = mCurrentTick;
    applySnapshotContext(snap.context);

    driver.beginSnapshot(chunkIndex, snap.context);
    // The pending seed still includes the snapshot view; mRecordedCamera may already be reset for fade-out.
    if (auto const seed = mPoseHistory.sampleCameraOffset(ReplaySampleTime{mCurrentTick, 1})) {
        driver.queueRecordedCamera(seed->offset, seed->fov, seed->view);
    }
    mTerrainCoverage.reset();

    bool localPlayerApplied = false;
    for (auto const& pkt : snap.packets) {
        if (pkt.isLocalPlayer && std::exchange(localPlayerApplied, true)) {
            ++mCompatibilityReport.droppedFrames;
            continue;
        }
        if (isNativeChunkPacket(pkt)) supplyTerrain(snap.persistentChunks, driver);
        dispatchPacket(pkt, driver);
    }

    dispatchModDataBatch(
        snap.modChannelDict,
        snap.modStateBaselines,
        {},
        static_cast<int64_t>(mCurrentTick),
        false,
        driver
    );

    supplyTerrain(snap.persistentChunks, driver);
    mTerrainCoverage.reset();
    bool const allowCrossVersionEdits = mCompatibilityReport.mode != format::ReplayCompatibilityMode::SameProtocol;
    bool const allowPersistentBlockEdits = allowCrossVersionEdits || mReader.meta().storageVersion > 0;
    dispatchPersistentUpdates(snap, driver, allowPersistentBlockEdits, allowCrossVersionEdits);

    driver.endSnapshot(chunkIndex);
}

void ReplayArchiveDispatch::dispatchTickBatch(
    format::ReplayTickBatch const& batch,
    WorldDriver&                   driver,
    bool                           bulkSeek,
    std::size_t                    startPacketIndex,
    int                            postTick
) {
    if (startPacketIndex == 0) mTerrainCoverage.reset();
    for (std::size_t i = startPacketIndex; i < batch.packets.size(); ++i) {
        if (isNativeChunkPacket(batch.packets[i])) supplyTerrain(batch.persistentChunks, driver);
        dispatchPacket(batch.packets[i], driver);
        if (driver.shouldInterruptCurrentTick()) {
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
    auto const& camera = mRecordedCamera;
    driver.queueRecordedCamera(
        EntityRenderPosition{camera.offsetX, camera.offsetY, camera.offsetZ},
        camera.fov,
        recordedCameraView(camera)
    );
    // The recorder flushes these frames before NextTick, inside [postTick - 1, postTick].
    if (!batch.localViewSamples.empty()) {
        std::vector<LocalViewSample> recorded;
        recorded.reserve(batch.localViewSamples.size());
        for (auto const& sample : batch.localViewSamples) {
            recorded.push_back(LocalViewSample{sample.fraction, sample.pitch, sample.yaw});
        }
        mPoseHistory.queueLocalViewSamples(renderKeyFor(protocol::kRecordedPlayerUniqueId), std::move(recorded));
    }
    commitRecordedPoses(static_cast<int64_t>(mCurrentTick));
    if (!batch.entityMoves.empty()) {
        if (bulkSeek) {
            mSeekMoveCoalescer.recordMoves(batch.entityMoves);
        } else {
            driver.applyEntityMoves(batch.entityMoves);
        }
    }

    if (!bulkSeek) {
        if (driver.shouldDispatchMemorySounds()) {
            for (auto const& sound : batch.memorySounds) {
                auto const* blob = mSoundCache.getOrLoadFromArchive(mReader.filePath(), sound.contentHash);
                driver.dispatchMemorySound(
                    ReplayMemorySoundEvent{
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

    dispatchModDataBatch(
        batch.modChannelDict,
        batch.modStateBaselines,
        batch.modData,
        static_cast<int64_t>(batch.tickIndex),
        bulkSeek,
        driver
    );

    supplyTerrain(batch.persistentChunks, driver);
    mTerrainCoverage.reset();
    bool const allowCrossVersionEdits = mCompatibilityReport.mode != format::ReplayCompatibilityMode::SameProtocol;
    bool const allowPersistentBlockEdits = allowCrossVersionEdits || mReader.meta().storageVersion > 0;
    dispatchPersistentUpdates(batch, driver, allowPersistentBlockEdits, allowCrossVersionEdits);

    driver.onTickAdvanced(mCurrentTick, bulkSeek);
}

void ReplayArchiveDispatch::dispatchPacket(format::ReplayPacketEvent const& pkt, WorldDriver& driver) {
    if (mTerrainCoverage && !mTerrainCoverage->levelChunks.empty() && isNativeChunkPacket(pkt)) {
        auto const& contexts = mReader.snapshotContexts();
        auto const* context  = mCurrentChunkIndex < contexts.size() ? &contexts[mCurrentChunkIndex] : nullptr;
        if (dispatchCoveredTerrain(pkt, *mTerrainCoverage, context, driver)) return;
    }
    if (mTerrainCoverage && !pkt.isConfiguration && pkt.packetId == protocol::PacketIds::ChangeDimension) {
        // The streamer resets its dimension-scoped queues. Keep the batch marked as already supplied.
        mTerrainCoverage.emplace();
    }

    if (!pkt.isConfiguration && pkt.packetId == protocol::PacketIds::RemoveActor) {
        if (auto const uid = protocol::parseRemoveActorUniqueId(pkt.payload)) {
            if (auto const runtimeId = mRoster.resolveRuntimeId(*uid)) {
                mActorStatusFlags.erase(*runtimeId);
            }
        }
    }
    mRoster.observePacket(pkt.packetId, pkt.payload, pkt.isLocalPlayer, &mPlayerUuidChoices);
    if (!pkt.isConfiguration && pkt.packetId == protocol::PacketIds::SetActorData) {
        observeSetActorDataFlags(pkt.payload);
    }
    if (pkt.packetId == protocol::PacketIds::RemoveActor) {
        if (auto const uid = protocol::parseRemoveActorUniqueId(pkt.payload)) {
            if (mEntityPoses.erase(*uid)) mRoster.bumpBindingRevision();
            mPoseHistory.remove(renderKeyFor(*uid));
            driver.onEntityRemoved(*uid);
            mSeekMoveCoalescer.removeActor(*uid);
        }
    }

    if (pkt.isConfiguration) {
        auto const decision = mConfigFilter.evaluate(pkt.packetId, pkt.payload);
        if (decision == ConfigPacketDecision::Apply) {
            driver.applyConfigurationPacket(pkt.packetId, pkt.payload);
            mConfigFilter.recordApplied(pkt.packetId, pkt.payload);
        } else if (decision == ConfigPacketDecision::SkipNonConfig) {
            (void)mConfigFilter.markUnknownSeen(pkt.packetId);
        }
    } else if (pkt.isLocalPlayer) {
        driver.applyLocalPlayerPayload(pkt.payload);
    } else {
        driver.injectGamePacket(pkt.packetId, pkt.payload);
        if (pkt.packetId == 148) { // ItemStackResponse
            int const protocolVersion = mReader.meta().protocolVersion;
            for (uint8_t const slot : protocol::parseItemStackResponseClears(pkt.payload, protocolVersion)) {
                auto clearPkt = protocol::encodeEmptyInventorySlotPacket(0, slot, protocolVersion);
                if (!clearPkt.payload.empty()) {
                    driver.injectGamePacket(clearPkt.packetId, clearPkt.payload);
                }
            }
        }
    }
}

void ReplayArchiveDispatch::dispatchModDataBatch(
    std::span<format::ModChannelDictEntry const> dict,
    std::span<format::ModDataEntry const>        baselines,
    std::span<format::ModDataEntry const>        records,
    int64_t                                      tick,
    bool                                         catchUp,
    WorldDriver&                                 driver
) {
    for (auto const& entry : dict) {
        mModRouter.registerChannel(entry);
    }

    int64_t const localActorRuntimeId = static_cast<int64_t>(
        mRoster.resolveRuntimeId(protocol::kRecordedPlayerUniqueId).value_or(protocol::kRecordedPlayerRuntimeId)
    );
    for (auto const& baseline : baselines) {
        if (auto routed = mModRouter.resolveBaseline(baseline, localActorRuntimeId)) {
            driver.dispatchModRecord(toDriverModEvent(std::move(*routed), tick, true, catchUp));
        }
    }
    for (auto const& modEntry : records) {
        if (auto routed = mModRouter.resolveRecord(modEntry, localActorRuntimeId)) {
            driver.dispatchModRecord(toDriverModEvent(std::move(*routed), tick, false, catchUp));
        }
    }
}

bool ReplayArchiveDispatch::stepAndFlushBulkSeek(
    int          steps,
    int          targetTick,
    bool         exportSeek,
    WorldDriver& driver,
    std::string* error
) {
    bool bulkActive = false;
    bool ok         = true;
    for (int i = 0; i < steps; ++i) {
        bool const nextBulk = isBulkSeekCatchUpTick(mCurrentTick, targetTick, exportSeek);
        if (bulkActive != nextBulk) {
            if (bulkActive) {
                flushCoalescedSeekMoves(driver);
            }
            driver.setBulkSeekMode(nextBulk);
            bulkActive = nextBulk;
        }
        driver.beforeSeekCatchUpTick(mCurrentTick, targetTick, exportSeek, nextBulk);
        bool reachedEnd = false;
        if (!stepOneTick(driver, nextBulk, reachedEnd, error)) {
            ok = false;
            break;
        }
        if (reachedEnd || hasInterruptedTick() || hasDeferredSnapshot()) {
            break;
        }
    }
    flushCoalescedSeekMoves(driver);
    driver.setBulkSeekMode(false);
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
    mHasLatestPose  = false;
    mLatestPose     = {};
    mRecordedCamera = {};
    bool const hasView =
        ctx.hasView && std::isfinite(ctx.viewX) && std::isfinite(ctx.viewY) && std::isfinite(ctx.viewZ);
    // A position outside the dimension height range is the recorder placeholder.
    bool const plausiblePos = core::camera::snapshotPoseIsPlausible(
        ctx.x,
        ctx.y,
        ctx.z,
        static_cast<float>(ctx.dimensionMinHeight),
        static_cast<float>(ctx.dimensionMaxHeight)
    );
    if (!hasView && !plausiblePos) {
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
    mRecordedCamera = format::ReplayLocalCameraSample{
        .offsetX   = ctx.cameraOffsetX,
        .offsetY   = ctx.cameraOffsetY,
        .offsetZ   = ctx.cameraOffsetZ,
        .fov       = fov,
        .hasView   = hasView,
        .viewX     = ctx.viewX,
        .viewY     = ctx.viewY,
        .viewZ     = ctx.viewZ,
        .viewYaw   = ctx.viewYaw,
        .viewPitch = ctx.viewPitch,
    };
    queueRecordedCamera(mRecordedCamera);
    if (hasView) {
        // A snapshot view seeds the previous endpoint only. Fade it out unless the timeline confirms it.
        mRecordedCamera = format::ReplayLocalCameraSample{.fov = fov};
        if (plausiblePos) {
            mLatestPose = {ctx.x, ctx.y, ctx.z, sanitizeAngle(ctx.yaw), sanitizePitch(ctx.pitch), 0.0f, fov};
        }
    }
}

void ReplayArchiveDispatch::applyTickPose(format::ReplayTickBatch const& batch) {
    // The recorder omits identical samples, including sleeping views. An explicit hasView=false ends sleep.
    if (batch.localCamera) {
        mRecordedCamera         = *batch.localCamera;
        mRecordedCamera.hasView = mRecordedCamera.hasView && std::isfinite(mRecordedCamera.viewX)
                               && std::isfinite(mRecordedCamera.viewY) && std::isfinite(mRecordedCamera.viewZ);
    }
    auto const& cam = mRecordedCamera;
    if (!mHasLatestPose && cam.hasView) {
        mLatestPose = keyframe::CameraRenderState{
            cam.viewX,
            cam.viewY,
            cam.viewZ,
            sanitizeAngle(cam.viewYaw),
            sanitizePitch(cam.viewPitch),
            0.0f,
            sanitizeFov(cam.fov),
        };
        if (!mRoster.resolveRuntimeId(protocol::kRecordedPlayerUniqueId)) {
            mRoster.bumpBindingRevision();
        }
        mHasLatestPose = true;
    }
    queueRecordedCamera(cam);

    mRoster.observeEntityMoves(batch.entityMoves);
    bool sawRecorder = false;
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
        // Keep the actor pose independent of the camera so waking up needs no matching movement action.
        if (move.actorUniqueId == protocol::kRecordedPlayerUniqueId) {
            sawRecorder    = true;
            mLatestPose    = anchorPose;
            mHasLatestPose = true;
        }
        auto const previous = mEntityPoses.find(move.actorUniqueId);
        // A move can introduce a fallback subject without a preceding spawn packet.
        if ((previous == mEntityPoses.end() || previous->second.isPlayer != isPlayer)
            && !mRoster.resolveRuntimeId(move.actorUniqueId)) {
            mRoster.bumpBindingRevision();
        }
        // Keep the fallback anchor at eye level, but interpolate the original movement coordinates.
        auto current       = poseFromAnchor(anchorPose);
        current.position.y = move.y;
        auto seeded        = current;
        if (previous != mEntityPoses.end()) {
            seeded            = poseFromAnchor(previous->second.anchorPose);
            seeded.position.y = previous->second.y;
        }
        queueRecordedPose(move.actorUniqueId, seeded, current);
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

    if (!mHasLatestPose) return;
    mLatestPose.fov = sanitizeFov(cam.fov);
    // A stationary player also needs a committed pose after an in-place seek clears the history.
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
}

void ReplayArchiveDispatch::clearRecordedPoses() noexcept {
    mPoseHistory.clear();
    mPoseCommitTick = -1;
}

void ReplayArchiveDispatch::queueRecordedPose(
    int64_t          actorUniqueId,
    EntityRenderPose previous,
    EntityRenderPose current
) {
    mPoseHistory.queuePose(renderKeyFor(actorUniqueId), previous, current);
}

void ReplayArchiveDispatch::queueRecordedCamera(format::ReplayLocalCameraSample const& camera) {
    mPoseHistory.queueCameraOffset(
        EntityRenderPosition{camera.offsetX, camera.offsetY, camera.offsetZ},
        camera.fov,
        recordedCameraView(camera)
    );
}

std::optional<keyframe::CameraRenderState>
ReplayArchiveDispatch::sampleRecordedPose(int64_t actorUniqueId, ReplaySampleTime const& time, bool recorder) const {
    // ReplayEntityInterpolator.cpp:1269 adds the camera offset to the actor pose, then fades the
    // recorded view in by viewWeight. sample() is that composition; sampleCamera also folds in the FOV.
    if (recorder) {
        return mPoseHistory.sampleCamera(renderKeyFor(actorUniqueId), time);
    }
    auto const it        = mEntityPoses.find(actorUniqueId);
    bool const player    = it != mEntityPoses.end() && it->second.isPlayer;
    // Movement frames contain neither player posture flags nor per-actor eye heights.
    float const eyeHeight = player ? 0.0f : core::camera::kDefaultMobEyeHeight;
    if (auto const pose = mPoseHistory.sample(renderKeyFor(actorUniqueId), time, false, player, eyeHeight, 0.0f)) {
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
    if (auto const rawId = replay::resolveSubjectRawId(choice, mPlayerUuidChoices)) {
        if (auto const sampled = sampleRecordedPose(*rawId, time, *rawId == protocol::kRecordedPlayerUniqueId)) {
            return sampled;
        }
        auto const* latest = mHasLatestPose ? &mLatestPose : nullptr;
        if (auto const anchor = trackedEntityAnchor(*rawId, choice.empty(), mEntityPoses, latest)) {
            return anchor;
        }
    }
    // Exclude non-finite poses and the synthetic recorder placeholder outside the dimension.
    return snapshotEntityAnchor(choice, mRoster.toWorldEntities(), core::camera::snapshotPoseIsPlausible);
}

std::optional<int64_t> ReplayArchiveDispatch::resolveSubjectRawId(std::string_view choice) const {
    if (choice.empty() && !isOpen()) {
        return std::nullopt;
    }
    return replay::resolveSubjectRawId(choice, mPlayerUuidChoices);
}

void ReplayArchiveDispatch::observeSetActorDataFlags(std::string_view payload) {
    static_assert(protocol::kActorFlagOnFire < 64);
    static_assert(protocol::kActorFlagSneaking < 64);
    static_assert(protocol::kActorFlagUsingItem < 64);
    static_assert(protocol::kActorFlagBlocking >= 64 && protocol::kActorFlagBlocking < 128);
    static_assert(protocol::kActorFlagTransitionBlocking >= 64 && protocol::kActorFlagTransitionBlocking < 128);
    static_assert(protocol::kActorFlagSleeping >= 64 && protocol::kActorFlagSleeping < 128);

    auto const parsed = protocol::parseActorFlagsBoth(payload, mDuplicateDataItemType);
    if (!parsed) return;
    std::string_view runtimeIdView = payload;
    auto const       runtimeId     = protocol::readVarUInt(runtimeIdView);
    if (!runtimeId) return;

    auto& flags = mActorStatusFlags[*runtimeId];
    if (parsed->low) {
        auto const low  = *parsed->low;
        flags.onFire    = (low & (std::uint64_t{1} << protocol::kActorFlagOnFire)) != 0;
        flags.sneaking  = (low & (std::uint64_t{1} << protocol::kActorFlagSneaking)) != 0;
        flags.usingItem = (low & protocol::kActorFlagUsingItemMask) != 0;
    }
    if (parsed->high) {
        auto const high = *parsed->high;
        constexpr std::uint64_t kBlockingMask =
            (std::uint64_t{1} << (protocol::kActorFlagBlocking - 64))
            | (std::uint64_t{1} << (protocol::kActorFlagTransitionBlocking - 64));
        flags.blocking = (high & kBlockingMask) != 0;
        flags.sleeping = (high & (std::uint64_t{1} << (protocol::kActorFlagSleeping - 64))) != 0;
    }
}

std::vector<ReplayPlayerInfo> ReplayArchiveDispatch::replayPlayers() const {
    if (!isOpen()) {
        return {};
    }
    auto players = buildReplayPlayers(mRoster.toWorldEntities(), mPlayerUuidChoices, mEntityPoses, mHasLatestPose);
    for (auto& player : players) {
        std::optional<int64_t> const rawId = player.recorder
            ? std::optional<int64_t>{protocol::kRecordedPlayerUniqueId}
            : replay::resolveSubjectRawId(player.uuid, mPlayerUuidChoices);
        if (!rawId) continue;
        auto runtimeId = mRoster.resolveRuntimeId(*rawId);
        if (!runtimeId && player.recorder) {
            runtimeId = protocol::kRecordedPlayerRuntimeId;
        }
        if (!runtimeId) continue;
        if (auto const it = mActorStatusFlags.find(*runtimeId); it != mActorStatusFlags.end()) {
            player.sneaking  = it->second.sneaking;
            player.blocking  = it->second.blocking;
            player.usingItem = it->second.usingItem;
            player.onFire    = it->second.onFire;
            player.sleeping  = it->second.sleeping;
        }
    }
    return players;
}

std::vector<ReplayEntityInfo> ReplayArchiveDispatch::replayEntities() const {
    if (!isOpen()) {
        return {};
    }
    std::optional<ReplayCameraPosition> camera;
    if (mHasLatestPose) {
        camera = ReplayCameraPosition{mLatestPose.x, mLatestPose.y, mLatestPose.z};
    }
    return buildReplayEntities(
        mRoster.toWorldEntities(),
        mPlayerUuidChoices,
        mEntityPoses,
        mHasLatestPose ? &mLatestPose : nullptr,
        camera
    );
}

std::vector<WorldEntitySnapshot> ReplayArchiveDispatch::snapshotWorldEntities() const {
    auto                             entries = mRoster.toWorldEntities();
    std::vector<WorldEntitySnapshot> result;
    result.reserve(entries.size());
    for (auto& e : entries) {
        result.push_back(
            {std::move(e.choice),
             std::move(e.label),
             e.filter,
             e.x,
             e.y,
             e.z,
             e.height,
             e.distance,
             e.recorder,
             e.player,
             e.mob}
        );
    }
    return result;
}

} // namespace playback::core::replay
