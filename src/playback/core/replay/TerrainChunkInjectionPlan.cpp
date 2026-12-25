#include "playback/core/replay/TerrainChunkInjectionPlan.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace playback::core::replay {

namespace {

struct PrioritizedLevelChunk {
    ChunkColumnKey pos{};
    int64_t        distanceSquared{0};
    int            index{-1};
};

struct PrioritizedSubChunk {
    PlannedSubChunkPacket packet;
    int64_t               distanceSquared{0};
};

} // namespace

TerrainChunkPlanResult buildTerrainChunkInjectionPlan(TerrainChunkPlanInput const& input) {
    TerrainChunkPlanResult result;

    auto const distanceSquared = [&input](ChunkColumnKey const& pos) noexcept -> int64_t {
        int64_t const dx = static_cast<int64_t>(pos.x) - static_cast<int64_t>(input.centerX);
        int64_t const dz = static_cast<int64_t>(pos.z) - static_cast<int64_t>(input.centerZ);
        return dx * dx + dz * dz;
    };

    std::vector<PrioritizedLevelChunk>      levelChunks;
    ChunkColumnSet                          levelChunkPositions;
    ChunkColumnSet                          requestModeLevelChunks;
    ChunkColumnMap<SnapshotColumnIdentity>  targetColumns;
    ChunkColumnMap<std::unordered_set<int>> subChunkIndicesByColumn;

    // 1. LevelChunk filtering, deduplication (latest index & request-mode wins), and distance ordering.
    if (input.levelChunks != nullptr) {
        levelChunks.reserve(input.levelChunks->size());
        levelChunkPositions.reserve(input.levelChunks->size());
        requestModeLevelChunks.reserve(input.levelChunks->size());

        for (auto const& meta : *input.levelChunks) {
            if (!meta.decoded) {
                if (input.crossVersionMode) {
                    ++result.droppedPacketCount;
                    continue;
                }
                result.errorMessage = "Unable to decode replay LevelChunk packet " + std::to_string(meta.index)
                                    + " while preparing streaming";
                return result;
            }
            if (meta.cacheEnabled) {
                ++result.skippedBlobCachePackets;
                continue;
            }
            if (meta.dimensionId != input.targetDimensionId) {
                ++result.skippedDimensionPackets;
                result.skippedDimensionEvents.push_back(SkippedDimensionChunk{true, meta.dimensionId});
                continue;
            }

            ChunkColumnKey const pos = meta.pos;
            if (!levelChunkPositions.emplace(pos).second) {
                auto const duplicate =
                    std::find_if(levelChunks.begin(), levelChunks.end(), [&pos](auto const& existing) {
                        return existing.pos == pos;
                    });
                if (duplicate != levelChunks.end()) duplicate->index = meta.index;
                if (meta.clientNeedsToRequestSubchunks) {
                    requestModeLevelChunks.emplace(pos);
                } else {
                    requestModeLevelChunks.erase(pos);
                }
                targetColumns[pos].levelChunkIndex = meta.index;
                continue;
            }
            if (meta.clientNeedsToRequestSubchunks) {
                requestModeLevelChunks.emplace(pos);
            }
            targetColumns[pos].levelChunkIndex = meta.index;
            levelChunks.push_back(PrioritizedLevelChunk{pos, distanceSquared(pos), meta.index});
        }
    }

    std::stable_sort(levelChunks.begin(), levelChunks.end(), [](auto const& left, auto const& right) {
        if (left.distanceSquared != right.distanceSquared) return left.distanceSquared < right.distanceSquared;
        if (left.pos.x != right.pos.x) return left.pos.x < right.pos.x;
        return left.pos.z < right.pos.z;
    });

    // 2. Center columns within Chebyshev radius 2 (fallback to closest column when empty).
    for (auto const& levelChunk : levelChunks) {
        if (std::abs(static_cast<int64_t>(levelChunk.pos.x) - static_cast<int64_t>(input.centerX)) <= 2
            && std::abs(static_cast<int64_t>(levelChunk.pos.z) - static_cast<int64_t>(input.centerZ)) <= 2) {
            result.centerColumns.emplace(levelChunk.pos);
        }
    }
    if (result.centerColumns.empty() && !levelChunks.empty()) {
        result.centerColumns.emplace(levelChunks.front().pos);
    }

    // 3. Protected columns & planned LevelChunk count.
    result.protectedColumns       = levelChunkPositions;
    result.plannedLevelChunkCount = levelChunks.size();

    // 4. SubChunk filtering, target validation, and priority calculation.
    std::vector<PrioritizedSubChunk> subChunks;
    if (input.subChunks != nullptr) {
        subChunks.reserve(input.subChunks->size());

        for (auto const& meta : *input.subChunks) {
            if (!meta.decoded) {
                if (input.crossVersionMode) {
                    ++result.droppedPacketCount;
                    continue;
                }
                result.errorMessage = "Unable to decode replay SubChunk packet " + std::to_string(meta.index)
                                    + " while preparing streaming";
                return result;
            }
            if (meta.cacheEnabled) {
                ++result.skippedBlobCachePackets;
                continue;
            }
            if (meta.dimensionId != input.targetDimensionId) {
                ++result.skippedDimensionPackets;
                result.skippedDimensionEvents.push_back(SkippedDimensionChunk{false, meta.dimensionId});
                continue;
            }

            if (meta.totalEntries == 0) {
                if (input.crossVersionMode) {
                    ++result.droppedPacketCount;
                    continue;
                }
                result.errorMessage =
                    "Replay SubChunk packet " + std::to_string(meta.index) + " contains no successful entries";
                return result;
            }
            if (meta.totalEntries > input.maxSubChunkEntriesPerPacket) {
                if (input.crossVersionMode) {
                    ++result.droppedPacketCount;
                    continue;
                }
                result.errorMessage = "Replay SubChunk packet " + std::to_string(meta.index) + " has "
                                    + std::to_string(meta.totalEntries) + " entries, exceeding the per-packet limit "
                                    + std::to_string(input.maxSubChunkEntriesPerPacket);
                return result;
            }

            PlannedSubChunkPacket pending;
            pending.index             = meta.index;
            std::size_t playableCount = 0;
            for (auto const& entry : meta.entries) {
                if (!entry.successful) continue;
                ChunkColumnKey const target = entry.column;
                bool const           inExistingSnapshot =
                    input.existingSnapshotColumns != nullptr && input.existingSnapshotColumns->contains(target);
                if (!levelChunkPositions.contains(target) && !inExistingSnapshot) {
                    if (input.applyingChunkSnapshot) {
                        if (input.crossVersionMode) {
                            ++result.droppedPacketCount;
                            continue;
                        }
                        result.errorMessage = "Replay snapshot SubChunk packet " + std::to_string(meta.index)
                                            + " targets column (" + std::to_string(target.x) + ", "
                                            + std::to_string(target.z) + ") without a LevelChunk";
                        return result;
                    }
                    if (!input.predicates.isLoadedColumn || !input.predicates.isLoadedColumn(target)) {
                        continue;
                    }
                }

                ++playableCount;
                subChunkIndicesByColumn[target].emplace(entry.subChunk);
                if (std::find(pending.targets.begin(), pending.targets.end(), target) == pending.targets.end()) {
                    pending.targets.emplace_back(target);
                }
            }
            if (pending.targets.empty()) continue;

            pending.playableCount  = playableCount;
            pending.needsFiltering = playableCount != meta.totalEntries;
            int64_t priority       = std::numeric_limits<int64_t>::max();
            for (auto const& target : pending.targets) {
                targetColumns[target].subChunkIndices.emplace_back(meta.index);
                priority = std::min(priority, distanceSquared(target));
            }
            subChunks.push_back(PrioritizedSubChunk{std::move(pending), priority});
        }
    }

    // 5. Canonicalize subChunkIndices for every target column.
    for (auto& [_, identity] : targetColumns) {
        std::sort(identity.subChunkIndices.begin(), identity.subChunkIndices.end());
        identity.subChunkIndices.erase(
            std::unique(identity.subChunkIndices.begin(), identity.subChunkIndices.end()),
            identity.subChunkIndices.end()
        );
    }

    // 6. Reusable snapshot column detection.
    if (input.appliedSnapshotColumns != nullptr) {
        for (auto const& [pos, identity] : targetColumns) {
            auto const applied = input.appliedSnapshotColumns->find(pos);
            bool const isDirty = input.dirtySnapshotColumns != nullptr && input.dirtySnapshotColumns->contains(pos);
            if (identity.levelChunkIndex >= 0 && applied != input.appliedSnapshotColumns->end()
                && applied->second == identity && !isDirty) {
                if (!input.predicates.isRetainedLoadedColumn || !input.predicates.isRetainedLoadedColumn(pos)) {
                    continue;
                }
                result.reusableColumns.emplace(pos);
            }
        }
    }

    // 7. Validate subChunkCount > 0.
    if (input.subChunkCount == 0) {
        result.errorMessage = "Replay dimension has no subchunk slots";
        return result;
    }

    // 8. Direct subchunk columns and direct snapshot columns.
    if (!input.applyingChunkSnapshot) {
        for (auto const& [pos, _] : subChunkIndicesByColumn) {
            if (levelChunkPositions.contains(pos)) continue;
            if (input.predicates.isLoadedColumn && input.predicates.isLoadedColumn(pos)) {
                result.directSubChunkColumns.emplace(pos);
            }
        }
    }

    for (auto const& [pos, identity] : targetColumns) {
        if (result.reusableColumns.contains(pos) || identity.levelChunkIndex < 0) continue;
        if (input.seekFlushedBatch) continue;
        if (!requestModeLevelChunks.contains(pos)) {
            continue;
        }

        auto const covered = subChunkIndicesByColumn.find(pos);
        if (covered == subChunkIndicesByColumn.end() || covered->second.size() != input.subChunkCount) {
            continue;
        }
        bool const coversCompleteHeight = std::all_of(
            covered->second.begin(),
            covered->second.end(),
            [minimumSubChunk = input.minimumSubChunk, subChunkCount = input.subChunkCount](int subChunkIndex) {
                return subChunkIndex >= minimumSubChunk
                    && static_cast<std::size_t>(
                           static_cast<int64_t>(subChunkIndex) - static_cast<int64_t>(minimumSubChunk)
                       ) < subChunkCount;
            }
        );
        if (!coversCompleteHeight) {
            continue;
        }

        if (!input.predicates.isRetainedFullHeightColumn
            || !input.predicates.isRetainedFullHeightColumn(pos, input.subChunkCount)) {
            continue;
        }

        result.directSnapshotColumns.emplace(pos);
        result.directLevelChunkIndices.emplace(identity.levelChunkIndex);
    }

    // 9. Build pending LevelChunk indices & queued columns excluding reusableColumns.
    if (levelChunks.size() > result.reusableColumns.size()) {
        result.pendingLevelChunkIndices.reserve(levelChunks.size() - result.reusableColumns.size());
    }
    for (auto const& levelChunk : levelChunks) {
        if (result.reusableColumns.contains(levelChunk.pos)) continue;
        result.pendingLevelChunkIndices.emplace_back(levelChunk.index);
        result.queuedLevelChunkColumns.emplace(levelChunk.pos);
    }

    // 10. Order SubChunks by distance, skip fully reusable packets, compute dependencies & remaining counts.
    std::stable_sort(subChunks.begin(), subChunks.end(), [](auto const& left, auto const& right) {
        return left.distanceSquared < right.distanceSquared;
    });
    result.pendingSubChunkPackets.reserve(subChunks.size());
    for (auto& subChunk : subChunks) {
        bool const reusable = std::all_of(
            subChunk.packet.targets.begin(),
            subChunk.packet.targets.end(),
            [&result](ChunkColumnKey const& pos) { return result.reusableColumns.contains(pos); }
        );
        if (reusable) continue;

        for (auto const& target : subChunk.packet.targets) {
            if (result.queuedLevelChunkColumns.contains(target)) {
                subChunk.packet.dependencies.emplace_back(target);
            }
            ++result.remainingSubChunkPacketsByColumn[target];
        }
        result.pendingSubChunkPackets.emplace_back(std::move(subChunk.packet));
    }

    result.targetColumns = std::move(targetColumns);
    result.ok            = true;
    return result;
}

} // namespace playback::core::replay
