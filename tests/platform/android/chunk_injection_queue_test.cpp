#include "playback/platform/android/mc/ChunkInjectionQueue.h"

#include "testing/test_framework.h"

namespace playback::platform::android::mc {
namespace {

using Drain = game::world::ChunkDrainStatus;

game::SubChunkPayload sample() {
    return {
        1,
        -2,
        3,
        -4,
        {9, 1, 0, 2},
        {}
    };
}

game::SerializedPacketData section() { return {174, buildSubChunkWirePacket(sample())}; }

game::SerializedPacketData level() {
    // X=-2, Z=3, dimension 1, request limit -1, cache off, one byte of biome data.
    return {58, std::string("\x03\x06\x02\xfe\xff\xff\xff\x0f\xff\xff\0\x01\x7f", 13)};
}

struct Fixture {
    ChunkInjectionQueue queue;
    bool                resident{true};
    int                 packets{};
    int                 notifications{};
    int                 dirty{};
    ChunkDispatchHooks  hooks{
        [this](int dim, int x, int z) { return resident && dim == 1 && x == -2 && z == 3; },
        [this](uint16_t id, std::string_view data) {
            ++packets;
            return (id == 58 || id == 174) && !data.empty();
        },
        [this](int dim, int x, int z, int8_t y) {
            ++notifications;
            return dim == 1 && x == -2 && z == 3 && y == -4;
        },
        [this](int dim, int x, int z) {
            ++dirty;
            return dim == 1 && x == -2 && z == 3;
        },
    };

    Drain drain(bool exporting = false) { return queue.drain(std::nullopt, exporting, 100, hooks); }
};

TEST(ChunkInjectionQueueTest, AcceptsRequestLimitAndLegacyOrCerealSections) {
    for (auto layout : {SubChunkWireLayout::Legacy, SubChunkWireLayout::Cereal}) {
        Fixture f;
        auto    p = sample();
        p.heightMapBytes.resize(256, 7);
        auto data = buildSubChunkWirePacket(p, layout);
        p.serializedBytes.clear();
        auto air = buildSubChunkWirePacket(p, layout);
        ASSERT_TRUE(f.queue.enqueue(
            1,
            {
                level(),
                {174, data},
                {174, air }
        },
            true
        ));
        EXPECT_EQ(f.drain(), Drain::CompletedYieldOneTick);
        EXPECT_EQ(f.notifications, 1);
        EXPECT_EQ(f.dirty, 1);
        auto truncated = level();
        truncated.payload.erase(9, 1);
        EXPECT_FALSE(f.queue.enqueue(1, {truncated}, false));
    }
}

TEST(ChunkInjectionQueueTest, AcceptsNativeOptionalLimitAndBiomeFlag) {
    Fixture                    f;
    game::SerializedPacketData native{58, std::string("\x03\x06\x02\0\x01\x01\0\0\x01\x7f\0", 11)};
    ASSERT_TRUE(f.queue.enqueue(1, {native}, false));
    EXPECT_EQ(f.drain(), Drain::Completed);
    EXPECT_EQ(f.dirty, 1);
}

TEST(ChunkInjectionQueueTest, ModernEntriesUseSignedOffsetsFromFixedOrigin) {
    Fixture f;
    auto    pkt      = section();
    pkt.payload[14]  = 2;
    auto entry       = pkt.payload.substr(15);
    entry[0]         = static_cast<char>(-3);
    entry[1]         = 2;
    entry[2]         = static_cast<char>(-6);
    pkt.payload     += entry;
    std::set<std::tuple<int, int, int>> received;
    f.hooks.isChunkResident = [](int, int, int) { return true; };
    f.hooks.notifySubChunk  = [&](int dim, int x, int z, int8_t y) {
        return dim == 1 && received.emplace(x, y, z).second;
    };
    f.hooks.markDirty = [](int, int, int) { return true; };
    ASSERT_TRUE(f.queue.enqueue(1, {pkt}, false));
    EXPECT_EQ(f.drain(), Drain::Completed);
    EXPECT_EQ(received.size(), 2u);
    EXPECT_TRUE(received.contains({-2, -4, 3}));
    EXPECT_TRUE(received.contains({-5, -2, -3}));
}

TEST(ChunkInjectionQueueTest, SnapshotWaitsForResidencyWithoutRedispatch) {
    Fixture f;
    EXPECT_EQ(f.drain(), Drain::Idle);
    f.resident = false;
    ASSERT_TRUE(f.queue.enqueue(1, {level(), section()}, true));
    EXPECT_TRUE(f.queue.holdsReplay());
    EXPECT_FALSE(f.queue.isSettled());
    EXPECT_EQ(f.queue.drain(100, false, 100, f.hooks), Drain::HoldsReplay);
    EXPECT_EQ(f.packets, 0);
    EXPECT_EQ(f.drain(), Drain::HoldsReplay);
    EXPECT_EQ(f.packets, 2);
    EXPECT_EQ(f.notifications, 0);
    EXPECT_EQ(f.dirty, 0);
    f.resident = true;
    EXPECT_EQ(f.drain(), Drain::CompletedYieldOneTick);
    EXPECT_EQ(f.packets, 2);
    EXPECT_EQ(f.notifications, 1);
    EXPECT_EQ(f.dirty, 1);
    EXPECT_FALSE(f.queue.holdsReplay());
    EXPECT_TRUE(f.queue.isSettled());
    EXPECT_EQ(f.drain(), Drain::Idle);
}

TEST(ChunkInjectionQueueTest, ReceiptsSurviveDrainAndExpireOnSnapshotOrWorldReset) {
    Fixture f;
    ASSERT_TRUE(f.queue.enqueue(1, {section(), section()}, false));
    EXPECT_EQ(f.drain(), Drain::Completed);
    ASSERT_TRUE(f.queue.enqueue(1, {section()}, false));
    EXPECT_EQ(f.drain(), Drain::Completed);
    EXPECT_EQ(f.notifications, 1);
    EXPECT_EQ(f.dirty, 2);
    ASSERT_TRUE(f.queue.enqueue(1, {section()}, true));
    EXPECT_EQ(f.drain(true), Drain::Completed);
    EXPECT_EQ(f.notifications, 2);
    f.queue.resetWorldState();
    ASSERT_TRUE(f.queue.enqueue(1, {section()}, false));
    EXPECT_EQ(f.drain(), Drain::Completed);
    EXPECT_EQ(f.notifications, 3);
    ASSERT_TRUE(f.queue.enqueue(1, {level()}, true));
    ASSERT_TRUE(f.queue.enqueue(1, {}, true));
    EXPECT_EQ(f.drain(), Drain::Idle);
    EXPECT_TRUE(f.queue.isSettled());
}

TEST(ChunkInjectionQueueTest, BulkCatchUpCoalescesLandingRebuildsByDimension) {
    Fixture f;
    f.queue.setSeekBulkCatchUp(true);
    ASSERT_TRUE(f.queue.enqueue(1, {section()}, true));
    EXPECT_EQ(f.drain(), Drain::Completed);
    ASSERT_TRUE(f.queue.enqueue(1, {level()}, false));
    EXPECT_EQ(f.drain(), Drain::Completed);
    EXPECT_EQ(f.notifications, 1);
    EXPECT_TRUE(f.queue.flushLanding(2, f.hooks));
    EXPECT_EQ(f.dirty, 0);
    EXPECT_TRUE(f.queue.flushLanding(1, f.hooks));
    EXPECT_TRUE(f.queue.flushLanding(1, f.hooks));
    EXPECT_EQ(f.dirty, 1);
    EXPECT_TRUE(f.queue.isSettled());
    f.queue.setSeekBulkCatchUp(false);
}

TEST(ChunkInjectionQueueTest, EncodesSingleEntryAirAndHeightMapRows) {
    auto p = sample();
    p.serializedBytes.clear();
    auto const        air = buildSubChunkWirePacket(p);
    std::string const header("\0\x02\xfe\xff\xff\xff\xfc\xff\xff\xff\x03\0\0\0\x01\0\0\0", 18);
    EXPECT_EQ(air, header + std::string("\x06\0\0\0\0\0\0", 7));
    p = sample();
    p.heightMapBytes.resize(256);
    std::string expected = header + std::string("\x01\x01\x04\x09\x01\0\x02\x01\x01", 9);
    for (size_t i = 0; i < 256; ++i) {
        if (i % 16 == 0) expected.push_back(16);
        p.heightMapBytes[i] = static_cast<uint8_t>(i);
        expected.push_back(static_cast<char>(i));
    }
    expected.append(3, '\0');
    auto const wire = buildSubChunkWirePacket(p);
    EXPECT_EQ(wire, expected);
    Fixture f;
    ASSERT_TRUE(f.queue.enqueue(
        1,
        {
            {174, wire},
            {174, air }
    },
        false
    ));
    EXPECT_EQ(f.drain(), Drain::Completed);
    EXPECT_EQ(f.notifications, 1);
    EXPECT_EQ(f.packets, 2);
}

TEST(ChunkInjectionQueueTest, RejectsBadBatchesAtomically) {
    Fixture f;
    ASSERT_TRUE(f.queue.enqueue(1, {level()}, true));
    EXPECT_FALSE(f.queue.enqueue(-1, {}, true));
    EXPECT_FALSE(f.queue.enqueue(1, {}, false));
    EXPECT_FALSE(f.queue.enqueue(
        1,
        {
            {174, {}}
    },
        true
    ));
    EXPECT_FALSE(f.queue.enqueue(
        1,
        {
            {58, "\x80"}
    },
        false
    ));
    EXPECT_FALSE(f.queue.enqueue(
        1,
        {
            {42, "data"}
    },
        false
    ));
    EXPECT_FALSE(f.queue.enqueue(0, {level()}, true));
    EXPECT_FALSE(f.queue.enqueue(2, {section()}, false));
    auto bad = section();
    bad.payload.pop_back();
    EXPECT_FALSE(f.queue.enqueue(1, {section(), bad}, true));
    EXPECT_EQ(f.drain(), Drain::CompletedYieldOneTick);
    EXPECT_EQ(f.packets, 1);
    auto        p = sample();
    std::string error;
    p.heightMapBytes.resize(255);
    EXPECT_FALSE(validateSubChunkPayload(p, &error));
    EXPECT_FALSE(error.empty());
    p.heightMapBytes.clear();
    p.dimensionId = -1;
    EXPECT_TRUE(buildSubChunkWirePacket(p).empty());
}

TEST(ChunkInjectionQueueTest, DispatchFailureAndResidencyTimeoutReleaseHold) {
    Fixture f;
    ASSERT_TRUE(f.queue.enqueue(1, {level(), section()}, true));
    auto hooks           = f.hooks;
    hooks.dispatchPacket = [](uint16_t id, std::string_view) { return id == 58; };
    EXPECT_EQ(f.queue.drain(std::nullopt, false, 0, hooks), Drain::Failed);
    EXPECT_TRUE(f.queue.isSettled());
    EXPECT_FALSE(f.queue.holdsReplay());
    EXPECT_EQ(f.drain(), Drain::Idle);
    f.resident = false;
    ASSERT_TRUE(f.queue.enqueue(1, {section()}, true));
    EXPECT_EQ(f.drain(), Drain::HoldsReplay);
    EXPECT_EQ(f.queue.drain(std::nullopt, false, 11'000'000'000, f.hooks), Drain::Failed);
    EXPECT_TRUE(f.queue.isSettled());
    EXPECT_FALSE(f.queue.holdsReplay());
}

TEST(ChunkInjectionQueueTest, SynchronousSnapshotReplacementDiscardsOldCompletions) {
    Fixture f;
    ASSERT_TRUE(f.queue.enqueue(1, {section()}, true));
    auto hooks           = f.hooks;
    hooks.dispatchPacket = [&](uint16_t, std::string_view) { return f.queue.enqueue(1, {level()}, true); };
    EXPECT_EQ(f.queue.drain(std::nullopt, false, 0, hooks), Drain::HoldsReplay);
    EXPECT_EQ(f.drain(), Drain::CompletedYieldOneTick);
    EXPECT_EQ(f.notifications, 0);
    EXPECT_EQ(f.dirty, 1);
}

TEST(ChunkInjectionQueueTest, CancelDiscardsRemainingStream) {
    Fixture f;
    ASSERT_TRUE(f.queue.enqueue(1, std::vector<game::SerializedPacketData>(40, section()), false));
    EXPECT_EQ(f.queue.drain(99, false, 100, f.hooks), Drain::StreamingContinue);
    EXPECT_EQ(f.packets, 0);
    EXPECT_EQ(f.drain(), Drain::StreamingContinue);
    EXPECT_TRUE(f.packets > 0 && f.packets < 40);
    EXPECT_FALSE(f.queue.holdsReplay());
    f.queue.cancel();
    EXPECT_TRUE(f.queue.isSettled());
    EXPECT_EQ(f.drain(), Drain::Idle);
}

} // namespace
} // namespace playback::platform::android::mc
