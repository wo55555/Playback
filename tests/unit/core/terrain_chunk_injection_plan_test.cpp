#include "playback/core/replay/TerrainChunkInjectionPlan.h"

#include <cstddef>
#include <vector>

#include "testing/test_framework.h"

namespace playback::core::replay {
namespace {

TEST(TerrainChunkInjectionPlanTest, SortsColumnsByDistanceDeduplicatesAndComputesCenterColumns) {
    ChunkColumnKey const origin{10, 20};
    ChunkColumnKey const nearDiag{12, 18};
    ChunkColumnKey const farCol{13, 20};

    std::vector<LevelChunkPlanMeta> const levelChunks{
        LevelChunkPlanMeta{
                           .index                         = 10,
                           .decoded                       = true,
                           .cacheEnabled                  = false,
                           .dimensionId                   = 0,
                           .pos                           = farCol,
                           .clientNeedsToRequestSubchunks = false,
                           },
        LevelChunkPlanMeta{
                           .index                         = 11,
                           .decoded                       = true,
                           .cacheEnabled                  = true,
                           .dimensionId                   = 0,
                           .pos                           = ChunkColumnKey{10, 21},
                           .clientNeedsToRequestSubchunks = false,
                           },
        LevelChunkPlanMeta{
                           .index                         = 12,
                           .decoded                       = true,
                           .cacheEnabled                  = false,
                           .dimensionId                   = 1,
                           .pos                           = ChunkColumnKey{10, 22},
                           .clientNeedsToRequestSubchunks = false,
                           },
        LevelChunkPlanMeta{
                           .index                         = 20,
                           .decoded                       = true,
                           .cacheEnabled                  = false,
                           .dimensionId                   = 0,
                           .pos                           = nearDiag,
                           .clientNeedsToRequestSubchunks = true,
                           },
        LevelChunkPlanMeta{
                           .index                         = 30,
                           .decoded                       = true,
                           .cacheEnabled                  = false,
                           .dimensionId                   = 0,
                           .pos                           = origin,
                           .clientNeedsToRequestSubchunks = false,
                           },
        LevelChunkPlanMeta{
                           .index                         = 42,
                           .decoded                       = true,
                           .cacheEnabled                  = false,
                           .dimensionId                   = 0,
                           .pos                           = nearDiag,
                           .clientNeedsToRequestSubchunks = false,
                           },
    };

    std::vector<SubChunkPlanMeta> const subChunks{
        SubChunkPlanMeta{
                         .index        = 100,
                         .decoded      = true,
                         .cacheEnabled = false,
                         .dimensionId  = 0,
                         .totalEntries = 2,
                         .entries      = {
                SubChunkEntryPlanMeta{.column = nearDiag, .subChunk = 0, .successful = true},
                SubChunkEntryPlanMeta{.column = nearDiag, .subChunk = 1, .successful = true},
            }, },
    };

    TerrainChunkPlanInput input;
    input.centerX                               = 10;
    input.centerZ                               = 20;
    input.targetDimensionId                     = 0;
    input.minimumSubChunk                       = 0;
    input.subChunkCount                         = 2;
    input.applyingChunkSnapshot                 = true;
    input.levelChunks                           = &levelChunks;
    input.subChunks                             = &subChunks;
    input.predicates.isRetainedFullHeightColumn = [](ChunkColumnKey, std::size_t) { return true; };

    auto const result = buildTerrainChunkInjectionPlan(input);
    ASSERT_TRUE(result.ok);
    EXPECT_EQ(result.skippedBlobCachePackets, 1u);
    EXPECT_EQ(result.skippedDimensionPackets, 1u);
    ASSERT_EQ(result.skippedDimensionEvents.size(), 1u);
    EXPECT_TRUE(result.skippedDimensionEvents[0].levelChunk);
    EXPECT_EQ(result.skippedDimensionEvents[0].packetDimension, 1);
    EXPECT_EQ(result.plannedLevelChunkCount, 3u);

    std::vector<int> const expectedOrder{30, 42, 10};
    EXPECT_EQ(result.pendingLevelChunkIndices, expectedOrder);
    ASSERT_TRUE(result.targetColumns.contains(nearDiag));
    EXPECT_EQ(result.targetColumns.at(nearDiag).levelChunkIndex, 42);
    // Duplicate toggled clientNeedsToRequestSubchunks from true to false, so direct snapshot path is disabled.
    EXPECT_FALSE(result.directSnapshotColumns.contains(nearDiag));
    EXPECT_FALSE(result.directLevelChunkIndices.contains(42));

    EXPECT_EQ(result.centerColumns.size(), 2u);
    EXPECT_TRUE(result.centerColumns.contains(origin));
    EXPECT_TRUE(result.centerColumns.contains(nearDiag));
    EXPECT_FALSE(result.centerColumns.contains(farCol));

    // When no columns lie within Chebyshev distance 2, centerColumns falls back to the closest column.
    ChunkColumnKey const                  distantFar{5, 0};
    ChunkColumnKey const                  distantClosest{3, 1};
    std::vector<LevelChunkPlanMeta> const distantChunks{
        LevelChunkPlanMeta{.index = 1, .decoded = true, .dimensionId = 0, .pos = distantFar    },
        LevelChunkPlanMeta{.index = 2, .decoded = true, .dimensionId = 0, .pos = distantClosest},
    };

    TerrainChunkPlanInput fallbackInput;
    fallbackInput.centerX       = 0;
    fallbackInput.centerZ       = 0;
    fallbackInput.subChunkCount = 4;
    fallbackInput.levelChunks   = &distantChunks;

    auto const fallbackResult = buildTerrainChunkInjectionPlan(fallbackInput);
    ASSERT_TRUE(fallbackResult.ok);
    EXPECT_EQ(fallbackResult.centerColumns.size(), 1u);
    EXPECT_TRUE(fallbackResult.centerColumns.contains(distantClosest));
}

TEST(TerrainChunkInjectionPlanTest, ReusesCleanAppliedSnapshotColumnsAndSkipsDirtyOrUnretained) {
    ChunkColumnKey const cleanCol{0, 0};
    ChunkColumnKey const dirtyCol{1, 0};
    ChunkColumnKey const unretainedCol{2, 0};

    std::vector<LevelChunkPlanMeta> const levelChunks{
        LevelChunkPlanMeta{.index = 1, .decoded = true, .dimensionId = 0, .pos = cleanCol     },
        LevelChunkPlanMeta{.index = 2, .decoded = true, .dimensionId = 0, .pos = dirtyCol     },
        LevelChunkPlanMeta{.index = 3, .decoded = true, .dimensionId = 0, .pos = unretainedCol},
    };

    std::vector<SubChunkPlanMeta> const subChunks{
        SubChunkPlanMeta{
                         .index        = 11,
                         .decoded      = true,
                         .dimensionId  = 0,
                         .totalEntries = 1,
                         .entries      = {SubChunkEntryPlanMeta{.column = cleanCol, .subChunk = 0, .successful = true}},
                         },
        SubChunkPlanMeta{
                         .index        = 12,
                         .decoded      = true,
                         .dimensionId  = 0,
                         .totalEntries = 1,
                         .entries      = {SubChunkEntryPlanMeta{.column = dirtyCol, .subChunk = 0, .successful = true}},
                         },
        SubChunkPlanMeta{
                         .index        = 13,
                         .decoded      = true,
                         .dimensionId  = 0,
                         .totalEntries = 1,
                         .entries      = {SubChunkEntryPlanMeta{.column = unretainedCol, .subChunk = 0, .successful = true}},
                         },
    };

    ChunkColumnMap<SnapshotColumnIdentity> const appliedSnapshotColumns{
        {cleanCol,      SnapshotColumnIdentity{.levelChunkIndex = 1, .subChunkIndices = {11}}},
        {dirtyCol,      SnapshotColumnIdentity{.levelChunkIndex = 2, .subChunkIndices = {12}}},
        {unretainedCol, SnapshotColumnIdentity{.levelChunkIndex = 3, .subChunkIndices = {13}}},
    };
    ChunkColumnSet const dirtySnapshotColumns{dirtyCol};

    TerrainChunkPlanInput input;
    input.subChunkCount                     = 4;
    input.applyingChunkSnapshot             = true;
    input.levelChunks                       = &levelChunks;
    input.subChunks                         = &subChunks;
    input.appliedSnapshotColumns            = &appliedSnapshotColumns;
    input.dirtySnapshotColumns              = &dirtySnapshotColumns;
    input.predicates.isRetainedLoadedColumn = [unretainedCol](ChunkColumnKey pos) { return !(pos == unretainedCol); };

    auto const result = buildTerrainChunkInjectionPlan(input);
    ASSERT_TRUE(result.ok);
    EXPECT_EQ(result.reusableColumns.size(), 1u);
    EXPECT_TRUE(result.reusableColumns.contains(cleanCol));
    EXPECT_FALSE(result.reusableColumns.contains(dirtyCol));
    EXPECT_FALSE(result.reusableColumns.contains(unretainedCol));

    std::vector<int> const expectedPendingLevelChunks{2, 3};
    EXPECT_EQ(result.pendingLevelChunkIndices, expectedPendingLevelChunks);
    EXPECT_FALSE(result.queuedLevelChunkColumns.contains(cleanCol));
    EXPECT_TRUE(result.queuedLevelChunkColumns.contains(dirtyCol));
    EXPECT_TRUE(result.queuedLevelChunkColumns.contains(unretainedCol));

    ASSERT_EQ(result.pendingSubChunkPackets.size(), 2u);
    EXPECT_EQ(result.pendingSubChunkPackets[0].index, 12);
    EXPECT_EQ(result.pendingSubChunkPackets[1].index, 13);
}

TEST(TerrainChunkInjectionPlanTest, DetectsDirectSnapshotColumnsAndDirectSubChunkColumns) {
    ChunkColumnKey const completeCol{0, 0};
    ChunkColumnKey const incompleteCol{1, 0};

    std::vector<LevelChunkPlanMeta> const snapshotLevelChunks{
        LevelChunkPlanMeta{
                           .index                         = 5,
                           .decoded                       = true,
                           .dimensionId                   = 0,
                           .pos                           = completeCol,
                           .clientNeedsToRequestSubchunks = true,
                           },
        LevelChunkPlanMeta{
                           .index                         = 6,
                           .decoded                       = true,
                           .dimensionId                   = 0,
                           .pos                           = incompleteCol,
                           .clientNeedsToRequestSubchunks = true,
                           },
    };

    std::vector<SubChunkPlanMeta> const snapshotSubChunks{
        SubChunkPlanMeta{
                         .index        = 50,
                         .decoded      = true,
                         .dimensionId  = 0,
                         .totalEntries = 4,
                         .entries =
                {
                    SubChunkEntryPlanMeta{.column = completeCol, .subChunk = -4, .successful = true},
                    SubChunkEntryPlanMeta{.column = completeCol, .subChunk = -3, .successful = true},
                    SubChunkEntryPlanMeta{.column = completeCol, .subChunk = -2, .successful = true},
                    SubChunkEntryPlanMeta{.column = completeCol, .subChunk = -1, .successful = true},
                }, },
        SubChunkPlanMeta{
                         .index        = 51,
                         .decoded      = true,
                         .dimensionId  = 0,
                         .totalEntries = 3,
                         .entries      = {
                SubChunkEntryPlanMeta{.column = incompleteCol, .subChunk = -4, .successful = true},
                SubChunkEntryPlanMeta{.column = incompleteCol, .subChunk = -3, .successful = true},
                SubChunkEntryPlanMeta{.column = incompleteCol, .subChunk = -2, .successful = true},
            }, },
    };

    TerrainChunkPlanInput snapshotInput;
    snapshotInput.minimumSubChunk                       = -4;
    snapshotInput.subChunkCount                         = 4;
    snapshotInput.applyingChunkSnapshot                 = true;
    snapshotInput.seekFlushedBatch                      = false;
    snapshotInput.levelChunks                           = &snapshotLevelChunks;
    snapshotInput.subChunks                             = &snapshotSubChunks;
    snapshotInput.predicates.isRetainedFullHeightColumn = [](ChunkColumnKey, std::size_t subChunkCount) {
        return subChunkCount == 4u;
    };

    auto const snapshotResult = buildTerrainChunkInjectionPlan(snapshotInput);
    ASSERT_TRUE(snapshotResult.ok);
    EXPECT_EQ(snapshotResult.directSnapshotColumns.size(), 1u);
    EXPECT_TRUE(snapshotResult.directSnapshotColumns.contains(completeCol));
    EXPECT_FALSE(snapshotResult.directSnapshotColumns.contains(incompleteCol));
    EXPECT_EQ(snapshotResult.directLevelChunkIndices.size(), 1u);
    EXPECT_TRUE(snapshotResult.directLevelChunkIndices.contains(5));
    EXPECT_FALSE(snapshotResult.directLevelChunkIndices.contains(6));

    // seekFlushedBatch prevents the direct snapshot path even with complete subchunk coverage.
    snapshotInput.seekFlushedBatch = true;
    auto const flushedResult       = buildTerrainChunkInjectionPlan(snapshotInput);
    ASSERT_TRUE(flushedResult.ok);
    EXPECT_TRUE(flushedResult.directSnapshotColumns.empty());
    EXPECT_TRUE(flushedResult.directLevelChunkIndices.empty());

    // Non-snapshot mode: SubChunk targeting a loaded column without a LevelChunk in the batch becomes direct.
    ChunkColumnKey const                loadedCol{4, -2};
    std::vector<SubChunkPlanMeta> const liveSubChunks{
        SubChunkPlanMeta{
                         .index        = 70,
                         .decoded      = true,
                         .dimensionId  = 0,
                         .totalEntries = 1,
                         .entries      = {SubChunkEntryPlanMeta{.column = loadedCol, .subChunk = 0, .successful = true}},
                         },
    };

    TerrainChunkPlanInput liveInput;
    liveInput.minimumSubChunk           = -4;
    liveInput.subChunkCount             = 4;
    liveInput.applyingChunkSnapshot     = false;
    liveInput.subChunks                 = &liveSubChunks;
    liveInput.predicates.isLoadedColumn = [loadedCol](ChunkColumnKey pos) { return pos == loadedCol; };

    auto const liveResult = buildTerrainChunkInjectionPlan(liveInput);
    ASSERT_TRUE(liveResult.ok);
    EXPECT_EQ(liveResult.directSubChunkColumns.size(), 1u);
    EXPECT_TRUE(liveResult.directSubChunkColumns.contains(loadedCol));
    ASSERT_EQ(liveResult.pendingSubChunkPackets.size(), 1u);
    EXPECT_TRUE(liveResult.pendingSubChunkPackets[0].dependencies.empty());
}

TEST(TerrainChunkInjectionPlanTest, FiltersSubChunkEntriesAndBuildsColumnDependencies) {
    ChunkColumnKey const queuedCol{3, 4};

    std::vector<LevelChunkPlanMeta> const levelChunks{
        LevelChunkPlanMeta{.index = 7, .decoded = true, .dimensionId = 0, .pos = queuedCol},
    };

    std::vector<SubChunkPlanMeta> const subChunks{
        SubChunkPlanMeta{
                         .index        = 80,
                         .decoded      = true,
                         .dimensionId  = 0,
                         .totalEntries = 2,
                         .entries =
                {
                    SubChunkEntryPlanMeta{.column = queuedCol, .subChunk = 0, .successful = false},
                    SubChunkEntryPlanMeta{.column = queuedCol, .subChunk = 1, .successful = true},
                }, },
        SubChunkPlanMeta{
                         .index        = 81,
                         .decoded      = true,
                         .dimensionId  = 0,
                         .totalEntries = 1,
                         .entries      = {
                SubChunkEntryPlanMeta{.column = queuedCol, .subChunk = 2, .successful = true},
            }, },
    };

    TerrainChunkPlanInput input;
    input.subChunkCount = 4;
    input.levelChunks   = &levelChunks;
    input.subChunks     = &subChunks;

    auto const result = buildTerrainChunkInjectionPlan(input);
    ASSERT_TRUE(result.ok);
    ASSERT_EQ(result.pendingSubChunkPackets.size(), 2u);

    auto const& filteredPacket = result.pendingSubChunkPackets[0];
    EXPECT_EQ(filteredPacket.index, 80);
    EXPECT_TRUE(filteredPacket.needsFiltering);
    EXPECT_EQ(filteredPacket.playableCount, 1u);
    ASSERT_EQ(filteredPacket.dependencies.size(), 1u);
    EXPECT_EQ(filteredPacket.dependencies[0], queuedCol);

    auto const& cleanPacket = result.pendingSubChunkPackets[1];
    EXPECT_EQ(cleanPacket.index, 81);
    EXPECT_FALSE(cleanPacket.needsFiltering);
    EXPECT_EQ(cleanPacket.playableCount, 1u);
    ASSERT_EQ(cleanPacket.dependencies.size(), 1u);
    EXPECT_EQ(cleanPacket.dependencies[0], queuedCol);

    ASSERT_TRUE(result.remainingSubChunkPacketsByColumn.contains(queuedCol));
    EXPECT_EQ(result.remainingSubChunkPacketsByColumn.at(queuedCol), 2u);
}

TEST(TerrainChunkInjectionPlanTest, CrossVersionModeDropsInvalidWhileStrictModeFails) {
    ChunkColumnKey const missingCol{9, 9};

    std::vector<LevelChunkPlanMeta> const undecodedLevelChunk{
        LevelChunkPlanMeta{.index = 1, .decoded = false, .dimensionId = 0, .pos = ChunkColumnKey{0, 0}},
    };
    std::vector<SubChunkPlanMeta> const emptySubChunk{
        SubChunkPlanMeta{.index = 2, .decoded = true, .dimensionId = 0, .totalEntries = 0, .entries = {}},
    };
    std::vector<SubChunkPlanMeta> const oversizedSubChunk{
        SubChunkPlanMeta{.index = 3, .decoded = true, .dimensionId = 0, .totalEntries = 5, .entries = {}},
    };
    std::vector<SubChunkPlanMeta> const missingSnapshotSubChunk{
        SubChunkPlanMeta{
                         .index        = 4,
                         .decoded      = true,
                         .dimensionId  = 0,
                         .totalEntries = 1,
                         .entries      = {SubChunkEntryPlanMeta{.column = missingCol, .subChunk = 0, .successful = true}},
                         },
    };

    // Strict mode (crossVersionMode = false) fails on each invalid condition.
    {
        TerrainChunkPlanInput input;
        input.subChunkCount = 4;
        input.levelChunks   = &undecodedLevelChunk;
        auto const result   = buildTerrainChunkInjectionPlan(input);
        EXPECT_FALSE(result.ok);
        EXPECT_FALSE(result.errorMessage.empty());
    }
    {
        TerrainChunkPlanInput input;
        input.subChunkCount = 4;
        input.subChunks     = &emptySubChunk;
        auto const result   = buildTerrainChunkInjectionPlan(input);
        EXPECT_FALSE(result.ok);
        EXPECT_FALSE(result.errorMessage.empty());
    }
    {
        TerrainChunkPlanInput input;
        input.subChunkCount               = 4;
        input.maxSubChunkEntriesPerPacket = 4;
        input.subChunks                   = &oversizedSubChunk;
        auto const result                 = buildTerrainChunkInjectionPlan(input);
        EXPECT_FALSE(result.ok);
        EXPECT_FALSE(result.errorMessage.empty());
    }
    {
        TerrainChunkPlanInput input;
        input.subChunkCount         = 4;
        input.applyingChunkSnapshot = true;
        input.subChunks             = &missingSnapshotSubChunk;
        auto const result           = buildTerrainChunkInjectionPlan(input);
        EXPECT_FALSE(result.ok);
        EXPECT_FALSE(result.errorMessage.empty());
    }
    {
        TerrainChunkPlanInput input;
        input.subChunkCount    = 0;
        input.crossVersionMode = false;
        auto const result      = buildTerrainChunkInjectionPlan(input);
        EXPECT_FALSE(result.ok);
        EXPECT_FALSE(result.errorMessage.empty());
    }

    // Cross-version mode drops all four invalid packet kinds and succeeds when subChunkCount > 0.
    std::vector<SubChunkPlanMeta> const combinedInvalidSubChunks{
        emptySubChunk[0],
        oversizedSubChunk[0],
        missingSnapshotSubChunk[0],
    };

    TerrainChunkPlanInput crossVersionInput;
    crossVersionInput.subChunkCount               = 4;
    crossVersionInput.applyingChunkSnapshot       = true;
    crossVersionInput.crossVersionMode            = true;
    crossVersionInput.maxSubChunkEntriesPerPacket = 4;
    crossVersionInput.levelChunks                 = &undecodedLevelChunk;
    crossVersionInput.subChunks                   = &combinedInvalidSubChunks;

    auto const crossVersionResult = buildTerrainChunkInjectionPlan(crossVersionInput);
    ASSERT_TRUE(crossVersionResult.ok);
    EXPECT_EQ(crossVersionResult.droppedPacketCount, 4u);
    EXPECT_TRUE(crossVersionResult.pendingLevelChunkIndices.empty());
    EXPECT_TRUE(crossVersionResult.pendingSubChunkPackets.empty());

    // Even in cross-version mode, subChunkCount == 0 is a hard error.
    crossVersionInput.subChunkCount = 0;
    auto const zeroSubChunksResult  = buildTerrainChunkInjectionPlan(crossVersionInput);
    EXPECT_FALSE(zeroSubChunksResult.ok);
    EXPECT_FALSE(zeroSubChunksResult.errorMessage.empty());
}

} // namespace
} // namespace playback::core::replay
