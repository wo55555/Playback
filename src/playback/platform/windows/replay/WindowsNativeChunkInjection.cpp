#include "playback/platform/windows/replay/WindowsNativeChunkInjection.h"

#include "playback/platform/windows/game/compat/DimensionCompat.h"
#include "playback/platform/windows/replay/WindowsReplayContext.h"

#include "mc/deps/core/utility/ReadOnlyBinaryStream.h"
#include "mc/network/MinecraftPacketIds.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/Packet.h"
#include "mc/network/packet/LevelChunkPacket.h"
#include "mc/network/packet/SubChunkPacket.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/chunk/ChunkSource.h"
#include "mc/world/level/chunk/LevelChunk.h"
#include "mc/world/level/dimension/Dimension.h"

#include <utility>

namespace playback::platform::windows::replay {
namespace {

template <class ChunkPacket>
bool needsSubchunks(ChunkPacket const& packet) {
    if constexpr (requires { packet.mClientNeedsToRequestSubchunks; }) {
        return static_cast<bool>(packet.mClientNeedsToRequestSubchunks);
    } else {
        return packet.mClientRequestSubChunkLimit->has_value();
    }
}

std::shared_ptr<Packet> decodeChunkPacket(MinecraftPacketIds id, std::string_view payload) try {
    auto packet = MinecraftPackets::createPacket(id);
    if (!packet || !packet->mHandler) return {};
    ReadOnlyBinaryStream stream(payload, false);
    if (!packet->read(stream) || !stream.ensureReadCompleted()) return {};
    return packet;
} catch (...) {
    return {};
}

} // namespace

WindowsNativeChunkInjection::WindowsNativeChunkInjection(WindowsReplayContext& context) : mContext(context) {
    attachToContext();
}

WindowsNativeChunkInjection::~WindowsNativeChunkInjection() {
    detachFromContext();
    releaseRetainedChunks();
}

void WindowsNativeChunkInjection::attachToContext() {
    std::scoped_lock lock(mContext.stateMutex);
    mContext.beforeInjectLevelChunk   = [this](Packet const& packet) { return prepareLevelChunkDispatch(packet); };
    mContext.rollbackInjectLevelChunk = [this](Packet const& packet) { rollbackLevelChunkDispatch(packet); };
}

void WindowsNativeChunkInjection::detachFromContext() {
    std::scoped_lock lock(mContext.stateMutex);
    mContext.beforeInjectLevelChunk   = nullptr;
    mContext.rollbackInjectLevelChunk = nullptr;
}

WindowsNativeChunkInjection::ColumnKey WindowsNativeChunkInjection::columnKey(LevelChunkPacket const& packet) noexcept {
    return {game::compat::dimensionIdValue(static_cast<DimensionType const&>(packet.mDimensionId)), *packet.mPos};
}

core::replay::LevelChunkPlanMeta
WindowsNativeChunkInjection::decodeLevelChunkMeta(int index, std::string_view payload) const {
    core::replay::LevelChunkPlanMeta meta;
    meta.index  = index;
    auto packet = decodeChunkPacket(MinecraftPacketIds::FullChunkData, payload);
    if (!packet) return meta;

    auto const& chunk                  = static_cast<LevelChunkPacket const&>(*packet);
    auto const  key                    = columnKey(chunk);
    meta.decoded                       = true;
    meta.cacheEnabled                  = static_cast<bool>(chunk.mCacheEnabled);
    meta.dimensionId                   = key.dimensionId;
    meta.pos                           = {key.pos.x, key.pos.z};
    meta.clientNeedsToRequestSubchunks = needsSubchunks(chunk);
    return meta;
}

core::replay::SubChunkPlanMeta
WindowsNativeChunkInjection::decodeSubChunkMeta(int index, std::string_view payload) const {
    core::replay::SubChunkPlanMeta meta;
    meta.index  = index;
    auto packet = decodeChunkPacket(MinecraftPacketIds::SubChunkPacket, payload);
    if (!packet) return meta;

    auto const& chunk   = static_cast<SubChunkPacket const&>(*packet);
    auto const& center  = *chunk.mCenterPos;
    auto const& entries = *chunk.mSubChunkData;
    meta.decoded        = true;
    meta.cacheEnabled   = static_cast<bool>(chunk.mCacheEnabled);
    meta.dimensionId    = game::compat::dimensionIdValue(static_cast<DimensionType const&>(chunk.mDimensionType));
    meta.totalEntries   = entries.size();
    meta.entries.reserve(entries.size());
    using Result = SubChunkPacket::SubChunkRequestResult;
    for (auto const& entry : entries) {
        auto const& offset = *entry.mSubChunkPosOffset;
        auto const  result = static_cast<Result const&>(entry.mResult);
        meta.entries.push_back({
            {center.x + static_cast<int>(offset.mX), center.z + static_cast<int>(offset.mZ)},
            center.y + static_cast<int>(offset.mY),
            result == Result::Success || result == Result::SuccessAllAir,
        });
    }
    return meta;
}

std::shared_ptr<LevelChunk> WindowsNativeChunkInjection::findLoadedChunk(ColumnKey const& key) const {
    auto const* dimension = mContext.replayDimension.load(std::memory_order_acquire);
    if (!dimension || game::compat::dimensionIdValue(dimension->getDimensionId()) != key.dimensionId) return {};

    auto chunk = dimension->mChunkSource->getExistingChunk(key.pos);
    if (!chunk || chunk->mIsEmptyClientChunk
        || chunk->mLoadState->load(std::memory_order_acquire) != ChunkState::Loaded)
        return {};
    return chunk;
}

bool WindowsNativeChunkInjection::retainChunk(int32_t dimensionId, core::replay::ChunkColumnKey column) {
    ColumnKey const key{
        dimensionId,
        ChunkPos{column.x, column.z}
    };
    auto chunk = findLoadedChunk(key);
    if (!chunk) return false;
    {
        std::scoped_lock lock(mMutex);
        mRetainedChunks[key].swap(chunk);
    }
    return true;
}

void WindowsNativeChunkInjection::releaseChunk(int32_t dimensionId, core::replay::ChunkColumnKey column) {
    RetainedChunks::node_type released;
    {
        std::scoped_lock lock(mMutex);
        released = mRetainedChunks.extract(
            ColumnKey{
                dimensionId,
                ChunkPos{column.x, column.z}
        }
        );
    }
}

void WindowsNativeChunkInjection::releaseRetainedChunks() {
    RetainedChunks released;
    {
        std::scoped_lock lock(mMutex);
        released.swap(mRetainedChunks);
    }
}

void WindowsNativeChunkInjection::setNativeChunkSuppression(bool enabled) {
    mSuppressNativeChunks.store(enabled, std::memory_order_release);
}

bool WindowsNativeChunkInjection::shouldIsolateChunkPackets() const noexcept {
    return mContext.sessionActive.load(std::memory_order_acquire)
        && mContext.isolatingReplayWorld.load(std::memory_order_acquire);
}

bool WindowsNativeChunkInjection::shouldSuppressNativeChunk(ChunkPos const& pos, DimensionType dimId) const noexcept {
    if (!mContext.sessionActive.load(std::memory_order_acquire)
        || mContext.dimensionTransitionPending.load(std::memory_order_acquire)) {
        return false;
    }
    auto const*     dimension = mContext.replayDimension.load(std::memory_order_acquire);
    ColumnKey const key{game::compat::dimensionIdValue(dimId), pos};
    if (!dimension || game::compat::dimensionIdValue(dimension->getDimensionId()) != key.dimensionId
        || !mContext.isReplayWorldLevelId(dimension->mLevel.getLevelId())) {
        return false;
    }
    if (mSuppressNativeChunks.load(std::memory_order_acquire) || !mContext.worldReady.load(std::memory_order_acquire))
        return true;

    std::scoped_lock lock(mMutex);
    return mPendingColumns.contains(key) || mRetainedChunks.contains(key);
}

bool WindowsNativeChunkInjection::prepareLevelChunkDispatch(Packet const& packet) {
    auto const& levelChunk = static_cast<LevelChunkPacket const&>(packet);
    auto const* dimension  = mContext.replayDimension.load(std::memory_order_acquire);
    if (!dimension || static_cast<bool>(levelChunk.mCacheEnabled)) return false;
    auto const key = columnKey(levelChunk);
    if (game::compat::dimensionIdValue(dimension->getDimensionId()) != key.dimensionId) return false;

    // Pin a newly created column through native dispatch, even while its data is still loading.
    auto& source = *dimension->mChunkSource;
    auto  chunk  = source.getExistingChunk(key.pos);
    if (!chunk) chunk = source.getOrLoadChunk(key.pos, ChunkSource::LoadMode::None, false);
    if (!chunk) return false;
    if (needsSubchunks(levelChunk) && !chunk->mIsEmptyClientChunk
        && chunk->mLoadState->load(std::memory_order_acquire) == ChunkState::Loaded
        && chunk->mClientNeedsToRequestSubChunks) {
        // Recorded data must replace the column rather than trigger a native re-request.
        chunk->mClientNeedsToRequestSubChunks = false;
    }
    {
        std::scoped_lock lock(mMutex);
        mRetainedChunks[key].swap(chunk);
        mPendingColumns.emplace(key, mSnapshotGeneration);
    }
    return true;
}

void WindowsNativeChunkInjection::rollbackLevelChunkDispatch(Packet const& packet) {
    auto const       key = columnKey(static_cast<LevelChunkPacket const&>(packet));
    std::scoped_lock lock(mMutex);
    auto const [first, last] = mPendingColumns.equal_range(key);
    for (auto it = first; it != last; ++it) {
        if (it->second != mSnapshotGeneration) continue;
        mPendingColumns.erase(it);
        return;
    }
}

void WindowsNativeChunkInjection::onLevelChunkHandled(ChunkPos const& pos, Dimension const& dimension) {
    ColumnKey const key{game::compat::dimensionIdValue(dimension.getDimensionId()), pos};
    uint64_t        generation;
    {
        std::scoped_lock lock(mMutex);
        auto const       it = mPendingColumns.find(key);
        if (it == mPendingColumns.end()) return;
        generation = it->second;
    }

    // The source may have replaced the provisional chunk. Recheck the dispatch after the SDK call.
    auto                      chunk = findLoadedChunk(key);
    RetainedChunks::node_type released;
    {
        std::scoped_lock lock(mMutex);
        auto const [first, last] = mPendingColumns.equal_range(key);
        for (auto it = first; it != last; ++it) {
            if (it->second != generation) continue;
            mPendingColumns.erase(it);
            if (generation != mSnapshotGeneration) return;
            if (chunk) mRetainedChunks[key].swap(chunk);
            else released = mRetainedChunks.extract(key);
            mCompletionReceipts.push_back({
                key.dimensionId,
                {key.pos.x, key.pos.z},
                true
            });
            return;
        }
    }
}

ports::InjectionDrainStatus
WindowsNativeChunkInjection::drainPendingInjection(std::optional<std::chrono::steady_clock::time_point>, bool) {
    // Native callbacks drive completion; the caller consumes the receipts after this status check.
    std::scoped_lock lock(mMutex);
    if (!mPendingColumns.empty()) return ports::InjectionDrainStatus::HoldsReplay;
    return mCompletionReceipts.empty() ? ports::InjectionDrainStatus::Idle : ports::InjectionDrainStatus::Completed;
}

bool WindowsNativeChunkInjection::isReplaySettled() const { return !chunkInjectionHoldsReplay(); }

std::vector<WindowsNativeChunkInjection::CompletionReceipt> WindowsNativeChunkInjection::takeCompletionReceipts() {
    std::scoped_lock lock(mMutex);
    return std::exchange(mCompletionReceipts, {});
}

void WindowsNativeChunkInjection::resetForSnapshot() {
    std::scoped_lock lock(mMutex);
    ++mSnapshotGeneration;
    mPendingColumns.clear();
    mCompletionReceipts.clear();
}

void WindowsNativeChunkInjection::clearPendingInjectionQueues() { resetForSnapshot(); }

bool WindowsNativeChunkInjection::flushSeekLandingChunks() {
    // Dispatch is immediate. Outstanding native work is waited on through chunkInjectionHoldsReplay().
    return true;
}

bool WindowsNativeChunkInjection::chunkInjectionHoldsReplay() const noexcept {
    std::scoped_lock lock(mMutex);
    return !mPendingColumns.empty();
}

} // namespace playback::platform::windows::replay
