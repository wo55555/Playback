#pragma once

#include "playback/core/replay/ReplaySeekDeferralState.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace playback::core::replay {

using ChunkColumnSet = std::unordered_set<ChunkColumnKey, ChunkColumnKeyHash>;

template <typename T>
using ChunkColumnMap = std::unordered_map<ChunkColumnKey, T, ChunkColumnKeyHash>;

struct SnapshotColumnIdentity {
    int              levelChunkIndex{-1};
    std::vector<int> subChunkIndices;

    bool operator==(SnapshotColumnIdentity const&) const = default;
};

struct LevelChunkPlanMeta {
    int            index{-1};
    bool           decoded{false};
    bool           cacheEnabled{false};
    int32_t        dimensionId{0};
    ChunkColumnKey pos{};
    bool           clientNeedsToRequestSubchunks{false};
};

struct SubChunkEntryPlanMeta {
    ChunkColumnKey column{};
    int            subChunk{0};
    bool           successful{false};
};

struct SubChunkPlanMeta {
    int                                index{-1};
    bool                               decoded{false};
    bool                               cacheEnabled{false};
    int32_t                            dimensionId{0};
    std::size_t                        totalEntries{0};
    std::vector<SubChunkEntryPlanMeta> entries;
};

struct SkippedDimensionChunk {
    bool    levelChunk{false};
    int32_t packetDimension{0};
};

struct PlannedSubChunkPacket {
    int                         index{-1};
    std::vector<ChunkColumnKey> targets;
    std::vector<ChunkColumnKey> dependencies;
    std::size_t                 playableCount{0};
    bool                        needsFiltering{false};
};

struct TerrainColumnPredicates {
    std::function<bool(ChunkColumnKey)>              isLoadedColumn;
    std::function<bool(ChunkColumnKey)>              isRetainedLoadedColumn;
    std::function<bool(ChunkColumnKey, std::size_t)> isRetainedFullHeightColumn;
};

struct TerrainChunkPlanInput {
    int32_t                                       centerX{0};
    int32_t                                       centerZ{0};
    int32_t                                       targetDimensionId{0};
    int32_t                                       minimumSubChunk{0};
    std::size_t                                   subChunkCount{0};
    bool                                          applyingChunkSnapshot{false};
    bool                                          crossVersionMode{false};
    bool                                          seekFlushedBatch{false};
    std::size_t                                   maxSubChunkEntriesPerPacket{1536};
    std::vector<LevelChunkPlanMeta> const*        levelChunks{nullptr};
    std::vector<SubChunkPlanMeta> const*          subChunks{nullptr};
    ChunkColumnSet const*                         existingSnapshotColumns{nullptr};
    ChunkColumnMap<SnapshotColumnIdentity> const* appliedSnapshotColumns{nullptr};
    ChunkColumnSet const*                         dirtySnapshotColumns{nullptr};
    TerrainColumnPredicates                       predicates{};
};

struct TerrainChunkPlanResult {
    bool                                   ok{false};
    std::string                            errorMessage;
    std::size_t                            droppedPacketCount{0};
    std::size_t                            skippedBlobCachePackets{0};
    std::size_t                            skippedDimensionPackets{0};
    std::vector<SkippedDimensionChunk>     skippedDimensionEvents;
    std::size_t                            plannedLevelChunkCount{0};
    std::vector<int>                       pendingLevelChunkIndices;
    ChunkColumnSet                         queuedLevelChunkColumns;
    ChunkColumnSet                         centerColumns;
    ChunkColumnSet                         protectedColumns;
    ChunkColumnSet                         reusableColumns;
    ChunkColumnSet                         directSnapshotColumns;
    std::unordered_set<int>                directLevelChunkIndices;
    ChunkColumnSet                         directSubChunkColumns;
    ChunkColumnMap<SnapshotColumnIdentity> targetColumns;
    ChunkColumnMap<std::size_t>            remainingSubChunkPacketsByColumn;
    std::vector<PlannedSubChunkPacket>     pendingSubChunkPackets;
};

[[nodiscard]] TerrainChunkPlanResult buildTerrainChunkInjectionPlan(TerrainChunkPlanInput const& input);

} // namespace playback::core::replay
