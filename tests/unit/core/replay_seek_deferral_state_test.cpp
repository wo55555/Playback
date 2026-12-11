#include "playback/core/replay/ReplaySeekDeferralState.h"

#include <string>
#include <vector>

#include "testing/test_framework.h"

namespace playback::core::replay {
namespace {

ChunkColumnKey column(int32_t x, int32_t z) { return ChunkColumnKey{x, z}; }

ReplaySeekDeferralState::RecordedChunk levelChunk(ChunkColumnKey pos, bool carriesBlockData) {
    return ReplaySeekDeferralState::RecordedChunk{
        .isLevelChunk     = true,
        .column           = pos,
        .carriesBlockData = carriesBlockData,
        .places           = {},
    };
}

ReplaySeekDeferralState::RecordedChunk subChunk(std::vector<ReplaySeekDeferralState::DeferredSubChunkPlace> places) {
    return ReplaySeekDeferralState::RecordedChunk{
        .isLevelChunk     = false,
        .column           = {},
        .carriesBlockData = false,
        .places           = std::move(places),
    };
}

ReplaySeekDeferralState::DeferredSubChunkPlace place(ChunkColumnKey pos, int y, bool successful) {
    return ReplaySeekDeferralState::DeferredSubChunkPlace{pos, y, successful};
}

void expectMask(ReplaySeekDeferralState::FlushedSubChunk const& flushed, std::vector<bool> const& expected) {
    ASSERT_EQ(flushed.keepEntryMask.size(), expected.size());
    for (size_t i = 0; i < expected.size(); ++i) {
        EXPECT_EQ(static_cast<bool>(flushed.keepEntryMask[i]), static_cast<bool>(expected[i]));
    }
}

TEST(ReplaySeekDeferralStateTest, LaterPacketStrictlyDominatesEarlierPacketForSamePlace) {
    ReplaySeekDeferralState state;

    EXPECT_TRUE(state.defer(true, 1, levelChunk(column(3, 4), true), false));
    EXPECT_TRUE(state.holdsColumn(column(3, 4)));
    EXPECT_TRUE(state.defer(true, 2, levelChunk(column(3, 4), true), false));
    EXPECT_FALSE(state.defer(false, 9, levelChunk(column(8, 8), true), false));
    EXPECT_FALSE(state.holdsColumn(column(8, 8)));

    auto const flushed = state.flush({});
    EXPECT_TRUE(flushed.hadDeferred);
    ASSERT_EQ(flushed.levelChunkIndices.size(), 1u);
    EXPECT_EQ(flushed.levelChunkIndices[0], 2);
    EXPECT_TRUE(flushed.subChunks.empty());
    EXPECT_FALSE(state.flushedBatch());
    EXPECT_FALSE(state.chunksDeferred());
    EXPECT_FALSE(state.holdsColumn(column(3, 4)));

    // Equal sequences never dominate: the surviving packet is the latest one recorded.
    EXPECT_TRUE(state.defer(true, 3, levelChunk(column(1, 1), true), false));
    EXPECT_FALSE(state.isLevelChunkSuperseded(column(1, 1), 0));
    auto const alone = state.flush({});
    ASSERT_EQ(alone.levelChunkIndices.size(), 1u);
    EXPECT_EQ(alone.levelChunkIndices[0], 3);
}

TEST(ReplaySeekDeferralStateTest, RequestModeLevelChunkDoesNotDominateSubchunksOrBlockUpdates) {
    ReplaySeekDeferralState state;
    auto const              pos = column(2, -1);

    EXPECT_TRUE(state.defer(true, 10, subChunk({place(pos, 4, true), place(pos, 5, true)}), false));
    EXPECT_TRUE(state.holdBlockPacket(21, "update-a", pos, 4));
    EXPECT_TRUE(state.defer(true, 11, levelChunk(pos, false), false));
    EXPECT_TRUE(state.holdsColumn(pos));
    EXPECT_TRUE(state.holdsSubChunk(pos, 4));
    EXPECT_FALSE(state.holdsSubChunk(pos, 9));

    auto const flushed = state.flush({});
    ASSERT_EQ(flushed.levelChunkIndices.size(), 1u);
    EXPECT_EQ(flushed.levelChunkIndices[0], 11);
    ASSERT_EQ(flushed.subChunks.size(), 1u);
    EXPECT_EQ(flushed.subChunks[0].index, 10);
    EXPECT_FALSE(flushed.subChunks[0].partial);

    EXPECT_TRUE(state.hasReleasedPackets());
    auto const released = state.takeReleased();
    ASSERT_EQ(released.size(), 1u);
    EXPECT_EQ(released[0].id, 21);
    EXPECT_EQ(released[0].payload, "update-a");
    EXPECT_FALSE(released[0].recordedLocalPlayer);
    EXPECT_FALSE(state.hasReleasedPackets());
}

TEST(ReplaySeekDeferralStateTest, BlockDataLevelChunkDominatesEarlierSubchunksAndBlockUpdates) {
    ReplaySeekDeferralState state;
    auto const              pos = column(-4, 7);

    EXPECT_TRUE(state.defer(true, 1, subChunk({place(pos, 2, true)}), false));
    EXPECT_TRUE(state.holdBlockPacket(22, "buried", pos, 2));
    EXPECT_TRUE(state.defer(true, 2, levelChunk(pos, true), false));
    EXPECT_TRUE(state.holdBlockPacket(23, "after", pos, 2));

    auto const flushed = state.flush({});
    ASSERT_EQ(flushed.levelChunkIndices.size(), 1u);
    EXPECT_EQ(flushed.levelChunkIndices[0], 2);
    EXPECT_TRUE(flushed.subChunks.empty());

    auto const released = state.takeReleased();
    ASSERT_EQ(released.size(), 1u);
    EXPECT_EQ(released[0].id, 23);
    EXPECT_EQ(released[0].payload, "after");
}

TEST(ReplaySeekDeferralStateTest, PartialSubchunkKeepsFailedAndUnsupersededEntries) {
    ReplaySeekDeferralState state;
    auto const              left  = column(0, 0);
    auto const              right = column(1, 0);

    EXPECT_TRUE(state.defer(
        true,
        40,
        subChunk({
            place(left, 1, true),
            place(left, 2, false),
            place(right, 3, true),
            place(right, 4, true),
        }),
        false
    ));
    // A later subchunk replaces one successful place. The failed place and the other successful place stay.
    EXPECT_TRUE(state.defer(true, 41, subChunk({place(left, 1, true)}), false));

    auto const flushed = state.flush({});
    EXPECT_TRUE(flushed.levelChunkIndices.empty());
    ASSERT_EQ(flushed.subChunks.size(), 2u);

    EXPECT_EQ(flushed.subChunks[0].index, 40);
    EXPECT_TRUE(flushed.subChunks[0].partial);
    expectMask(flushed.subChunks[0], {false, true, true, true});

    EXPECT_EQ(flushed.subChunks[1].index, 41);
    EXPECT_FALSE(flushed.subChunks[1].partial);
    EXPECT_TRUE(flushed.subChunks[1].keepEntryMask.empty());
}

TEST(ReplaySeekDeferralStateTest, PassthroughChunksStayWholeWithoutUpdatingMaps) {
    ReplaySeekDeferralState state;
    auto const              pos = column(5, 5);

    EXPECT_TRUE(state.defer(true, 7, levelChunk(pos, true), true));
    EXPECT_TRUE(state.defer(true, 8, subChunk({place(pos, 0, true)}), true));
    EXPECT_FALSE(state.holdsColumn(pos));
    EXPECT_FALSE(state.holdsSubChunk(pos, 0));
    EXPECT_FALSE(state.holdBlockPacket(21, "loose", pos, 0));

    // A later live packet cannot dominate a packet that was never entered into the maps.
    EXPECT_TRUE(state.defer(true, 9, levelChunk(pos, true), false));

    auto const flushed = state.flush({});
    ASSERT_EQ(flushed.levelChunkIndices.size(), 2u);
    EXPECT_EQ(flushed.levelChunkIndices[0], 7);
    EXPECT_EQ(flushed.levelChunkIndices[1], 9);
    ASSERT_EQ(flushed.subChunks.size(), 1u);
    EXPECT_EQ(flushed.subChunks[0].index, 8);
    EXPECT_FALSE(flushed.subChunks[0].partial);
    EXPECT_FALSE(state.hasReleasedPackets());
}

TEST(ReplaySeekDeferralStateTest, StreamingBatchReleasesSurvivingBlocksAndClearsMaps) {
    ReplaySeekDeferralState state;
    auto const              pos = column(6, -2);
    state.setTimelineStreaming(true);

    state.trackStreaming(subChunk({place(pos, 3, true)}), false);
    EXPECT_TRUE(state.holdBlockPacket(30, "kept", pos, 3));
    state.trackStreaming(levelChunk(pos, false), false);
    EXPECT_TRUE(state.holdBlockPacket(31, "also-kept", pos, 3));
    state.trackStreaming(levelChunk(column(9, 9), true), true);
    EXPECT_FALSE(state.holdsColumn(column(9, 9)));

    state.finishStreamingBatch();
    EXPECT_FALSE(state.timelineStreaming());
    EXPECT_FALSE(state.holdsColumn(pos));
    EXPECT_FALSE(state.holdsSubChunk(pos, 3));
    EXPECT_FALSE(state.chunksDeferred());

    auto const released = state.takeReleased();
    ASSERT_EQ(released.size(), 2u);
    EXPECT_EQ(released[0].payload, "kept");
    EXPECT_EQ(released[1].payload, "also-kept");

    // A block-data column tracked afterwards replaces the earlier held update.
    state.setTimelineStreaming(true);
    state.trackStreaming(subChunk({place(pos, 3, true)}), false);
    EXPECT_TRUE(state.holdBlockPacket(32, "old", pos, 3));
    state.trackStreaming(levelChunk(pos, true), false);
    state.finishStreamingBatch();
    EXPECT_FALSE(state.hasReleasedPackets());
}

TEST(ReplaySeekDeferralStateTest, InterruptAndResumeRoundTripThroughConsumeTickResuming) {
    ReplaySeekDeferralState state;

    state.interruptForChunk(40, "entity", true, false);
    EXPECT_FALSE(state.tickInterrupted());
    state.interruptForChunk(41, "entity-held", false, true);
    EXPECT_TRUE(state.tickInterrupted());
    EXPECT_FALSE(state.tickResuming());

    auto const released = state.takeReleased();
    EXPECT_FALSE(state.tickInterrupted());
    EXPECT_TRUE(state.tickResuming());
    ASSERT_EQ(released.size(), 2u);
    EXPECT_TRUE(released[0].recordedLocalPlayer);
    EXPECT_EQ(released[0].payload, "entity");
    EXPECT_FALSE(released[1].recordedLocalPlayer);
    EXPECT_EQ(released[1].id, 41);

    EXPECT_TRUE(state.consumeTickResuming());
    EXPECT_FALSE(state.tickResuming());
    EXPECT_FALSE(state.consumeTickResuming());

    state.setWindowEntered(true);
    state.interruptForChunk(42, "again", false, true);
    EXPECT_TRUE(state.takeReleased().size() == 1u);
    EXPECT_TRUE(state.tickResuming());
    state.resetSeekWindow();
    EXPECT_FALSE(state.windowEntered());
    EXPECT_FALSE(state.tickResuming());

    state.setWindowEntered(true);
    state.reopenSeekWindow();
    EXPECT_FALSE(state.windowEntered());
}

TEST(ReplaySeekDeferralStateTest, ClearPreservesDimensionEntryChunksAndDropsEverythingElse) {
    ReplaySeekDeferralState state;
    auto const              pos = column(1, 2);

    state.setDimensionEntryChunks(true);
    state.setFlushedBatch(true);
    state.setTimelineStreaming(true);
    state.setWindowEntered(true);
    EXPECT_TRUE(state.defer(true, 1, levelChunk(pos, true), false));
    EXPECT_TRUE(state.holdBlockPacket(21, "pending", pos, 0));
    state.interruptForChunk(50, "queued", true, true);
    EXPECT_TRUE(state.chunksDeferred());
    EXPECT_TRUE(state.tickInterrupted());
    EXPECT_TRUE(state.hasReleasedPackets());

    state.clear();

    EXPECT_TRUE(state.dimensionEntryChunks());
    EXPECT_FALSE(state.chunksDeferred());
    EXPECT_FALSE(state.flushedBatch());
    EXPECT_FALSE(state.timelineStreaming());
    EXPECT_FALSE(state.windowEntered());
    EXPECT_FALSE(state.tickInterrupted());
    EXPECT_FALSE(state.tickResuming());
    EXPECT_FALSE(state.hasReleasedPackets());
    EXPECT_FALSE(state.holdsColumn(pos));

    // The sequence restarts, so a fresh packet is not dominated by anything recorded before clear.
    EXPECT_TRUE(state.defer(true, 2, levelChunk(pos, true), false));
    EXPECT_FALSE(state.isLevelChunkSuperseded(pos, 1));
    auto const flushed = state.flush({});
    EXPECT_FALSE(flushed.empty());
    ASSERT_EQ(flushed.levelChunkIndices.size(), 1u);
    EXPECT_EQ(flushed.levelChunkIndices[0], 2);
    EXPECT_TRUE(state.dimensionEntryChunks());
}

TEST(ReplaySeekDeferralStateTest, EmptyFlushAndFullySupersededSubchunkLeaveNoIndices) {
    ReplaySeekDeferralState state;

    auto const idle = state.flush({});
    EXPECT_FALSE(idle.hadDeferred);
    EXPECT_TRUE(idle.empty());
    EXPECT_FALSE(state.flushedBatch());

    auto const pos = column(0, 1);
    EXPECT_TRUE(state.defer(true, 3, subChunk({place(pos, 1, false)}), false));
    auto const failedOnly = state.flush({});
    EXPECT_TRUE(failedOnly.hadDeferred);
    EXPECT_TRUE(failedOnly.subChunks.empty());
    EXPECT_TRUE(failedOnly.empty());

    // Seek flush replays a packet that placed nothing; the default flush above still drops it.
    EXPECT_TRUE(state.defer(true, 6, subChunk({place(pos, 1, false), place(pos, 2, false)}), false));
    auto const replayed = state.flush(ReplaySeekDeferralState::FlushOptions{.replayFailedOnly = true});
    EXPECT_TRUE(replayed.hadDeferred);
    ASSERT_EQ(replayed.subChunks.size(), 1u);
    EXPECT_EQ(replayed.subChunks[0].index, 6);
    EXPECT_FALSE(replayed.subChunks[0].partial);
    EXPECT_TRUE(replayed.subChunks[0].keepEntryMask.empty());

    EXPECT_TRUE(state.defer(true, 4, subChunk({place(pos, 1, true), place(pos, 2, true)}), false));
    EXPECT_TRUE(state.defer(true, 5, levelChunk(pos, true), false));
    auto const replaced = state.flush({});
    EXPECT_TRUE(replaced.subChunks.empty());
    ASSERT_EQ(replaced.levelChunkIndices.size(), 1u);
    EXPECT_EQ(replaced.levelChunkIndices[0], 5);
}

TEST(ReplaySeekDeferralStateTest, FullySupersededSubchunkDropsFailedPlacesToo) {
    ReplaySeekDeferralState state;
    auto const              pos = column(2, 3);

    // A failed place is not a rewrite. Once every successful place is replaced, the packet is dropped whole,
    // including its failed entries, whether or not the caller replays failed-only packets.
    EXPECT_TRUE(state.defer(true, 8, subChunk({place(pos, 1, false), place(pos, 2, true)}), false));
    EXPECT_TRUE(state.defer(true, 9, levelChunk(pos, true), false));
    auto const seekFlush = state.flush(ReplaySeekDeferralState::FlushOptions{.replayFailedOnly = true});
    EXPECT_TRUE(seekFlush.subChunks.empty());
    ASSERT_EQ(seekFlush.levelChunkIndices.size(), 1u);
    EXPECT_EQ(seekFlush.levelChunkIndices[0], 9);

    EXPECT_TRUE(state.defer(true, 10, subChunk({place(pos, 1, true), place(pos, 4, false)}), false));
    EXPECT_TRUE(state.defer(true, 11, subChunk({place(pos, 1, true)}), false));
    auto const defaultFlush = state.flush({});
    ASSERT_EQ(defaultFlush.subChunks.size(), 1u);
    EXPECT_EQ(defaultFlush.subChunks[0].index, 11);
    EXPECT_FALSE(defaultFlush.subChunks[0].partial);
}

} // namespace
} // namespace playback::core::replay
