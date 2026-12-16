#include "playback/platform/windows/replay/WindowsReplayBackendInternal.h"

#include "playback/core/replay/ReplayEngine.h"
#include "playback/core/replay/ReplayPacketPolicy.h"
#include "playback/core/replay/ReplayTypes.h"
#include "playback/game/Services.h"
#include "playback/game/compat/DimensionCompat.h"
#include "playback/game/compat/SubChunkCompat.h"
#include "playback/visuals/ReplayEntityInterpolator.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/network/LegacyClientNetworkHandler.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/client/renderer/chunks/RenderChunkCoordinator.h"
#include "mc/client/renderer/game/LevelRenderer.h"
#include "mc/deps/core/string/HashedString.h"
#include "mc/deps/core/utility/BinaryStream.h"
#include "mc/deps/core/utility/ReadOnlyBinaryStream.h"
#include "mc/network/IPacketHandlerDispatcher.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/packet/BlockActorDataPacket.h"
#include "mc/network/packet/BlockEventPacket.h"
#include "mc/network/packet/LevelChunkPacket.h"
#include "mc/network/packet/SubChunkPacket.h"
#include "mc/network/packet/UpdateBlockPacket.h"
#include "mc/network/packet/UpdateBlockSyncedPacket.h"
#include "mc/network/packet/UpdateSubChunkBlocksPacket.h"
#include "mc/network/packet/UpdateSubChunkNetworkBlockInfo.h"
#include "mc/network/packet/cerealize/core/SerializationMode.h"
#include "mc/server/NetworkChunkPublisher.h"
#include "mc/util/VarIntDataInput.h"
#include "mc/world/level/BlockSource.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/block/Block.h"
#include "mc/world/level/chunk/ChunkSource.h"
#include "mc/world/level/chunk/LevelChunk.h"
#include "mc/world/level/chunk/SubChunk.h"
#include "mc/world/level/dimension/Dimension.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <format>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace playback::platform::windows::replay {
using namespace detail;

namespace {

constexpr auto kCenterChunkInjectionBudget = std::chrono::milliseconds(8);

constexpr auto kSnapshotGamePacketBudget = std::chrono::milliseconds(2);

// Snapshot entities a seek waits on drain in one pass of up to this long instead of a few per client tick.
constexpr auto kSeekEntityPacketBudget = std::chrono::milliseconds(50);

bool isSuccessfulSubChunkResult(SubChunkPacket::SubChunkRequestResult result) {
    return result == SubChunkPacket::SubChunkRequestResult::Success
        || result == SubChunkPacket::SubChunkRequestResult::SuccessAllAir;
}

template <class ChunkPktT = LevelChunkPacket>
bool levelChunkNeedsSubchunks(ChunkPktT const& packet) {
    if constexpr (requires { packet.mClientNeedsToRequestSubchunks; }) {
        return static_cast<bool>(packet.mClientNeedsToRequestSubchunks);
    } else {
        return packet.mClientRequestSubChunkLimit->has_value();
    }
}

void noteSkippedReplayChunk(bool levelChunk, int packetDimension, int currentDimension, int tick) {
    struct Signature {
        bool levelChunk;
        int  packetDimension;
        int  currentDimension;
        int  tick;
    };
    static Signature last{};
    static int       suppressed = 0;
    static bool      haveLast   = false;
    Signature const  now{levelChunk, packetDimension, currentDimension, tick};
    if (haveLast && now.levelChunk == last.levelChunk && now.packetDimension == last.packetDimension
        && now.currentDimension == last.currentDimension && now.tick == last.tick) {
        ++suppressed;
        return;
    }
    int const repeatedBefore = haveLast ? suppressed : 0;
    getLogger().debug(
        "replay chunk skipped kind={} dimension={} current={} tick={} repeatedBefore={}",
        levelChunk ? "level" : "sub",
        packetDimension,
        currentDimension,
        tick,
        repeatedBefore
    );
    last       = now;
    suppressed = 0;
    haveLast   = true;
}

core::replay::ChunkColumnKey toColumnKey(ChunkPos const& pos) noexcept {
    return core::replay::ChunkColumnKey{pos.x, pos.z};
}

ChunkPos toChunkPos(core::replay::ChunkColumnKey key) noexcept { return ChunkPos{key.x, key.z}; }

} // namespace

// =========================================================================
// ports::IReplayBackend overrides (async injection & seek deferral)
// =========================================================================

ports::InjectionDrainStatus WindowsReplayBackend::drainPendingInjection(
    std::optional<std::chrono::steady_clock::time_point> deadline,
    bool                                                 isExportSeek
) {
    (void)isExportSeek;
    if (pendingReplayDimension()) {
        try {
            processPendingDimensionTransition();
        } catch (std::exception const& e) {
            getLogger().error("Replay dimension transition failed during chunk drain: {}", e.what());
            mReplayFailed = true;
            return ports::InjectionDrainStatus::Failed;
        } catch (...) {
            getLogger().error("Replay dimension transition failed during chunk drain");
            mReplayFailed = true;
            return ports::InjectionDrainStatus::Failed;
        }
        if (mReplayFailed) {
            return ports::InjectionDrainStatus::Failed;
        }
        if (pendingReplayDimension()) {
            return ports::InjectionDrainStatus::HoldsReplay;
        }
    }

    if (mReplayFailed) {
        return ports::InjectionDrainStatus::Failed;
    }

    // A seek cleared from outside, such as by an export, leaves nothing to land the held chunks.
    bool const seeking = mSeekTargetTick >= 0 || (mEngine && mEngine->activeSeekTarget() >= 0);
    if (mSeekDeferral.chunksDeferred() && !seeking) {
        flushSeekChunks();
        if (mReplayFailed) {
            return ports::InjectionDrainStatus::Failed;
        }
    }

    if (!mChunkInjectionPending) {
        return ports::InjectionDrainStatus::Idle;
    }

    bool const snapshotEntitiesFinishing =
        mApplyingChunkSnapshot || mSnapshotGamePacketPhase == SnapshotGamePacketPhase::WaitingAfterPlayerList;
    if (!tryFinishChunkInjection(deadline)) {
        if (mReplayFailed) {
            return ports::InjectionDrainStatus::Failed;
        }
        return chunkInjectionHoldsReplay() ? ports::InjectionDrainStatus::HoldsReplay
                                           : ports::InjectionDrainStatus::StreamingContinue;
    }
    if (mReplayFailed) {
        return ports::InjectionDrainStatus::Failed;
    }
    return snapshotEntitiesFinishing ? ports::InjectionDrainStatus::CompletedYieldOneTick
                                     : ports::InjectionDrainStatus::Completed;
}

bool WindowsReplayBackend::chunkInjectionHoldsReplay() const noexcept {
    if (!mChunkInjectionPending) return false;
    bool const seekTargetActive = mSeekTargetTick >= 0 || (mEngine && mEngine->activeSeekTarget() >= 0);
    bool const seekPending      = mEngine && mEngine->isSeekPending();
    bool const exportSeek       = mEngine && mEngine->isExportSeekRequested();
    auto const exportPhase      = mEngine ? mEngine->exportPhase() : core::replay::ReplayExportTimelinePhase::Inactive;
    bool const boundaryPending  = mEngine && mEngine->hasPendingChunkBoundary();
    auto const nextReaderForcesSnapshot = [this]() noexcept -> bool {
        if (mActiveChunkIndex < 0) return false;
        auto const nextIndex = static_cast<size_t>(mActiveChunkIndex) + 1;
        if (nextIndex >= mSnapshotContexts.size() || nextIndex >= mMeta.chunks.size()) return false;
        auto chunkMeta = mMeta.chunks.begin();
        std::advance(chunkMeta, static_cast<std::ptrdiff_t>(nextIndex));
        return chunkMeta->second.forcePlaySnapshot;
    };
    return !mSeekDeferral.timelineStreaming() || seekTargetActive || seekPending || exportSeek
        || exportPhase != core::replay::ReplayExportTimelinePhase::Inactive
        || (boundaryPending && nextReaderForcesSnapshot());
}

bool WindowsReplayBackend::canRedirectSeekInPlace(int newTargetTick, bool duringChunkInjection) const {
    (void)duringChunkInjection;
    if (mSeekTargetTick < 0 || mDimensionTransition.pendingSnapshotApply() || pendingReplayDimension() || !mReplayPlayer
        || mSnapshotContexts.empty()) {
        return false;
    }
    auto const exportPhase = mEngine ? mEngine->exportPhase() : core::replay::ReplayExportTimelinePhase::Inactive;
    bool const exportSeek  = mEngine ? mEngine->isExportSeekRequested() : mSeekIsExport;
    if (mExportTimelineActive || exportSeek || exportPhase != core::replay::ReplayExportTimelinePhase::Inactive) {
        return false;
    }
    if (newTargetTick < mCurrentTick) {
        return false;
    }
    if (mScreenPreviewState.active().has_value() || hasPoppableReplayScreenOpen()
        || mScreenPreviewState.closeWaitTicks() > 0) {
        if (!mScreenPreviewState.activeMatchesLanding(newTargetTick)) {
            return false;
        }
    }
    return true;
}

void WindowsReplayBackend::onSeekRedirectedInPlace(int newTargetTick, bool duringChunkInjection) {
    if (mScreenPreviewState.active().has_value() || hasPoppableReplayScreenOpen()
        || mScreenPreviewState.closeWaitTicks() > 0) {
        mScreenPreviewState.resetCloseWaitTicks();
        mWaitingForScreenClose.store(false, std::memory_order_release);
    }
    mSeekTargetTick = newTargetTick;
    if (mCurrentTick < mSeekTargetTick - core::replay::kSeekParticleWindowTicks) {
        mSeekDeferral.reopenSeekWindow();
        if (mSeekParticlesCleared) {
            mSeekParticlesCleared = false;
            mSeekParticlesStale   = true;
        }
    }
    if (!duringChunkInjection) syncSeekObserver();
    getLogger().debug(
        "Redirected active replay seek in place to tick {} (currentTick={}, duringChunkInjection={})",
        newTargetTick,
        mCurrentTick,
        duringChunkInjection
    );
}

bool WindowsReplayBackend::flushSeekLandingChunks() {
    flushSeekChunks();
    if (!mReplayFailed && mSeekDeferral.hasReleasedPackets() && !mChunkInjectionPending) {
        if (!releaseSeekPackets()) {
            mReplayFailed = true;
        }
    }
    return !mReplayFailed;
}

// =========================================================================
// Chunks helpers
// =========================================================================

core::replay::ReplaySeekDeferralState::RecordedChunk
WindowsReplayBackend::recordedSeekChunk(ChunkPacketMeta const& meta, bool levelChunk) {
    using core::replay::ChunkColumnKey;
    using core::replay::ReplaySeekDeferralState;
    ReplaySeekDeferralState::RecordedChunk chunk;
    chunk.isLevelChunk = levelChunk;
    if (levelChunk) {
        chunk.column           = ChunkColumnKey{meta.pos.x, meta.pos.z};
        chunk.carriesBlockData = !meta.clientNeedsToRequestSubchunks;
        return chunk;
    }
    chunk.places.reserve(meta.subChunkEntries.size());
    for (auto const& entry : meta.subChunkEntries) {
        chunk.places.push_back(
            ReplaySeekDeferralState::DeferredSubChunkPlace{
                ChunkColumnKey{entry.column.x, entry.column.z},
                entry.subChunk,
                entry.successful,
        }
        );
    }
    return chunk;
}

std::optional<WindowsReplayBackend::FollowedChunkCenter>
WindowsReplayBackend::followedPlayerChunkCenter(DimensionType const& snapshotDimension) {
    if (!visuals::isReplaySubjectViewDriven() || visuals::isReplaySubjectRecorder()) return std::nullopt;
    std::string const choice = replaySubjectChoice();
    if (choice.empty() || !mReplayPlayer) return std::nullopt;

    ActorUniqueID id;
    if (auto const raw = core::replay::parseEntityChoice(choice)) {
        id = ActorUniqueID{*raw};
    } else {
        std::lock_guard lock(mReplayPlayersMutex);
        auto const      it = mReplayPlayers.find(choice);
        if (it == mReplayPlayers.end() || it->second.recorder || !it->second.present) return std::nullopt;
        id = it->second.id;
    }

    Actor* actor = mReplayPlayer->getLevel().fetchEntity(id, false);
    if (!actor || actor == mReplayPlayer || actor->getDimensionId() != snapshotDimension) return std::nullopt;
    auto const position = actor->getPosition();
    if (!std::isfinite(position.x) || !std::isfinite(position.z)) return std::nullopt;
    return FollowedChunkCenter{choice, position.x, position.z};
}

std::string const* WindowsReplayBackend::resolveChunkPacket(int index, bool levelChunk) const noexcept {
    if (index < 0) return nullptr;
    auto const& packets = (!levelChunk && !mSubChunkPackets.empty()) ? mSubChunkPackets : mChunkPackets;
    auto const  idx     = static_cast<size_t>(index);
    return idx < packets.size() ? &packets[idx] : nullptr;
}

WindowsReplayBackend::ChunkPacketMeta const*
WindowsReplayBackend::getOrDecodeChunkPacketMeta(int index, bool levelChunk) {
    bool const  useSubChunkStore = !levelChunk && !mSubChunkPackets.empty();
    auto const& packets          = useSubChunkStore ? mSubChunkPackets : mChunkPackets;
    auto&       metaCache        = useSubChunkStore ? mSubChunkPacketMetaCache : mChunkPacketMetaCache;
    if (index < 0 || static_cast<size_t>(index) >= packets.size()) return nullptr;
    size_t const idx = static_cast<size_t>(index);
    if (metaCache.size() < packets.size()) {
        metaCache.resize(packets.size());
    }
    auto& meta = metaCache[idx];
    if (meta.initialized) {
        return meta.isLevelChunk == levelChunk ? &meta : nullptr;
    }

    auto packet = MinecraftPackets::createPacket(
        levelChunk ? MinecraftPacketIds::FullChunkData : MinecraftPacketIds::SubChunkPacket
    );
    if (!packet || !packet->mHandler) return nullptr;

    ReadOnlyBinaryStream stream(packets[idx], false);
    if (!packet->read(stream) || !stream.ensureReadCompleted()) return nullptr;

    ChunkPacketMeta decoded;
    decoded.initialized  = true;
    decoded.isLevelChunk = levelChunk;
    if (levelChunk) {
        auto const& chunk                     = static_cast<LevelChunkPacket const&>(*packet);
        decoded.cacheEnabled                  = static_cast<bool>(chunk.mCacheEnabled);
        decoded.clientNeedsToRequestSubchunks = levelChunkNeedsSubchunks(chunk);
        decoded.dimensionId                   = static_cast<DimensionType const&>(chunk.mDimensionId);
        decoded.pos                           = *chunk.mPos;
    } else {
        auto const& subChunk         = static_cast<SubChunkPacket const&>(*packet);
        decoded.cacheEnabled         = static_cast<bool>(subChunk.mCacheEnabled);
        decoded.dimensionId          = static_cast<DimensionType const&>(subChunk.mDimensionType);
        auto const& entries          = *subChunk.mSubChunkData;
        decoded.totalSubChunkEntries = entries.size();
        auto const& center           = *subChunk.mCenterPos;
        decoded.subChunkEntries.reserve(entries.size());
        for (auto const& entry : entries) {
            auto const& offset     = *entry.mSubChunkPosOffset;
            auto const  result     = static_cast<SubChunkPacket::SubChunkRequestResult const&>(entry.mResult);
            bool const  successful = isSuccessfulSubChunkResult(result);
            decoded.subChunkEntries.push_back(
                SubChunkEntryMeta{
                    ChunkPos{center.x + static_cast<int>(offset.mX), center.z + static_cast<int>(offset.mZ)},
                    center.y + static_cast<int>(offset.mY),
                    successful,
            }
            );
        }
    }

    meta = std::move(decoded);
    return &meta;
}

bool WindowsReplayBackend::prepareChunkInjectionPlan(core::format::PlaybackSnapshotContext const& ctx) {
    auto const* replayDimension = mReplayDimension.load(std::memory_order_acquire);
    if (!replayDimension) {
        getLogger().error("Replay dimension disappeared while preparing chunk streaming");
        return false;
    }

    int const   snapshotChunkX = static_cast<int>(std::floor(ctx.x / 16.0f));
    int const   snapshotChunkZ = static_cast<int>(std::floor(ctx.z / 16.0f));
    int         centerX        = snapshotChunkX;
    int         centerZ        = snapshotChunkZ;
    bool        followCenter   = false;
    std::string followSubject;
    if (auto const followed = followedPlayerChunkCenter(replayDimension->getDimensionId())) {
        centerX       = static_cast<int>(std::floor(followed->x / 16.0f));
        centerZ       = static_cast<int>(std::floor(followed->z / 16.0f));
        followCenter  = true;
        followSubject = followed->subject;
    }

    auto&         chunkSource       = *replayDimension->mChunkSource;
    int32_t const targetDimensionId = game::compat::dimensionIdValue(replayDimension->getDimensionId());

    std::vector<core::replay::LevelChunkPlanMeta> levelChunkMetas;
    levelChunkMetas.reserve(mPendingLevelChunkIndices.size());
    for (int index : mPendingLevelChunkIndices) {
        core::replay::LevelChunkPlanMeta planMeta;
        planMeta.index   = index;
        auto const* meta = getOrDecodeChunkPacketMeta(index, true);
        if (!meta) {
            if (isCrossVersionMode()) {
                getLogger().warn("Dropping unreadable replay LevelChunk packet {} while preparing streaming", index);
            }
            levelChunkMetas.emplace_back(std::move(planMeta));
            continue;
        }
        planMeta.decoded                       = true;
        planMeta.cacheEnabled                  = meta->cacheEnabled;
        planMeta.dimensionId                   = game::compat::dimensionIdValue(meta->dimensionId);
        planMeta.pos                           = toColumnKey(meta->pos);
        planMeta.clientNeedsToRequestSubchunks = meta->clientNeedsToRequestSubchunks;
        levelChunkMetas.emplace_back(std::move(planMeta));
    }

    std::vector<core::replay::SubChunkPlanMeta> subChunkMetas;
    subChunkMetas.reserve(mPendingSubChunkIndices.size());
    for (int index : mPendingSubChunkIndices) {
        core::replay::SubChunkPlanMeta planMeta;
        planMeta.index   = index;
        auto const* meta = getOrDecodeChunkPacketMeta(index, false);
        if (!meta) {
            if (isCrossVersionMode()) {
                getLogger().warn("Dropping unreadable replay SubChunk packet {} while preparing streaming", index);
            }
            subChunkMetas.emplace_back(std::move(planMeta));
            continue;
        }
        planMeta.decoded      = true;
        planMeta.cacheEnabled = meta->cacheEnabled;
        planMeta.dimensionId  = game::compat::dimensionIdValue(meta->dimensionId);
        planMeta.totalEntries = meta->totalSubChunkEntries;
        planMeta.entries.reserve(meta->subChunkEntries.size());
        for (auto const& entry : meta->subChunkEntries) {
            planMeta.entries.push_back(
                core::replay::SubChunkEntryPlanMeta{toColumnKey(entry.column), entry.subChunk, entry.successful}
            );
        }
        subChunkMetas.emplace_back(std::move(planMeta));
    }

    core::replay::ChunkColumnSet existingSnapshotColumns;
    existingSnapshotColumns.reserve(mSnapshotChunks.size());
    for (auto const& pos : mSnapshotChunks) {
        existingSnapshotColumns.emplace(toColumnKey(pos));
    }

    core::replay::ChunkColumnMap<SnapshotColumnIdentity> appliedSnapshotColumns;
    appliedSnapshotColumns.reserve(mAppliedSnapshotColumns.size());
    for (auto const& [pos, identity] : mAppliedSnapshotColumns) {
        appliedSnapshotColumns.emplace(toColumnKey(pos), identity);
    }

    core::replay::ChunkColumnSet dirtySnapshotColumns;
    dirtySnapshotColumns.reserve(mDirtySnapshotColumns.size());
    for (auto const& pos : mDirtySnapshotColumns) {
        dirtySnapshotColumns.emplace(toColumnKey(pos));
    }

    core::replay::TerrainChunkPlanInput input;
    input.centerX                     = centerX;
    input.centerZ                     = centerZ;
    input.targetDimensionId           = targetDimensionId;
    input.minimumSubChunk             = static_cast<int32_t>(replayDimension->mHeightRange->mMin) / 16;
    input.subChunkCount               = static_cast<std::size_t>(replayDimension->getHeightInSubchunks());
    input.applyingChunkSnapshot       = mApplyingChunkSnapshot;
    input.crossVersionMode            = isCrossVersionMode();
    input.seekFlushedBatch            = mSeekDeferral.flushedBatch();
    input.maxSubChunkEntriesPerPacket = MAX_SUB_CHUNK_ENTRIES_PER_PACKET;
    input.levelChunks                 = &levelChunkMetas;
    input.subChunks                   = &subChunkMetas;
    input.existingSnapshotColumns     = &existingSnapshotColumns;
    input.appliedSnapshotColumns      = &appliedSnapshotColumns;
    input.dirtySnapshotColumns        = &dirtySnapshotColumns;
    input.predicates.isLoadedColumn   = [&chunkSource](core::replay::ChunkColumnKey key) {
        auto existing = chunkSource.getExistingChunk(toChunkPos(key));
        return existing && !existing->mIsEmptyClientChunk
            && existing->mLoadState->load(std::memory_order_acquire) == ChunkState::Loaded;
    };
    input.predicates.isRetainedLoadedColumn = [this, &chunkSource](core::replay::ChunkColumnKey key) {
        ChunkPos const pos   = toChunkPos(key);
        auto           chunk = chunkSource.getExistingChunk(pos);
        if (!chunk || chunk->mIsEmptyClientChunk
            || chunk->mLoadState->load(std::memory_order_acquire) != ChunkState::Loaded) {
            return false;
        }
        std::scoped_lock lock(mPendingLevelChunksMutex);
        auto const       retained = mRetainedReplayChunks.find(pos);
        return retained != mRetainedReplayChunks.end() && retained->second == chunk;
    };
    input.predicates.isRetainedFullHeightColumn =
        [this, &chunkSource](core::replay::ChunkColumnKey key, std::size_t expectedSubChunkCount) {
            ChunkPos const pos   = toChunkPos(key);
            auto           chunk = chunkSource.getExistingChunk(pos);
            if (!chunk || chunk->mIsEmptyClientChunk
                || chunk->mLoadState->load(std::memory_order_acquire) != ChunkState::Loaded
                || chunk->mSubChunks->size() != expectedSubChunkCount) {
                return false;
            }
            // Use the native load path until this column belongs to the current replay dimension.
            std::scoped_lock lock(mPendingLevelChunksMutex);
            auto const       retained = mRetainedReplayChunks.find(pos);
            return retained != mRetainedReplayChunks.end() && retained->second == chunk;
        };

    auto plan = core::replay::buildTerrainChunkInjectionPlan(input);
    for (auto const& skipped : plan.skippedDimensionEvents) {
        noteSkippedReplayChunk(skipped.levelChunk, skipped.packetDimension, targetDimensionId, mCurrentTick);
    }
    for (std::size_t i = 0; i < plan.droppedPacketCount; ++i) {
        recordDroppedPacket();
    }
    if (!plan.ok) {
        getLogger().error("{}", plan.errorMessage);
        return false;
    }

    mCenterChunkPositions.clear();
    mCenterChunkPositions.reserve(plan.centerColumns.size());
    for (auto const& key : plan.centerColumns) {
        mCenterChunkPositions.emplace(toChunkPos(key));
    }

    auto& protectedChunks = mApplyingChunkSnapshot ? mApplyingSnapshotChunks : mSnapshotChunks;
    for (auto const& key : plan.protectedColumns) {
        protectedChunks.emplace(toChunkPos(key));
    }

    mReusableSnapshotColumns.clear();
    mReusableSnapshotColumns.reserve(plan.reusableColumns.size());
    for (auto const& key : plan.reusableColumns) {
        mReusableSnapshotColumns.emplace(toChunkPos(key));
    }
    mReusedSnapshotColumns = mReusableSnapshotColumns.size();

    mChunkIsolationDimension = replayDimension->getDimensionId();

    mDirectSnapshotColumns.clear();
    mDirectSnapshotColumns.reserve(plan.directSnapshotColumns.size());
    for (auto const& key : plan.directSnapshotColumns) {
        mDirectSnapshotColumns.emplace(toChunkPos(key));
    }
    mDirectLevelChunkIndices = std::move(plan.directLevelChunkIndices);

    mDirectSubChunkColumns.clear();
    mDirectSubChunkColumns.reserve(plan.directSubChunkColumns.size());
    for (auto const& key : plan.directSubChunkColumns) {
        mDirectSubChunkColumns.emplace(toChunkPos(key));
    }

    mPendingLevelChunkIndices = std::move(plan.pendingLevelChunkIndices);

    {
        std::scoped_lock lock(mPendingLevelChunksMutex);
        mCompletedLevelChunkPositions.insert(mReusableSnapshotColumns.begin(), mReusableSnapshotColumns.end());
    }

    mRemainingSubChunkPacketsByColumn.clear();
    mPendingSubChunkPackets.clear();
    clearSubChunkReadiness();
    mPendingSubChunkPackets.reserve(plan.pendingSubChunkPackets.size());
    for (auto const& planned : plan.pendingSubChunkPackets) {
        PendingSubChunkPacket pending;
        pending.index = planned.index;
        pending.targets.reserve(planned.targets.size());
        for (auto const& target : planned.targets) {
            pending.targets.emplace_back(toChunkPos(target));
        }
        pending.dependencies.reserve(planned.dependencies.size());
        for (auto const& dependency : planned.dependencies) {
            pending.dependencies.emplace_back(toChunkPos(dependency));
        }

        if (planned.needsFiltering) {
            auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::SubChunkPacket);
            if (!packet) {
                if (isCrossVersionMode()) {
                    recordDroppedPacket();
                    continue;
                }
                getLogger().error("Unable to create a SubChunk packet while preparing replay streaming");
                return false;
            }
            auto const* cachedPayload = resolveChunkPacket(pending.index, false);
            if (!cachedPayload) {
                if (isCrossVersionMode()) {
                    recordDroppedPacket();
                    continue;
                }
                getLogger().error("Missing replay SubChunk packet {} while preparing streaming", pending.index);
                return false;
            }
            ReadOnlyBinaryStream stream(*cachedPayload, false);
            if (!packet->read(stream) || !stream.ensureReadCompleted() || !packet->mHandler) {
                if (isCrossVersionMode()) {
                    recordDroppedPacket();
                    continue;
                }
                getLogger().error(
                    "Unable to decode replay SubChunk packet {} while preparing streaming",
                    pending.index
                );
                return false;
            }
            auto&                                           decoded = static_cast<SubChunkPacket&>(*packet);
            auto const&                                     entries = *decoded.mSubChunkData;
            auto const&                                     center  = *decoded.mCenterPos;
            std::vector<SubChunkPacket::SubChunkPacketData> playableEntries;
            playableEntries.reserve(planned.playableCount);
            for (auto const& entry : entries) {
                auto const result = static_cast<SubChunkPacket::SubChunkRequestResult const&>(entry.mResult);
                if (!isSuccessfulSubChunkResult(result)) continue;
                auto const&    offset = *entry.mSubChunkPosOffset;
                ChunkPos const target{center.x + static_cast<int>(offset.mX), center.z + static_cast<int>(offset.mZ)};
                if (std::find(pending.targets.begin(), pending.targets.end(), target) == pending.targets.end()) {
                    continue;
                }
                playableEntries.emplace_back(entry);
            }
            *decoded.mSubChunkData = std::move(playableEntries);
            BinaryStream filteredPayload;
            decoded.write(filteredPayload);
            pending.payload = std::move(filteredPayload.mBuffer);
        }

        for (auto const& target : pending.targets) {
            ++mRemainingSubChunkPacketsByColumn[target];
        }
        mPendingSubChunkPackets.emplace_back(std::move(pending));
    }
    prepareSubChunkReadiness();
    mPendingSubChunkIndices.clear();

    if (plan.skippedBlobCachePackets != 0) {
        getLogger().warn(
            "Skipped {} replay chunk packets that depend on unavailable server blob-cache data",
            plan.skippedBlobCachePackets
        );
    }

    mPendingSnapshotColumns.clear();
    mPendingSnapshotColumns.reserve(plan.targetColumns.size());
    for (auto& [key, identity] : plan.targetColumns) {
        mPendingSnapshotColumns.emplace(toChunkPos(key), std::move(identity));
    }
    if (mApplyingChunkSnapshot || plan.plannedLevelChunkCount != 0) {
        getLogger().debug(
            "Prepared replay {} chunk batch with {} target columns: {} reused, {} direct, {} native",
            mApplyingChunkSnapshot ? "snapshot" : "timeline",
            mPendingSnapshotColumns.size(),
            mReusedSnapshotColumns,
            mDirectSnapshotColumns.size(),
            plan.plannedLevelChunkCount - mReusedSnapshotColumns - mDirectSnapshotColumns.size()
        );
    }

    mPendingLevelChunkCursor    = 0;
    mPendingSubChunkCursor      = 0;
    std::string const centerKey = std::format(
        "{}|{}|{}|{}|{}|{}|{}",
        followCenter ? "follow" : "snapshot",
        followSubject,
        targetDimensionId,
        centerX,
        centerZ,
        snapshotChunkX,
        snapshotChunkZ
    );
    if (centerKey != mChunkCenterLogKey) {
        mChunkCenterLogKey = centerKey;
        getLogger().debug(
            "replay chunk center center={} subject={} dimension={} centerChunk={},{} snapshotChunk={},{} planned={} "
            "injected={} skipped={}",
            followCenter ? "follow" : "snapshot",
            followSubject.empty() ? "-" : followSubject,
            targetDimensionId,
            centerX,
            centerZ,
            snapshotChunkX,
            snapshotChunkZ,
            plan.plannedLevelChunkCount,
            mPendingLevelChunkIndices.size(),
            plan.skippedBlobCachePackets + plan.skippedDimensionPackets
        );
    }
    mChunkInjectionPlanPrepared = true;
    return true;
}

void WindowsReplayBackend::completeSnapshotChunkInjection() {
    for (auto const& [pos, _] : mPendingSnapshotColumns) {
        mDirtySnapshotColumns.erase(pos);
    }
    mAppliedSnapshotColumns = std::move(mPendingSnapshotColumns);
    mPendingSnapshotColumns.clear();
    mReusableSnapshotColumns.clear();
    mDirectSnapshotColumns.clear();
    mDirectSubChunkColumns.clear();
    mDirectLevelChunkIndices.clear();
    mSnapshotGamePacketPhase = SnapshotGamePacketPhase::StreamingChunks;
    mChunkInjectionPending   = false;
}

bool WindowsReplayBackend::ensureChunkInjectionPlan() {
    if (mChunkInjectionPlanPrepared) return true;
    auto* player = mReplayPlayer;
    if (!player) {
        getLogger().error("Unable to finish replay chunk injection: replay player is unavailable");
        mReplayFailed = true;
        return false;
    }
    auto const& rotation        = player->getRotation();
    auto const& playerPosition  = player->getPosition();
    auto const  exportPhase     = mEngine ? mEngine->exportPhase() : core::replay::ReplayExportTimelinePhase::Inactive;
    auto const  exportViewpoint = mEngine ? mEngine->exportCameraViewpoint() : std::nullopt;
    core::format::PlaybackSnapshotContext ctx{};
    if (exportPhase != core::replay::ReplayExportTimelinePhase::Inactive && exportViewpoint) {
        ctx.x = exportViewpoint->x;
        ctx.y = exportViewpoint->y;
        ctx.z = exportViewpoint->z;
    } else {
        ctx.x = playerPosition.x;
        ctx.y = playerPosition.y;
        ctx.z = playerPosition.z;
    }
    ctx.yaw                  = rotation.y;
    ctx.pitch                = rotation.x;
    mChunkInjectionStartedAt = std::chrono::steady_clock::now();
    if (!prepareChunkInjectionPlan(ctx)) {
        getLogger().error("Unable to prepare the replay chunk injection plan");
        mReplayFailed = true;
        return false;
    }
    mChunkPlanPreparationMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - mChunkInjectionStartedAt).count();
    return true;
}

bool WindowsReplayBackend::tryFinishChunkInjection(
    std::optional<std::chrono::steady_clock::time_point> catchUpDeadline
) {
    if (!mChunkInjectionPending) return true;
    if (mSnapshotGamePacketPhase == SnapshotGamePacketPhase::WaitingAfterPlayerList) {
        // A seek is waiting on these, so it drains them in one pass instead of spreading them over client ticks.
        bool const exportSeek = mEngine ? mEngine->isExportSeekRequested() : mSeekIsExport;
        bool const seeking    = (mSeekTargetTick >= 0 || (mEngine && mEngine->activeSeekTarget() >= 0)) && !exportSeek;
        auto const deadline =
            std::chrono::steady_clock::now() + (seeking ? kSeekEntityPacketBudget : kSnapshotGamePacketBudget);
        if (!flushPendingSnapshotGamePackets(
                false,
                seeking ? std::numeric_limits<size_t>::max() : SNAPSHOT_GAME_PACKETS_PER_TICK,
                deadline
            )) {
            mReplayFailed = true;
            return false;
        }
        if (!mPendingSnapshotGamePackets.empty()) {
            return false;
        }
        if (seeking) {
            completeSnapshotChunkInjection();
            return true;
        }
        mSnapshotGamePacketPhase = SnapshotGamePacketPhase::WaitingAfterEntities;
        return false;
    }
    if (mSnapshotGamePacketPhase == SnapshotGamePacketPhase::WaitingAfterEntities) {
        completeSnapshotChunkInjection();
        return true;
    }
    if (!ensureChunkInjectionPlan()) return false;

    bool const   completionProgress = mChunkCompletionObserved.exchange(false, std::memory_order_acq_rel);
    size_t const levelCursorBefore  = mPendingLevelChunkCursor;
    size_t const subCursorBefore    = mPendingSubChunkCursor;
    bool const   newTick            = mChunkInjectionTicks == 0 || mChunkInjectionCountedSerial != mSessionTickSerial;
    if (newTick) {
        ++mChunkInjectionTicks;
        mChunkInjectionCountedSerial = mSessionTickSerial;
    }
    auto const injectionStarted = std::chrono::steady_clock::now();
    // A seek shares one deadline across its whole catch-up; normal playback keeps the per-tick frame budget.
    auto const perTickBudget           = mCenterChunksReady ? kOuterChunkInjectionBudget : kCenterChunkInjectionBudget;
    auto const deadline                = catchUpDeadline ? *catchUpDeadline : injectionStarted + perTickBudget;
    size_t     injectedSubChunkPackets = 0;
    if (!injectReadySubChunkPackets(injectedSubChunkPackets, deadline) || !injectPendingLevelChunks(deadline)) {
        return false;
    }
    // LevelChunks injected just above can complete synchronously and unblock SubChunk packets.
    if (!injectReadySubChunkPackets(injectedSubChunkPackets, deadline)) {
        return false;
    }
    updateCenterChunkReadiness();
    mChunkInjectionDurationsMs.emplace_back(
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - injectionStarted).count()
    );

    size_t completedAfter;
    size_t inFlight;
    {
        std::scoped_lock lock(mPendingLevelChunksMutex);
        completedAfter = mCompletedLevelChunkPositions.size();
        inFlight       = mPendingLevelChunks.size();
    }

    bool const allLevelsInjected    = mPendingLevelChunkCursor >= mPendingLevelChunkIndices.size();
    bool const allSubChunksInjected = mPendingSubChunkCursor >= mPendingSubChunkPackets.size();
    if (allLevelsInjected && inFlight == 0 && allSubChunksInjected) return finishChunkInjection();

    bool const madeProgress = completionProgress || mPendingLevelChunkCursor != levelCursorBefore
                           || mPendingSubChunkCursor != subCursorBefore;
    if (madeProgress) mChunkInjectionIdleTicks = 0;
    else if (newTick) ++mChunkInjectionIdleTicks;

    if (newTick && (mChunkInjectionTicks == 1 || mChunkInjectionTicks % 20 == 0)) {
        getLogger().debug(
            "Streaming replay chunks: LevelChunk {}/{} queued, {} completed, {} in flight; SubChunk {}/{} injected",
            mPendingLevelChunkCursor,
            mPendingLevelChunkIndices.size(),
            completedAfter,
            inFlight,
            mPendingSubChunkCursor,
            mPendingSubChunkPackets.size()
        );
    }
    if (mChunkInjectionIdleTicks >= CHUNK_INJECTION_STALL_TIMEOUT_TICKS) {
        getLogger().error(
            "Replay chunk streaming made no progress for {} ticks ({} LevelChunks in flight, SubChunk {}/{}, {} "
            "waiting for native subchunk processing)",
            mChunkInjectionIdleTicks,
            inFlight,
            mPendingSubChunkCursor,
            mPendingSubChunkPackets.size(),
            mBusySubChunkPackets
        );
        mReplayFailed = true;
    }
    return false;
}

std::optional<size_t> WindowsReplayBackend::levelChunksInFlightLimit() const {
    bool const exportSeek = mEngine ? mEngine->isExportSeekRequested() : mSeekIsExport;
    if ((mSeekTargetTick >= 0 || (mEngine && mEngine->activeSeekTarget() >= 0)) && !exportSeek) {
        return std::nullopt;
    }
    return MAX_LEVEL_CHUNKS_IN_FLIGHT;
}

bool WindowsReplayBackend::injectPendingLevelChunks(std::chrono::steady_clock::time_point deadline) {
    size_t                      processed     = 0;
    std::optional<size_t> const inFlightLimit = levelChunksInFlightLimit();
    while (mPendingLevelChunkCursor < mPendingLevelChunkIndices.size()) {
        if (processed != 0 && std::chrono::steady_clock::now() >= deadline) {
            break;
        }

        int const  index  = mPendingLevelChunkIndices[mPendingLevelChunkCursor];
        bool const direct = mDirectLevelChunkIndices.contains(index);
        if (!direct && inFlightLimit) {
            std::scoped_lock lock(mPendingLevelChunksMutex);
            if (mPendingLevelChunks.size() >= *inFlightLimit) {
                break;
            }
        }

        auto const* cachedPayload = resolveChunkPacket(index, true);
        bool        applied       = false;
        if (!cachedPayload) {
            applied = false;
        } else if (direct) {
            applied = applyRequestModeLevelChunkDirect(*cachedPayload);
            if (!applied) {
                getLogger().debug("Direct replay LevelChunk update unavailable; using native loading");
                mDirectLevelChunkIndices.erase(index);
                continue;
            }
        } else {
            applied = injectChunkPacket(*cachedPayload, MinecraftPacketIds::FullChunkData);
        }
        if (!applied) {
            if (isCrossVersionMode()) {
                getLogger().warn(
                    "Dropping replay LevelChunk packet {} of {} after {} failure",
                    mPendingLevelChunkCursor,
                    mPendingLevelChunkIndices.size(),
                    direct ? "direct apply" : "injection"
                );
                recordDroppedPacket();
                ++mPendingLevelChunkCursor;
                ++processed;
                continue;
            }
            getLogger().error(
                "Unable to {} replay LevelChunk packet {} of {}",
                direct ? "apply directly" : "inject",
                mPendingLevelChunkCursor,
                mPendingLevelChunkIndices.size()
            );
            mReplayFailed = true;
            return false;
        }
        ++mPendingLevelChunkCursor;
        ++processed;
    }
    return true;
}

bool WindowsReplayBackend::injectReadySubChunkPackets(
    size_t&                               injectedPackets,
    std::chrono::steady_clock::time_point deadline
) {
    std::vector<ChunkPos> completed;
    for (;;) {
        {
            std::scoped_lock lock(mPendingLevelChunksMutex);
            completed.swap(mNewlyCompletedLevelChunkPositions);
        }
        for (auto const& pos : completed) {
            auto waiting = mSubChunkPacketsAwaitingColumn.find(pos);
            if (waiting == mSubChunkPacketsAwaitingColumn.end()) continue;
            for (size_t const index : waiting->second) {
                if (--mUnmetSubChunkDependencies[index] == 0) mReadySubChunkPackets.push(index);
            }
            mSubChunkPacketsAwaitingColumn.erase(waiting);
        }
        completed.clear();
        if (mReadySubChunkPackets.empty()) return true;

        // Packets whose subchunks are still being processed natively wait for a later injection pass. Later packets
        // for the same columns wait with them so the updates keep their recorded order.
        std::vector<size_t>          busy;
        std::unordered_set<ChunkPos> busyColumns;
        auto const                   requeueBusy = [&] {
            for (size_t const index : busy) mReadySubChunkPackets.push(index);
            mBusySubChunkPackets = busy.size();
        };
        // Injection completes columns synchronously, so new completions are collected again once these are drained.
        while (!mReadySubChunkPackets.empty()) {
            if (std::chrono::steady_clock::now() >= deadline) {
                requeueBusy();
                return true;
            }
            size_t const index = mReadySubChunkPackets.top();
            mReadySubChunkPackets.pop();
            auto&      pending  = mPendingSubChunkPackets[index];
            bool const waitsFor = std::any_of(pending.targets.begin(), pending.targets.end(), [&](ChunkPos const& pos) {
                return busyColumns.contains(pos);
            });
            auto const result =
                waitsFor ? SubChunkApplyResult::TargetBusy : injectReadySubChunkPacket(pending, injectedPackets);
            if (result == SubChunkApplyResult::Failed) {
                requeueBusy();
                return false;
            }
            if (result == SubChunkApplyResult::TargetBusy) {
                busy.emplace_back(index);
                busyColumns.insert(pending.targets.begin(), pending.targets.end());
            }
        }
        if (!busy.empty()) {
            requeueBusy();
            return true;
        }
        mBusySubChunkPackets = 0;
    }
}

void WindowsReplayBackend::prepareSubChunkReadiness() {
    clearSubChunkReadiness();
    mUnmetSubChunkDependencies.assign(mPendingSubChunkPackets.size(), 0);
    std::scoped_lock lock(mPendingLevelChunksMutex);
    // Completions after this point are reported through mNewlyCompletedLevelChunkPositions.
    mNewlyCompletedLevelChunkPositions.clear();
    for (size_t index = 0; index < mPendingSubChunkPackets.size(); ++index) {
        for (auto const& dependency : mPendingSubChunkPackets[index].dependencies) {
            if (mCompletedLevelChunkPositions.contains(dependency)) continue;
            ++mUnmetSubChunkDependencies[index];
            mSubChunkPacketsAwaitingColumn[dependency].emplace_back(index);
        }
        if (mUnmetSubChunkDependencies[index] == 0) mReadySubChunkPackets.push(index);
    }
}

void WindowsReplayBackend::clearSubChunkReadiness() {
    mReadySubChunkPackets = {};
    mSubChunkPacketsAwaitingColumn.clear();
    mUnmetSubChunkDependencies.clear();
}

WindowsReplayBackend::SubChunkApplyResult
WindowsReplayBackend::injectReadySubChunkPacket(PendingSubChunkPacket& pending, size_t& injectedPackets) {
    bool const       direct = std::all_of(pending.targets.begin(), pending.targets.end(), [this](ChunkPos const& pos) {
        return mDirectSubChunkColumns.contains(pos) || mDirectSnapshotColumns.contains(pos)
            || mReusableSnapshotColumns.contains(pos);
    });
    std::string_view payload;
    if (!pending.payload.empty()) {
        payload = pending.payload;
    } else if (auto const* cached = resolveChunkPacket(pending.index, false)) {
        payload = *cached;
    } else {
        if (isCrossVersionMode()) {
            recordDroppedPacket();
            pending.injected = true;
            ++mPendingSubChunkCursor;
            for (auto const& target : pending.targets) {
                auto remaining = mRemainingSubChunkPacketsByColumn.find(target);
                if (remaining != mRemainingSubChunkPacketsByColumn.end() && remaining->second != 0) {
                    --remaining->second;
                }
            }
            return SubChunkApplyResult::Applied;
        }
        getLogger().error("Missing cached replay SubChunk packet {}", pending.index);
        mReplayFailed = true;
        return SubChunkApplyResult::Failed;
    }
    bool applied = false;
    if (direct) {
        auto const result = applySubChunkDirect(payload);
        if (result == SubChunkApplyResult::TargetBusy) return result;
        applied = result == SubChunkApplyResult::Applied;
    } else {
        applied = injectChunkPacket(payload, MinecraftPacketIds::SubChunkPacket);
    }
    // Native SubChunk handling only accepts subchunks waiting for a response, so it cannot disturb a subchunk that
    // is still being processed.
    if (direct && !applied) {
        getLogger().debug("Direct replay SubChunk update unavailable; using native loading");
        for (auto const& target : pending.targets) {
            mDirectSubChunkColumns.erase(target);
            mDirectSnapshotColumns.erase(target);
        }
        applied = injectChunkPacket(payload, MinecraftPacketIds::SubChunkPacket);
    }
    if (!applied) {
        if (isCrossVersionMode()) {
            getLogger().warn(
                "Dropping replay SubChunk packet {} after {} failure",
                pending.index,
                direct ? "direct apply" : "injection"
            );
            recordDroppedPacket();
            pending.injected = true;
            ++mPendingSubChunkCursor;
            for (auto const& target : pending.targets) {
                auto remaining = mRemainingSubChunkPacketsByColumn.find(target);
                if (remaining != mRemainingSubChunkPacketsByColumn.end() && remaining->second != 0) {
                    --remaining->second;
                }
            }
            return SubChunkApplyResult::Applied;
        }
        getLogger()
            .error("Unable to {} replay SubChunk packet {}", direct ? "apply directly" : "inject", pending.index);
        mReplayFailed = true;
        return SubChunkApplyResult::Failed;
    }

    pending.injected = true;
    ++mPendingSubChunkCursor;
    ++injectedPackets;
    for (auto const& target : pending.targets) {
        auto remaining = mRemainingSubChunkPacketsByColumn.find(target);
        if (remaining != mRemainingSubChunkPacketsByColumn.end() && remaining->second != 0) {
            --remaining->second;
        }
    }
    return SubChunkApplyResult::Applied;
}

void WindowsReplayBackend::updateCenterChunkReadiness() {
    if (mCenterChunksReady || mCenterChunkPositions.empty()) return;

    std::unordered_set<ChunkPos> completed;
    {
        std::scoped_lock lock(mPendingLevelChunksMutex);
        completed = mCompletedLevelChunkPositions;
    }
    for (auto const& pos : mCenterChunkPositions) {
        if (!completed.contains(pos)) return;
        auto remaining = mRemainingSubChunkPacketsByColumn.find(pos);
        if (remaining != mRemainingSubChunkPacketsByColumn.end() && remaining->second != 0) return;
    }

    mCenterChunksReady = true;
    auto const elapsed =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - mChunkInjectionStartedAt);
    size_t const queuedCenterColumns = static_cast<size_t>(
        std::count_if(mCenterChunkPositions.begin(), mCenterChunkPositions.end(), [this](ChunkPos const& pos) {
            return !mReusableSnapshotColumns.contains(pos);
        })
    );
    size_t const queuedOuterColumns = mPendingLevelChunkIndices.size() - queuedCenterColumns;
    getLogger().debug(
        "Replay center ready with {} columns in {:.3f} ms after {} ticks; streaming {} outer columns",
        mCenterChunkPositions.size(),
        elapsed.count(),
        mChunkInjectionTicks,
        queuedOuterColumns
    );
}

bool WindowsReplayBackend::finishChunkInjection() {
    // Native request-mode loading can reuse a column without replacing its biomes.
    // Apply only the last packet per column, after all native work has finished.
    for (int index : mPendingLevelChunkIndices) {
        if (mDirectLevelChunkIndices.contains(index)) continue;
        if (auto const* meta = getOrDecodeChunkPacketMeta(index, true); meta && !meta->clientNeedsToRequestSubchunks) {
            continue;
        }
        auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::FullChunkData);
        if (!packet) {
            if (isCrossVersionMode()) {
                recordDroppedPacket();
                continue;
            }
            mReplayFailed = true;
            return false;
        }
        auto const* cachedPayload = resolveChunkPacket(index, true);
        if (!cachedPayload) {
            if (isCrossVersionMode()) {
                recordDroppedPacket();
                continue;
            }
            mReplayFailed = true;
            return false;
        }
        ReadOnlyBinaryStream stream(*cachedPayload, false);
        if (!packet->read(stream) || !stream.ensureReadCompleted()) {
            if (isCrossVersionMode()) {
                recordDroppedPacket();
                continue;
            }
            mReplayFailed = true;
            return false;
        }
        auto const& levelChunk = static_cast<LevelChunkPacket const&>(*packet);
        if (levelChunkNeedsSubchunks(levelChunk) && !applyRequestModeLevelChunkData(levelChunk)) {
            auto const& pos = *levelChunk.mPos;
            if (isCrossVersionMode()) {
                getLogger().warn("Dropping replay chunk metadata restore at ({}, {})", pos.x, pos.z);
                recordDroppedPacket();
                continue;
            }
            getLogger().error("Unable to restore replay chunk metadata at ({}, {})", pos.x, pos.z);
            mReplayFailed = true;
            return false;
        }
    }
    updateCenterChunkReadiness();
    bool const applyingSnapshot = mApplyingChunkSnapshot;
    mSeekDeferral.setDimensionEntryChunks(false);

    size_t completedLevelChunks;
    size_t retainedReplayChunks;
    {
        std::scoped_lock lock(mPendingLevelChunksMutex);
        completedLevelChunks = mCompletedLevelChunkPositions.size();
        retainedReplayChunks = mRetainedReplayChunks.size();
    }
    auto const elapsed =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - mChunkInjectionStartedAt);
    double injectionP95Ms = 0.0;
    double injectionMaxMs = 0.0;
    if (!mChunkInjectionDurationsMs.empty()) {
        auto sortedDurations = mChunkInjectionDurationsMs;
        std::sort(sortedDurations.begin(), sortedDurations.end());
        size_t const p95Index = (sortedDurations.size() * 95 + 99) / 100 - 1;
        injectionP95Ms        = sortedDurations[p95Index];
        injectionMaxMs        = sortedDurations.back();
    }

    if (applyingSnapshot) {
        mSnapshotChunks        = std::move(mApplyingSnapshotChunks);
        mApplyingChunkSnapshot = false;
    }

    if (applyingSnapshot
        && !flushPendingSnapshotGamePackets(
            true,
            std::numeric_limits<size_t>::max(),
            std::chrono::steady_clock::time_point::max()
        )) {
        mReplayFailed = true;
        return false;
    }
    if (applyingSnapshot && !applyPendingSnapshotLocalPlayer()) {
        mReplayFailed = true;
        return false;
    }

    if (applyingSnapshot) {
        getLogger().debug(
            "Applied replay snapshot in {:.3f} ms after {} ticks with {} reused columns, {} direct and {} native "
            "LevelChunks ({} completed), and {} direct SubChunk packets ({} entries) plus {} native packets ({} "
            "entries); plan {:.3f} ms, injection tick p95 {:.3f} ms, max {:.3f} ms",
            elapsed.count(),
            mChunkInjectionTicks,
            mReusedSnapshotColumns,
            mDirectLevelChunks,
            mInjectedLevelChunks,
            completedLevelChunks,
            mDirectSubChunkPackets,
            mDirectSubChunkEntries,
            mInjectedSubChunkPackets,
            mInjectedSubChunkEntries,
            mChunkPlanPreparationMs,
            injectionP95Ms,
            injectionMaxMs
        );
    } else if (mInjectedLevelChunks != 0 || mDirectLevelChunks != 0) {
        getLogger().debug(
            "Applied replay timeline chunks in {:.3f} ms after {} ticks with {} LevelChunks and {} SubChunk "
            "packets ({} entries); {} replay columns retained",
            elapsed.count(),
            mChunkInjectionTicks,
            mInjectedLevelChunks,
            mInjectedSubChunkPackets,
            mInjectedSubChunkEntries,
            retainedReplayChunks
        );
    } else {
        getLogger().debug(
            "Applied replay timeline SubChunks in {:.3f} ms after {} ticks with {} packets ({} entries)",
            elapsed.count(),
            mChunkInjectionTicks,
            mInjectedSubChunkPackets,
            mInjectedSubChunkEntries
        );
    }

    mPendingLevelChunkIndices.clear();
    mPendingSubChunkIndices.clear();
    mPendingSubChunkPackets.clear();
    clearSubChunkReadiness();
    mSeekDeferral.setFlushedBatch(false);
    mCenterChunkPositions.clear();
    mRemainingSubChunkPacketsByColumn.clear();
    {
        std::scoped_lock lock(mPendingLevelChunksMutex);
        mPendingLevelChunks.clear();
        mCompletedLevelChunkPositions.clear();
        mNewlyCompletedLevelChunkPositions.clear();
    }
    mPendingLevelChunkCursor    = 0;
    mPendingSubChunkCursor      = 0;
    mChunkInjectionTicks        = 0;
    mChunkInjectionIdleTicks    = 0;
    mChunkInjectionPlanPrepared = false;
    mSnapshotGamePacketPhase =
        applyingSnapshot ? SnapshotGamePacketPhase::WaitingAfterPlayerList : SnapshotGamePacketPhase::StreamingChunks;
    mChunkInjectionDurationsMs.clear();
    mChunkPlanPreparationMs = 0.0;

    if (!applyingSnapshot) {
        // A seek re-sends the same columns repeatedly, so record what landed; dirty marks must survive for replay.
        for (auto& [pos, identity] : mPendingSnapshotColumns) {
            if (identity.levelChunkIndex < 0) mDirtySnapshotColumns.emplace(pos);
            else mAppliedSnapshotColumns.insert_or_assign(pos, std::move(identity));
        }
        mPendingSnapshotColumns.clear();
        mReusableSnapshotColumns.clear();
        mDirectSnapshotColumns.clear();
        mDirectSubChunkColumns.clear();
        mDirectLevelChunkIndices.clear();
        mInjectedLevelChunks     = 0;
        mInjectedSubChunkPackets = 0;
        mInjectedSubChunkEntries = 0;
        mReusedSnapshotColumns   = 0;
        mDirectLevelChunks       = 0;
        mDirectSubChunkPackets   = 0;
        mDirectSubChunkEntries   = 0;
        mChunkInjectionPending   = false;
        if (mSeekDeferral.timelineStreaming()) mSeekDeferral.finishStreamingBatch();
        // Block updates held behind a merged seek or streaming batch go on top of the data that just landed.
        if (mSeekDeferral.hasReleasedPackets() && !releaseSeekPackets()) {
            mReplayFailed = true;
            return false;
        }
        return true;
    }

    // Preserve the 1-tick PlayerList -> remote AddPlayer skin timing when remote players are queued;
    // when an interactive seek has no remote AddPlayer packets left, drain non-player snapshot packets now.
    bool const exportSeek = mEngine ? mEngine->isExportSeekRequested() : mSeekIsExport;
    bool const seeking    = (mSeekTargetTick >= 0 || (mEngine && mEngine->activeSeekTarget() >= 0)) && !exportSeek;
    bool const hasPendingRemotePlayers =
        std::any_of(mPendingSnapshotGamePackets.begin(), mPendingSnapshotGamePackets.end(), [](auto const& entry) {
            return entry.first == MinecraftPacketIds::AddPlayer;
        });
    if (seeking && !hasPendingRemotePlayers) {
        if (!mPendingSnapshotGamePackets.empty()) {
            auto const deadline = std::chrono::steady_clock::now() + kSeekEntityPacketBudget;
            if (!flushPendingSnapshotGamePackets(false, std::numeric_limits<size_t>::max(), deadline)) {
                mReplayFailed = true;
                return false;
            }
        }
        if (mPendingSnapshotGamePackets.empty()) {
            completeSnapshotChunkInjection();
            return true;
        }
    }

    return false;
}

void WindowsReplayBackend::compactPendingChunkInjectionQueue() {
    if (!mChunkInjectionPlanPrepared) return;

    if (mPendingLevelChunkCursor > 0) {
        auto const eraseCount = std::min(mPendingLevelChunkCursor, mPendingLevelChunkIndices.size());
        mPendingLevelChunkIndices.erase(
            mPendingLevelChunkIndices.begin(),
            mPendingLevelChunkIndices.begin() + static_cast<std::ptrdiff_t>(eraseCount)
        );
        mPendingLevelChunkCursor = 0;
    }

    std::vector<int> remainingSubChunkIndices;
    remainingSubChunkIndices.reserve(mPendingSubChunkPackets.size());
    for (auto const& pending : mPendingSubChunkPackets) {
        if (!pending.injected && pending.index >= 0) {
            remainingSubChunkIndices.push_back(pending.index);
        }
    }
    if (!remainingSubChunkIndices.empty()) {
        remainingSubChunkIndices
            .insert(remainingSubChunkIndices.end(), mPendingSubChunkIndices.begin(), mPendingSubChunkIndices.end());
        mPendingSubChunkIndices = std::move(remainingSubChunkIndices);
    }
    mPendingSubChunkPackets.clear();
    clearSubChunkReadiness();
    mPendingSubChunkCursor      = 0;
    mChunkInjectionPlanPrepared = false;
}

void WindowsReplayBackend::enqueueCachedChunkPacket(int index, bool levelChunk) {
    if (resolveChunkPacket(index, levelChunk) == nullptr) {
        if (isCrossVersionMode()) {
            recordDroppedPacket();
        } else {
            mReplayFailed = true;
        }
        return;
    }
    if (deferSeekChunk(index, levelChunk)) return;
    if (!mChunkInjectionPending) {
        mChunkInjectionTicks     = 0;
        mChunkInjectionIdleTicks = 0;
        mCenterChunksReady       = false;
        mSnapshotGamePacketPhase = SnapshotGamePacketPhase::StreamingChunks;
        mSeekDeferral.setTimelineStreaming(canStreamTimelineChunks());
    } else {
        compactPendingChunkInjectionQueue();
    }
    if (mSeekDeferral.timelineStreaming()) trackStreamingChunk(index, levelChunk);
    if (levelChunk) mPendingLevelChunkIndices.emplace_back(index);
    else mPendingSubChunkIndices.emplace_back(index);
    mChunkInjectionPending      = true;
    mChunkInjectionPlanPrepared = false;
}

// Each timeline batch stops catch-up until the client finishes loading it, and a seek crosses many batches that
// re-send the same columns. Held back, they load as one batch with only the latest data per column.
bool WindowsReplayBackend::seekChunkDeferralOpen() const {
    bool const exportSeek = mEngine ? mEngine->isExportSeekRequested() : mSeekIsExport;
    bool const seeking    = mSeekTargetTick >= 0 || (mEngine && mEngine->activeSeekTarget() >= 0);
    if (!seeking || exportSeek || mIsProcessingSnapshot || mApplyingChunkSnapshot || pendingReplayDimension()) {
        return false;
    }
    // A batch already loading is left to finish; holding starts again once it lands.
    return mSeekDeferral.chunksDeferred() || !mChunkInjectionPending;
}

bool WindowsReplayBackend::deferSeekChunk(int index, bool levelChunk) {
    // A deferral cannot outlive the conditions that close it, or the held data would land over newer packets.
    bool const exportSeek = mEngine ? mEngine->isExportSeekRequested() : mSeekIsExport;
    if (mSeekDeferral.chunksDeferred()
        && (exportSeek || mIsProcessingSnapshot || mApplyingChunkSnapshot || pendingReplayDimension())) {
        flushSeekChunks();
        if (mReplayFailed) return false;
    }
    if (!seekChunkDeferralOpen()) return false;
    auto const* replayDimension = mReplayDimension.load(std::memory_order_acquire);
    if (!replayDimension) return false;

    auto const* meta = getOrDecodeChunkPacketMeta(index, levelChunk);
    if (!meta) {
        if (isCrossVersionMode()) {
            recordDroppedPacket();
            return true;
        }
        return false;
    }

    bool const skipped = meta->cacheEnabled || meta->dimensionId != replayDimension->getDimensionId();
    return mSeekDeferral.defer(true, index, recordedSeekChunk(*meta, levelChunk), skipped);
}

// A block update for a held column would land under the older chunk data, so it waits for that data.
bool WindowsReplayBackend::holdSeekBlockPacket(Packet const& packet, std::string_view payload) {
    std::optional<BlockPos> target;
    switch (packet.getId()) {
    case MinecraftPacketIds::UpdateBlock:
        target = *static_cast<UpdateBlockPacket const&>(packet).mPos;
        break;
    case MinecraftPacketIds::UpdateBlockSynced:
        target = *static_cast<UpdateBlockSyncedPacket const&>(packet).mPos;
        break;
    case MinecraftPacketIds::UpdateSubChunkBlocks: {
        // The entries carry block positions of one sub chunk; the header position is not guaranteed to be one.
        auto const& subChunk = static_cast<UpdateSubChunkBlocksPacket const&>(packet);
        auto const& changed  = *subChunk.mBlocksChanged;
        if (!changed.mStandards->empty()) target = *changed.mStandards->front().mPos;
        else if (!changed.mExtras->empty()) target = *changed.mExtras->front().mPos;
        else target = *subChunk.mSubChunkBlockPosition;
        break;
    }
    case MinecraftPacketIds::BlockActorData:
        target = *static_cast<BlockActorDataPacket const&>(packet).mPos;
        break;
    case MinecraftPacketIds::TileEvent:
        target = *static_cast<BlockEventPacket const&>(packet).mPos;
        break;
    default:
        break;
    }
    if (!target) return false;

    ChunkPos const                     column{target->x >> 4, target->z >> 4};
    int const                          y = target->y >> 4;
    core::replay::ChunkColumnKey const key{column.x, column.z};
    if (!mSeekDeferral.holdsColumn(key) && !mSeekDeferral.holdsSubChunk(key, y)) return false;

    // A dropped update still leaves the column changed since the snapshot that a later seek may reuse.
    invalidateSnapshotColumns(packet);
    return mSeekDeferral.holdBlockPacket(static_cast<uint16_t>(packet.getId()), std::string(payload), key, y);
}

bool WindowsReplayBackend::canStreamTimelineChunks() const {
    bool const exportSeek  = mEngine ? mEngine->isExportSeekRequested() : mSeekIsExport;
    bool const seeking     = mSeekTargetTick >= 0 || (mEngine && mEngine->activeSeekTarget() >= 0);
    auto const exportPhase = mEngine ? mEngine->exportPhase() : core::replay::ReplayExportTimelinePhase::Inactive;
    return !mIsProcessingSnapshot && !mApplyingChunkSnapshot && !seeking && !exportSeek
        && exportPhase == core::replay::ReplayExportTimelinePhase::Inactive && !pendingReplayDimension()
        && !mSeekDeferral.dimensionEntryChunks();
}

// Records the places a streaming batch rewrites, the same way a seek records the chunks it holds back.
void WindowsReplayBackend::trackStreamingChunk(int index, bool levelChunk) {
    auto const* replayDimension = mReplayDimension.load(std::memory_order_acquire);
    if (!replayDimension) return;
    auto const* meta = getOrDecodeChunkPacketMeta(index, levelChunk);
    if (!meta) return;
    bool const skipped = meta->cacheEnabled || meta->dimensionId != replayDimension->getDimensionId();
    mSeekDeferral.trackStreaming(recordedSeekChunk(*meta, levelChunk), skipped);
}

// The recording sends a column before the entities in it. A column still queued in the streaming batch goes to the
// client ahead of the entity, as it did when recorded, instead of stopping playback until the batch lands.
bool WindowsReplayBackend::injectStreamingLevelChunk(ChunkPos const& column) {
    if (!mSeekDeferral.holdsColumn(core::replay::ChunkColumnKey{column.x, column.z})) return true;
    if (!ensureChunkInjectionPlan()) return false;

    auto const queuedBegin = mPendingLevelChunkIndices.begin() + static_cast<std::ptrdiff_t>(mPendingLevelChunkCursor);
    auto const queued      = std::find_if(queuedBegin, mPendingLevelChunkIndices.end(), [&](int index) {
        auto const* meta = getOrDecodeChunkPacketMeta(index, true);
        return meta && meta->pos == column;
    });
    if (queued == mPendingLevelChunkIndices.end()) return true;
    std::rotate(queuedBegin, queued, queued + 1);

    int const   index         = mPendingLevelChunkIndices[mPendingLevelChunkCursor];
    auto const* cachedPayload = resolveChunkPacket(index, true);
    if (!cachedPayload) {
        if (isCrossVersionMode()) {
            recordDroppedPacket();
            ++mPendingLevelChunkCursor;
            return true;
        }
        getLogger().error("Missing replay LevelChunk at ({}, {}) ahead of its entity", column.x, column.z);
        mReplayFailed = true;
        return false;
    }
    bool direct = mDirectLevelChunkIndices.contains(index);
    if (direct && !applyRequestModeLevelChunkDirect(*cachedPayload)) {
        getLogger().debug("Direct replay LevelChunk update unavailable; using native loading");
        mDirectLevelChunkIndices.erase(index);
        direct = false;
    }
    if (!direct && !injectChunkPacket(*cachedPayload, MinecraftPacketIds::FullChunkData)) {
        if (isCrossVersionMode()) {
            getLogger().warn(
                "Dropping replay LevelChunk at ({}, {}) ahead of its entity after injection failure",
                column.x,
                column.z
            );
            recordDroppedPacket();
            ++mPendingLevelChunkCursor;
            return true;
        }
        getLogger().error("Unable to inject replay LevelChunk at ({}, {}) ahead of its entity", column.x, column.z);
        mReplayFailed = true;
        return false;
    }
    ++mPendingLevelChunkCursor;
    return true;
}

void WindowsReplayBackend::flushSeekChunks() {
    // A failed-only SubChunk placed nothing, but the session still replays it whole.
    auto const flushed =
        mSeekDeferral.flush(core::replay::ReplaySeekDeferralState::FlushOptions{.replayFailedOnly = true});
    if (!flushed.hadDeferred) return;

    auto const       levelIndices = flushed.levelChunkIndices;
    std::vector<int> subIndices;
    subIndices.reserve(flushed.subChunks.size());
    for (auto const& deferred : flushed.subChunks) {
        if (!deferred.partial) {
            subIndices.push_back(deferred.index);
            continue;
        }
        // Most packets are either fully current or fully replaced, so only a partial overlap is decoded again.
        size_t superseded = 0;
        for (bool const keep : deferred.keepEntryMask) {
            if (!keep) ++superseded;
        }
        auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::SubChunkPacket);
        if (!packet) {
            if (isCrossVersionMode()) {
                recordDroppedPacket();
                continue;
            }
            mReplayFailed = true;
            return;
        }
        auto const* cachedPayload = resolveChunkPacket(deferred.index, false);
        if (!cachedPayload) {
            if (isCrossVersionMode()) {
                recordDroppedPacket();
                continue;
            }
            mReplayFailed = true;
            return;
        }
        ReadOnlyBinaryStream stream(*cachedPayload, false);
        if (!packet->read(stream) || !stream.ensureReadCompleted()) {
            if (isCrossVersionMode()) {
                recordDroppedPacket();
                continue;
            }
            mReplayFailed = true;
            return;
        }
        auto& subChunk = static_cast<SubChunkPacket&>(*packet);
        auto& entries  = *subChunk.mSubChunkData;
        if (entries.size() != deferred.keepEntryMask.size()) {
            if (isCrossVersionMode()) {
                recordDroppedPacket();
                continue;
            }
            mReplayFailed = true;
            return;
        }
        std::vector<SubChunkPacket::SubChunkPacketData> kept;
        kept.reserve(entries.size() - superseded);
        for (size_t i = 0; i < entries.size(); ++i) {
            if (!deferred.keepEntryMask[i]) continue;
            kept.push_back(entries[i]);
        }
        entries = std::move(kept);
        BinaryStream filtered;
        subChunk.write(filtered);
        subIndices.push_back(cacheInlineChunkPacket(MinecraftPacketIds::SubChunkPacket, std::move(filtered.mBuffer)));
    }

    if (levelIndices.empty() && subIndices.empty()) {
        if (!releaseSeekPackets()) mReplayFailed = true;
        return;
    }
    if (!mChunkInjectionPending) {
        mChunkInjectionTicks     = 0;
        mChunkInjectionIdleTicks = 0;
        mCenterChunksReady       = false;
        mSnapshotGamePacketPhase = SnapshotGamePacketPhase::StreamingChunks;
    } else {
        compactPendingChunkInjectionQueue();
    }
    // The plan lets a later index win per column, and anything already queued arrived after these were held.
    mPendingLevelChunkIndices.insert(mPendingLevelChunkIndices.begin(), levelIndices.begin(), levelIndices.end());
    mPendingSubChunkIndices.insert(mPendingSubChunkIndices.begin(), subIndices.begin(), subIndices.end());
    mSeekDeferral.setFlushedBatch(true);
    mChunkInjectionPending      = true;
    mChunkInjectionPlanPrepared = false;
}

bool WindowsReplayBackend::releaseSeekPackets() {
    auto const packets = mSeekDeferral.takeReleased();
    for (auto const& packet : packets) {
        if (!applyGamePacketInternal(
                static_cast<MinecraftPacketIds>(packet.id),
                packet.payload,
                packet.recordedLocalPlayer
            )) {
            return false;
        }
    }
    return true;
}

void WindowsReplayBackend::clearSeekChunkDeferral() { mSeekDeferral.clear(); }

int WindowsReplayBackend::cacheInlineChunkPacket(MinecraftPacketIds packetId, std::string payload) {
    bool const isLevelChunk  = (packetId == MinecraftPacketIds::FullChunkData);
    auto&      packetIndices = isLevelChunk ? mInlineLevelChunkPacketIndices : mInlineSubChunkPacketIndices;
    auto&      targetPackets = (!isLevelChunk && !mSubChunkPackets.empty()) ? mSubChunkPackets : mChunkPackets;
    auto const hash          = std::hash<std::string_view>{}(payload);
    auto&      indices       = packetIndices[hash];
    for (int index : indices) {
        if (index >= 0 && static_cast<size_t>(index) < targetPackets.size()
            && targetPackets[static_cast<size_t>(index)] == payload) {
            return index;
        }
    }

    auto const index = static_cast<int>(targetPackets.size());
    targetPackets.emplace_back(std::move(payload));
    indices.emplace_back(index);
    return index;
}

void WindowsReplayBackend::invalidateSnapshotColumns(Packet const& packet) {
    auto invalidate = [this](BlockPos const& pos) { mDirtySnapshotColumns.emplace(ChunkPos{pos}); };

    switch (packet.getId()) {
    case MinecraftPacketIds::UpdateBlock:
        invalidate(*static_cast<UpdateBlockPacket const&>(packet).mPos);
        break;
    case MinecraftPacketIds::UpdateBlockSynced:
        invalidate(*static_cast<UpdateBlockSyncedPacket const&>(packet).mPos);
        break;
    case MinecraftPacketIds::UpdateSubChunkBlocks: {
        auto const& subChunk = static_cast<UpdateSubChunkBlocksPacket const&>(packet);
        auto const& changed  = *subChunk.mBlocksChanged;
        invalidate(*subChunk.mSubChunkBlockPosition);
        for (auto const* blocks : {&*changed.mStandards, &*changed.mExtras}) {
            for (auto const& info : *blocks) invalidate(*info.mPos);
        }
        break;
    }
    case MinecraftPacketIds::BlockActorData:
        invalidate(*static_cast<BlockActorDataPacket const&>(packet).mPos);
        break;
    case MinecraftPacketIds::TileEvent: {
        auto const& pos    = *static_cast<BlockEventPacket const&>(packet).mPos;
        auto const  column = ChunkPos{pos};
        mDirtySnapshotColumns.emplace(column);
        mDirtySnapshotColumns.emplace(column.x - 1, column.z);
        mDirtySnapshotColumns.emplace(column.x + 1, column.z);
        mDirtySnapshotColumns.emplace(column.x, column.z - 1);
        mDirtySnapshotColumns.emplace(column.x, column.z + 1);
        break;
    }
    default:
        break;
    }
}

bool WindowsReplayBackend::applyRequestModeLevelChunkDirect(std::string_view payload) {
    auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::FullChunkData);
    if (!packet) return false;

    ReadOnlyBinaryStream packetStream(payload, false);
    if (!packet->read(packetStream) || !packetStream.ensureReadCompleted()) {
        return false;
    }

    auto const& levelChunk = static_cast<LevelChunkPacket const&>(*packet);
    if (!applyRequestModeLevelChunkData(levelChunk)) return false;

    mDirectSubChunkColumns.emplace(*levelChunk.mPos);
    {
        std::scoped_lock lock(mPendingLevelChunksMutex);
        if (mCompletedLevelChunkPositions.emplace(*levelChunk.mPos).second) {
            mNewlyCompletedLevelChunkPositions.emplace_back(*levelChunk.mPos);
        }
    }
    mChunkCompletionObserved.store(true, std::memory_order_release);
    ++mDirectLevelChunks;
    return true;
}

bool WindowsReplayBackend::applyRequestModeLevelChunkData(LevelChunkPacket const& levelChunk) {
    auto const* replayDimension = mReplayDimension.load(std::memory_order_acquire);
    if (!replayDimension) return false;

    if (static_cast<bool>(levelChunk.mCacheEnabled) || !levelChunkNeedsSubchunks(levelChunk)
        || static_cast<DimensionType const&>(levelChunk.mDimensionId) != replayDimension->getDimensionId()) {
        return false;
    }

    auto const& pos   = *levelChunk.mPos;
    auto        chunk = replayDimension->mChunkSource->getExistingChunk(pos);
    if (!chunk || chunk->mIsEmptyClientChunk
        || chunk->mLoadState->load(std::memory_order_acquire) != ChunkState::Loaded) {
        return false;
    }

    try {
        ReadOnlyBinaryStream levelStream(*levelChunk.mSerializedChunk, false);
        VarIntDataInput      levelInput(levelStream);
        chunk->deserializeBiomes(levelInput, true);
        chunk->deserializeBorderBlocks(levelInput);
        if (!levelStream.ensureReadCompleted()) return false;
    } catch (std::exception const& exception) {
        getLogger()
            .error("Unable to apply replay LevelChunk data directly at ({}, {}): {}", pos.x, pos.z, exception.what());
        return false;
    } catch (...) {
        getLogger().error("Unable to apply replay LevelChunk data directly at ({}, {})", pos.x, pos.z);
        return false;
    }

    return true;
}

WindowsReplayBackend::SubChunkApplyResult WindowsReplayBackend::applySubChunkDirect(std::string_view payload) {
    if (!mNetworkHandler) return SubChunkApplyResult::Failed;
    if (!refreshReplayPlayer()) return SubChunkApplyResult::Failed;
    auto*       localPlayer     = static_cast<LocalPlayer*>(mReplayPlayer);
    auto const* replayDimension = mReplayDimension.load(std::memory_order_acquire);
    if (!replayDimension) return SubChunkApplyResult::Failed;

    auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::SubChunkPacket);
    if (!packet) return SubChunkApplyResult::Failed;

    ReadOnlyBinaryStream stream(payload, false);
    if (!packet->read(stream) || !stream.ensureReadCompleted()) return SubChunkApplyResult::Failed;

    auto const& subChunk = static_cast<SubChunkPacket const&>(*packet);
    if (static_cast<bool>(subChunk.mCacheEnabled)
        || static_cast<DimensionType const&>(subChunk.mDimensionType) != replayDimension->getDimensionId()) {
        return SubChunkApplyResult::Failed;
    }

    auto&       chunkSource = *replayDimension->mChunkSource;
    auto const& center      = *subChunk.mCenterPos;
    auto const  subChunkPos = [&center](SubChunkPacket::SubChunkPacketData const& entry) {
        auto const& offset = *entry.mSubChunkPosOffset;
        return SubChunkPos{
            center.x + static_cast<int>(offset.mX),
            center.y + static_cast<int>(offset.mY),
            center.z + static_cast<int>(offset.mZ),
        };
    };
    auto const loadedSubChunk = [](std::shared_ptr<LevelChunk> const& chunk, short absY) -> SubChunk* {
        return chunk && !chunk->mIsEmptyClientChunk
                    && chunk->mLoadState->load(std::memory_order_acquire) == ChunkState::Loaded
                 ? chunk->getSubChunk(absY)
                 : nullptr;
    };
    // Handling a subchunk again while an earlier response for it is still processed makes that processing discard its
    // result and wait for a new response, which a replay never sends.
    for (auto const& entry : *subChunk.mSubChunkData) {
        if (!isSuccessfulSubChunkResult(static_cast<SubChunkPacket::SubChunkRequestResult const&>(entry.mResult))) {
            continue;
        }
        auto const      scPos = subChunkPos(entry);
        SubChunk const* sc =
            loadedSubChunk(chunkSource.getExistingChunk(ChunkPos{scPos.x, scPos.z}), static_cast<short>(scPos.y));
        if (!sc) continue;
        switch (static_cast<SubChunk::SubChunkState>(sc->mSubChunkState)) {
        case SubChunk::SubChunkState::ReceivedResponseFromServer:
        case SubChunk::SubChunkState::ProcessingSubChunk:
        case SubChunk::SubChunkState::WaitingForCacheResponse:
        case SubChunk::SubChunkState::ProcessedSubChunk:
            return SubChunkApplyResult::TargetBusy;
        default:
            break;
        }
    }

    size_t appliedEntries = 0;
    try {
        auto&                     region = replayDimension->getBlockSourceFromMainChunkSource();
        static HashedString const airName{"minecraft:air"};
        auto const                airRef   = Block::tryGetFromRegistry(airName);
        Block const*              airBlock = airRef ? &*airRef : nullptr;
        std::vector<std::pair<std::shared_ptr<LevelChunk>, SubChunkPos>> dirtyAirSubChunks;
        std::unordered_set<ChunkPos>                                     dirtyChunkPos;
        std::vector<std::shared_ptr<LevelChunk>>                         dirtyChunks;
        dirtyAirSubChunks.reserve(subChunk.mSubChunkData->size());

        localPlayer->getLevel().notifySubChunkRequestManager(subChunk);
        for (auto const& entry : *subChunk.mSubChunkData) {
            auto const result = static_cast<SubChunkPacket::SubChunkRequestResult const&>(entry.mResult);
            if (!isSuccessfulSubChunkResult(result)) {
                continue;
            }

            SubChunkPos const scPos = subChunkPos(entry);
            ChunkPos const    chunkPos{scPos.x, scPos.z};
            short const       absY  = static_cast<short>(scPos.y);
            auto              chunk = chunkSource.getExistingChunk(chunkPos);
            SubChunk*         sc    = loadedSubChunk(chunk, absY);
            if (chunk && sc && result == SubChunkPacket::SubChunkRequestResult::SuccessAllAir
                && game::compat::isSerializedSubChunkEmpty(entry) && airBlock) {
                game::compat::clearBlockEntitiesInSubChunk(*chunk, absY, region);
                if (game::compat::subChunkNeedsAirReset(*sc, *airBlock)) {
                    game::compat::resetSubChunkToAir(sc, airBlock);
                    sc->mSubChunkState = SubChunk::SubChunkState::RequestFinished;
                    game::compat::touchSubChunkDirtyTicks(*sc);
                    sc->mRenderChunkTrackingVersionNumber =
                        static_cast<uchar>(static_cast<uchar>(sc->mRenderChunkTrackingVersionNumber) + 1);
                    if (dirtyChunkPos.emplace(chunkPos).second) {
                        dirtyChunks.emplace_back(chunk);
                    }
                    dirtyAirSubChunks.emplace_back(std::move(chunk), scPos);
                }
                ++appliedEntries;
                continue;
            }

            if (chunk && sc) {
                game::compat::clearBlockEntitiesInSubChunk(*chunk, absY, region);
                if (result == SubChunkPacket::SubChunkRequestResult::SuccessAllAir && airBlock) {
                    game::compat::resetSubChunkToAir(sc, airBlock);
                }
                auto const state = static_cast<SubChunk::SubChunkState>(sc->mSubChunkState);
                if (state == SubChunk::SubChunkState::Normal || state == SubChunk::SubChunkState::RequestFinished) {
                    sc->mSubChunkState = SubChunk::SubChunkState::NeedsRequest;
                }
                if (dirtyChunkPos.emplace(chunkPos).second) {
                    dirtyChunks.emplace_back(std::move(chunk));
                }
            }

            mNetworkHandler
                ->_handleSubChunkData(mNetworkHandler->mServerGuid.get(), subChunk, entry, localPlayer, true);
            ++appliedEntries;
        }

        for (auto const& chunk : dirtyChunks) {
            chunk->recomputeHeightMap(false);
        }
        auto&                                  level = localPlayer->getLevel();
        StackRefResult<RenderChunkCoordinator> coordinator{};
        if (!dirtyAirSubChunks.empty()) {
            if (auto client = playback::game::clientInstance()) {
                if (auto* renderer = client->getLevelRenderer()) {
                    coordinator = renderer->getRenderChunkCoordinator(replayDimension->getDimensionId());
                }
            }
        }
        for (auto const& [chunk, scPos] : dirtyAirSubChunks) {
            level.onSubChunkLoaded(chunkSource, *chunk, static_cast<short>(scPos.y), true);
            BlockPos const minPos{scPos.x * 16, scPos.y * 16, scPos.z * 16};
            BlockPos const maxPos{minPos.x + 15, minPos.y + 15, minPos.z + 15};
            game::compat::fireBlockSourceAreaChanged(region, minPos, maxPos);
            if (coordinator) {
                coordinator->_setDirty(minPos, maxPos, true, true, false);
            }
        }
    } catch (std::exception const& exception) {
        getLogger().error("Unable to apply replay SubChunk data directly: {}", exception.what());
        return SubChunkApplyResult::Failed;
    } catch (...) {
        getLogger().error("Unable to apply replay SubChunk data directly");
        return SubChunkApplyResult::Failed;
    }

    ++mDirectSubChunkPackets;
    mDirectSubChunkEntries += appliedEntries;
    return SubChunkApplyResult::Applied;
}

bool WindowsReplayBackend::injectChunkPacket(std::string_view payload, MinecraftPacketIds packetId) {
    if (!mNetworkHandler) return false;
    auto const* replayDimension = mReplayDimension.load(std::memory_order_acquire);
    if (!replayDimension) return false;

    auto packet = MinecraftPackets::createPacket(packetId);
    if (!packet) return false;

    ReadOnlyBinaryStream stream(payload, false);
    if (!packet->read(stream) || !stream.ensureReadCompleted() || !packet->mHandler) return false;

    size_t subChunkEntries = 0;
    if (packetId == MinecraftPacketIds::FullChunkData) {
        auto& levelChunk = static_cast<LevelChunkPacket&>(*packet);
        if (static_cast<bool>(levelChunk.mCacheEnabled)) {
            return false;
        }
        auto const packetDimension = static_cast<DimensionType const&>(levelChunk.mDimensionId);
        if (packetDimension != replayDimension->getDimensionId()) {
            noteSkippedReplayChunk(
                true,
                game::compat::dimensionIdValue(packetDimension),
                game::compat::dimensionIdValue(replayDimension->getDimensionId()),
                mCurrentTick
            );
            return true;
        }

        auto const& pos = *levelChunk.mPos;
        if (mApplyingChunkSnapshot) mApplyingSnapshotChunks.emplace(pos);
        else mSnapshotChunks.emplace(pos);
        auto& chunkSource = *replayDimension->mChunkSource;
        auto  replayChunk = chunkSource.getExistingChunk(pos);
        if (!replayChunk) {
            replayChunk = chunkSource.getOrLoadChunk(pos, ChunkSource::LoadMode::None, false);
        }
        if (!replayChunk) {
            getLogger()
                .error("Unable to create replay-world LevelChunk at tick {} for ({}, {})", mCurrentTick, pos.x, pos.z);
            return false;
        }
        {
            std::scoped_lock lock(mPendingLevelChunksMutex);
            mRetainedReplayChunks.insert_or_assign(pos, replayChunk);
            mPendingLevelChunks.emplace(pos);
        }
        if (levelChunkNeedsSubchunks(levelChunk) && !replayChunk->mIsEmptyClientChunk
            && replayChunk->mLoadState->load(std::memory_order_acquire) == ChunkState::Loaded
            && replayChunk->mClientNeedsToRequestSubChunks) {
            // Recorded columns must replace old data rather than enter the native re-request-only branch.
            replayChunk->mClientNeedsToRequestSubChunks = false;
        }
        mChunkInjectionPending = true;
    } else if (packetId == MinecraftPacketIds::SubChunkPacket) {
        auto& subChunk = static_cast<SubChunkPacket&>(*packet);
        if (static_cast<bool>(subChunk.mCacheEnabled)) {
            return false;
        }
        auto const packetDimension = static_cast<DimensionType const&>(subChunk.mDimensionType);
        if (packetDimension != replayDimension->getDimensionId()) {
            noteSkippedReplayChunk(
                false,
                game::compat::dimensionIdValue(packetDimension),
                game::compat::dimensionIdValue(replayDimension->getDimensionId()),
                mCurrentTick
            );
            return true;
        }
        auto& entries      = *subChunk.mSubChunkData;
        auto  isSuccessful = [](auto const& entry) {
            return isSuccessfulSubChunkResult(static_cast<SubChunkPacket::SubChunkRequestResult const&>(entry.mResult));
        };
        std::remove_cvref_t<decltype(entries)> filtered;
        filtered.reserve(entries.size());
        for (auto const& entry : entries) {
            if (isSuccessful(entry)) filtered.push_back(entry);
        }
        entries.swap(filtered);
        subChunkEntries = entries.size();
        if (subChunkEntries == 0) return true;
    } else {
        return false;
    }

    mInjectingPacket.store(packet.get(), std::memory_order_release);
    InjectionReset reset{mInjectingPacket};
    if (isCrossVersionMode()) {
        try {
            packet->mHandler->handle(mNetworkHandler->mServerGuid.get(), *mNetworkHandler, packet);
        } catch (std::exception const& exception) {
            getLogger().warn(
                "Replay chunk packet {} handler failed in cross-version mode: {}",
                static_cast<int>(packetId),
                exception.what()
            );
            if (packetId == MinecraftPacketIds::FullChunkData) {
                auto const&      pos = *static_cast<LevelChunkPacket const&>(*packet).mPos;
                std::scoped_lock lock(mPendingLevelChunksMutex);
                if (auto const it = mPendingLevelChunks.find(pos); it != mPendingLevelChunks.end()) {
                    mPendingLevelChunks.erase(it);
                }
            }
            return false;
        } catch (...) {
            getLogger().warn("Replay chunk packet {} handler failed in cross-version mode", static_cast<int>(packetId));
            if (packetId == MinecraftPacketIds::FullChunkData) {
                auto const&      pos = *static_cast<LevelChunkPacket const&>(*packet).mPos;
                std::scoped_lock lock(mPendingLevelChunksMutex);
                if (auto const it = mPendingLevelChunks.find(pos); it != mPendingLevelChunks.end()) {
                    mPendingLevelChunks.erase(it);
                }
            }
            return false;
        }
    } else {
        packet->mHandler->handle(mNetworkHandler->mServerGuid.get(), *mNetworkHandler, packet);
    }
    if (packetId == MinecraftPacketIds::FullChunkData) {
        ++mInjectedLevelChunks;
    } else {
        ++mInjectedSubChunkPackets;
        mInjectedSubChunkEntries += subChunkEntries;
    }
    return true;
}

// =========================================================================
// IWindowsReplayHookBridge overrides (chunk isolation & completion)
// =========================================================================

bool WindowsReplayBackend::shouldIsolateChunkPackets() const {
    if (!mActive || mReplayLevelId.empty()) return false;

    auto level = playback::game::clientLevel();
    return level && level->getLevelId() == mReplayLevelId;
}

bool WindowsReplayBackend::shouldSuppressNativeChunk(ChunkPos const& pos, DimensionType packetDimension) const {
    // Snapshot column coordinates are only meaningful in their owning dimension.
    if (auto const pending = pendingReplayDimension(); pending && *pending == packetDimension) return false;
    if (mChunkIsolationDimension && *mChunkIsolationDimension != packetDimension) return false;

    if (!mChunkInjectionPlanPrepared
        && (!mWorldReady || mApplyingChunkSnapshot || mDimensionTransition.pendingSnapshotApply()
            || (mSnapshotChunks.empty() && mChunkIsolationDimension && *mChunkIsolationDimension == packetDimension))) {
        return true;
    }

    return mSnapshotChunks.contains(pos) || mApplyingSnapshotChunks.contains(pos);
}

void WindowsReplayBackend::onLevelChunkHandled(ChunkPos const& pos, Dimension const& dimension) {
    if (mReplayDimension.load(std::memory_order_acquire) != &dimension) return;

    auto       chunk      = dimension.mChunkSource->getExistingChunk(pos);
    auto const loadState  = chunk ? chunk->mLoadState->load(std::memory_order_acquire) : ChunkState::Unloaded;
    bool const retainable = chunk && !chunk->mIsEmptyClientChunk && loadState == ChunkState::Loaded;
    {
        std::scoped_lock lock(mPendingLevelChunksMutex);
        auto             it = mPendingLevelChunks.find(pos);
        if (it == mPendingLevelChunks.end()) return;

        mPendingLevelChunks.erase(it);
        if (mCompletedLevelChunkPositions.emplace(pos).second) mNewlyCompletedLevelChunkPositions.emplace_back(pos);
        if (retainable) mRetainedReplayChunks.insert_or_assign(pos, chunk);
        else mRetainedReplayChunks.erase(pos);
        mChunkCompletionObserved.store(true, std::memory_order_release);
    }

    if (!retainable) {
        getLogger().warn(
            "Replay LevelChunk completion for ({}, {}) did not leave a loaded chunk in the replay ChunkSource "
            "(existing={}, empty={}, load_state={})",
            pos.x,
            pos.z,
            static_cast<bool>(chunk),
            chunk ? static_cast<bool>(chunk->mIsEmptyClientChunk) : false,
            chunk ? static_cast<int>(loadState) : -1
        );
    }
}

} // namespace playback::platform::windows::replay
