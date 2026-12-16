#include "WindowsNativeSnapshotState.h"

#include "mc/deps/core/utility/ReadOnlyBinaryStream.h"
#include "mc/network/MinecraftPacketIds.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/Packet.h"
#include "mc/network/packet/BlockActorDataPacket.h"
#include "mc/network/packet/BlockEventPacket.h"
#include "mc/network/packet/LevelChunkPacket.h"
#include "mc/network/packet/SubChunkPacket.h"
#include "mc/network/packet/UpdateBlockPacket.h"
#include "mc/network/packet/UpdateBlockSyncedPacket.h"
#include "mc/network/packet/UpdateSubChunkBlocksPacket.h"
#include "mc/network/packet/UpdateSubChunkNetworkBlockInfo.h"
#include "mc/world/level/BlockPos.h"
#include "mc/world/level/SubChunkPos.h"

#include <utility>

namespace playback::platform::windows::recording {

void WindowsNativeSnapshotState::setDimensionChangedCallback(DimensionChangedCallback cb) {
    std::lock_guard lock(mMutex);
    mDimensionChangedCallback.swap(cb);
}

void WindowsNativeSnapshotState::markColumnsDirtyFromPacket(uint16_t packetId, std::string_view payload) {
    auto const id = static_cast<MinecraftPacketIds>(packetId);
    switch (id) {
    case MinecraftPacketIds::UpdateBlock:
    case MinecraftPacketIds::UpdateBlockSynced:
    case MinecraftPacketIds::UpdateSubChunkBlocks:
    case MinecraftPacketIds::BlockActorData:
    case MinecraftPacketIds::TileEvent:
    case MinecraftPacketIds::FullChunkData:
    case MinecraftPacketIds::SubChunkPacket:
        break;
    default:
        return;
    }

    auto packet = MinecraftPackets::createPacket(id);
    if (!packet) return;
    ReadOnlyBinaryStream input(payload, false);
    if (packet->read(input)) markColumnsDirty(*packet);
}

void WindowsNativeSnapshotState::clearCacheLocked() {
    mDirtyColumns.clear();
    mCarriedDirtyColumns.clear();
    mColumnCache.clear();
    mColumnCacheDimension.reset();
}

void WindowsNativeSnapshotState::invalidateSnapshotCache() {
    std::lock_guard lock(mMutex);
    clearCacheLocked();
}

void WindowsNativeSnapshotState::onDimensionChanged(int32_t oldDimensionId, int32_t newDimensionId) {
    DimensionChangedCallback callback;
    {
        std::lock_guard lock(mMutex);
        mDimensionEnteredAt = std::chrono::steady_clock::now();
        if (oldDimensionId != newDimensionId) clearCacheLocked();
        callback = mDimensionChangedCallback;
    }
    if (callback) callback(oldDimensionId, newDimensionId);
}

void WindowsNativeSnapshotState::onWorldSessionChanged(uint64_t worldSessionId) {
    std::lock_guard lock(mMutex);
    if (mWorldSessionId == worldSessionId) return;
    mWorldSessionId = worldSessionId;
    clearCacheLocked();
}

void WindowsNativeSnapshotState::markColumnDirty(ChunkPos const& pos) {
    std::lock_guard lock(mMutex);
    mDirtyColumns.insert(pos);
}

void WindowsNativeSnapshotState::markColumnsDirty(Packet const& packet) {
    auto mark = [this](BlockPos const& pos) { markColumnDirty(ChunkPos{pos}); };

    switch (packet.getId()) {
    case MinecraftPacketIds::UpdateBlock:
        mark(*static_cast<UpdateBlockPacket const&>(packet).mPos);
        break;
    case MinecraftPacketIds::UpdateBlockSynced:
        mark(*static_cast<UpdateBlockSyncedPacket const&>(packet).mPos);
        break;
    case MinecraftPacketIds::UpdateSubChunkBlocks: {
        auto const& changed = *static_cast<UpdateSubChunkBlocksPacket const&>(packet).mBlocksChanged;
        mark(*static_cast<UpdateSubChunkBlocksPacket const&>(packet).mSubChunkBlockPosition);
        for (auto const* blocks : {&*changed.mStandards, &*changed.mExtras}) {
            for (auto const& info : *blocks) mark(*info.mPos);
        }
        break;
    }
    case MinecraftPacketIds::BlockActorData:
        mark(*static_cast<BlockActorDataPacket const&>(packet).mPos);
        break;
    case MinecraftPacketIds::TileEvent:
        mark(*static_cast<BlockEventPacket const&>(packet).mPos);
        break;
    case MinecraftPacketIds::FullChunkData:
        markColumnDirty(*static_cast<LevelChunkPacket const&>(packet).mPos);
        break;
    case MinecraftPacketIds::SubChunkPacket: {
        auto const& subChunkPacket = static_cast<SubChunkPacket const&>(packet);
        auto const& center         = *subChunkPacket.mCenterPos;
        for (auto const& entry : *subChunkPacket.mSubChunkData) {
            auto const& offset = *entry.mSubChunkPosOffset;
            markColumnDirty(ChunkPos{center.x + static_cast<int>(offset.mX), center.z + static_cast<int>(offset.mZ)});
        }
        break;
    }
    default:
        break;
    }
}

std::unordered_set<ChunkPos> WindowsNativeSnapshotState::takeDirtyColumns() {
    std::lock_guard lock(mMutex);
    return std::exchange(mDirtyColumns, {});
}

void WindowsNativeSnapshotState::restoreDirtyColumns(std::unordered_set<ChunkPos>& dirty) {
    std::lock_guard lock(mMutex);
    mDirtyColumns.merge(dirty);
}

void WindowsNativeSnapshotState::mergeCarriedDirtyColumns(std::unordered_set<ChunkPos>& dirty) {
    std::lock_guard lock(mMutex);
    mCarriedDirtyColumns.merge(dirty);
}

std::unordered_map<ChunkPos, SnapshotColumnCacheEntry> const& WindowsNativeSnapshotState::columnCache() const noexcept {
    return mColumnCache;
}

std::optional<int32_t> WindowsNativeSnapshotState::columnCacheDimension() const noexcept {
    std::lock_guard lock(mMutex);
    return mColumnCacheDimension;
}

std::unordered_set<ChunkPos> const& WindowsNativeSnapshotState::carriedDirtyColumns() const noexcept {
    return mCarriedDirtyColumns;
}

void WindowsNativeSnapshotState::commitColumnCache(
    int32_t                                                dimensionId,
    std::unordered_map<ChunkPos, SnapshotColumnCacheEntry> cache,
    std::unordered_set<ChunkPos>                           carriedDirty
) {
    std::lock_guard lock(mMutex);
    mColumnCacheDimension = dimensionId;
    mColumnCache.swap(cache);
    mCarriedDirtyColumns.swap(carriedDirty);
}

std::chrono::steady_clock::time_point WindowsNativeSnapshotState::dimensionEnteredAt() const noexcept {
    std::lock_guard lock(mMutex);
    return mDimensionEnteredAt;
}

void WindowsNativeSnapshotState::markDimensionEnteredNow() noexcept {
    std::lock_guard lock(mMutex);
    mDimensionEnteredAt = std::chrono::steady_clock::now();
}

} // namespace playback::platform::windows::recording
