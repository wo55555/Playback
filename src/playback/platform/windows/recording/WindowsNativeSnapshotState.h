#pragma once

#include "playback/ports/NativeRecordingPorts.h"

#include "mc/world/level/ChunkPos.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

class LevelChunk;
class LevelChunkPacket;
class Packet;
class SubChunkPacket;

namespace playback::platform::windows::recording {

struct SnapshotColumnCacheEntry {
    std::shared_ptr<LevelChunk>       chunk;
    uint64_t                          subChunkFingerprint{};
    uint64_t                          chunkFingerprint{};
    std::shared_ptr<LevelChunkPacket> levelChunk;
    std::shared_ptr<SubChunkPacket>   subChunk;
    std::string                       persistentChunk;
};

class WindowsNativeSnapshotState final : public ports::INativeSnapshotState {
public:
    using DimensionChangedCallback = std::function<void(int32_t oldDimensionId, int32_t newDimensionId)>;

    void setDimensionChangedCallback(DimensionChangedCallback cb);
    void markColumnsDirtyFromPacket(uint16_t packetId, std::string_view payload) override;
    void invalidateSnapshotCache() override;
    void onDimensionChanged(int32_t oldDimensionId, int32_t newDimensionId) override;
    void onWorldSessionChanged(uint64_t worldSessionId) override;

    void                                       markColumnDirty(ChunkPos const& pos);
    void                                       markColumnsDirty(Packet const& packet);
    [[nodiscard]] std::unordered_set<ChunkPos> takeDirtyColumns();
    void                                       restoreDirtyColumns(std::unordered_set<ChunkPos>& dirty);
    void                                       mergeCarriedDirtyColumns(std::unordered_set<ChunkPos>& dirty);

    // Borrowed cache views are for the snapshot thread, between commits and invalidations.
    [[nodiscard]] std::unordered_map<ChunkPos, SnapshotColumnCacheEntry> const& columnCache() const noexcept;
    [[nodiscard]] std::optional<int32_t>                                        columnCacheDimension() const noexcept;
    [[nodiscard]] std::unordered_set<ChunkPos> const&                           carriedDirtyColumns() const noexcept;
    void                                                                        commitColumnCache(
                                                                               int32_t                                                dimensionId,
                                                                               std::unordered_map<ChunkPos, SnapshotColumnCacheEntry> cache,
                                                                               std::unordered_set<ChunkPos>                           carriedDirty
                                                                           );
    [[nodiscard]] std::chrono::steady_clock::time_point dimensionEnteredAt() const noexcept;
    void                                                markDimensionEnteredNow() noexcept;

private:
    void clearCacheLocked();

    mutable std::mutex                                     mMutex;
    DimensionChangedCallback                               mDimensionChangedCallback;
    std::optional<uint64_t>                                mWorldSessionId;
    std::chrono::steady_clock::time_point                  mDimensionEnteredAt{};
    std::unordered_set<ChunkPos>                           mDirtyColumns;
    std::unordered_set<ChunkPos>                           mCarriedDirtyColumns;
    std::unordered_map<ChunkPos, SnapshotColumnCacheEntry> mColumnCache;
    std::optional<int32_t>                                 mColumnCacheDimension;
};

} // namespace playback::platform::windows::recording
