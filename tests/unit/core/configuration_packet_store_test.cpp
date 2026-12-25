#include "playback/core/protocol/PacketIds.h"
#include "playback/core/recording/ConfigurationPacketStore.h"

#include <cstdint>
#include <optional>
#include <string>

#include "testing/test_framework.h"

namespace playback::core::recording {
namespace {

TEST(ConfigurationPacketStoreTest, RetentionClassesProtectHandshakeAndRequiredRegistriesFromSequenceOverflow) {
    ConfigurationPacketStore       store;
    ConfigurationStorePolicy const policy{6, 1, 2, 2};
    auto const                     observe = [&](uint16_t id, std::string const& payload) {
        return store.observe(id, payload, packet::describePacketLifecycle(id), policy);
    };

    ASSERT_TRUE(observe(protocol::PacketIds::ResourcePacksInfo, "packs"));
    // Exercise StartGame's registry retention independently of the pre-world lifecycle override.
    packet::PacketLifecycleSemantics const registry{packet::PacketLifecycle::SnapshotLatest};
    ASSERT_TRUE(store.observe(protocol::PacketIds::StartGame, "start", registry, policy));
    ASSERT_TRUE(observe(protocol::PacketIds::ItemRegistryPacket, "items"));
    ASSERT_TRUE(observe(protocol::PacketIds::AvailableCommands, "commands"));
    for (int i = 0; i < 16; ++i) {
        ASSERT_TRUE(observe(protocol::PacketIds::UpdateSoftEnum, std::to_string(i)));
        EXPECT_TRUE(store.contains(protocol::PacketIds::ResourcePacksInfo));
        EXPECT_TRUE(store.contains(protocol::PacketIds::StartGame));
        EXPECT_TRUE(store.contains(protocol::PacketIds::ItemRegistryPacket));
    }
    EXPECT_EQ(store.stats().evictedSequence, 14u);
    EXPECT_EQ(store.stats().evictedLatest, 0u);
    EXPECT_FALSE(observe(protocol::PacketIds::ResourcePackStack, "stack"));
    EXPECT_FALSE(observe(protocol::PacketIds::BiomeDefinitionList, "biomes"));
    EXPECT_FALSE(store.contains(protocol::PacketIds::ResourcePackStack));
    EXPECT_FALSE(store.contains(protocol::PacketIds::BiomeDefinitionList));
    EXPECT_TRUE(observe(protocol::PacketIds::ItemRegistryPacket, "updated items"));
    EXPECT_EQ(store.stats().rejectedProtectedOverflow, 1u);
    EXPECT_EQ(store.stats().rejectedRegistryOverflow, 1u);
    ASSERT_EQ(store.size(), 6u);
    EXPECT_EQ(store.packets()[0].payload, "packs");
    EXPECT_EQ(store.packets()[1].payload, "start");
    EXPECT_EQ(store.packets()[2].packetId, protocol::PacketIds::ItemRegistryPacket);
    EXPECT_EQ(store.packets()[2].payload, "updated items");
    EXPECT_EQ(store.packets()[3].payload, "commands");
    EXPECT_EQ(store.packets()[4].payload, "14");
    EXPECT_EQ(store.packets()[5].payload, "15");
}

TEST(ConfigurationPacketStoreTest, InitialStateContainsSizeAndClear) {
    ConfigurationPacketStore store;

    EXPECT_TRUE(store.empty());
    EXPECT_EQ(store.size(), 0u);
    EXPECT_TRUE(store.packets().empty());
    EXPECT_FALSE(store.contains(10));

    EXPECT_TRUE(store.observe(10, "alpha", false, std::nullopt, false));
    EXPECT_TRUE(store.observe(20, "beta", false, std::nullopt, false));

    EXPECT_FALSE(store.empty());
    EXPECT_EQ(store.size(), 2u);
    EXPECT_TRUE(store.contains(10));
    EXPECT_TRUE(store.contains(20));
    EXPECT_FALSE(store.contains(30));
    ASSERT_EQ(store.packets().size(), 2u);
    EXPECT_EQ(store.packets()[0].packetId, 10u);
    EXPECT_EQ(store.packets()[0].payload, "alpha");
    EXPECT_EQ(store.packets()[1].packetId, 20u);
    EXPECT_EQ(store.packets()[1].payload, "beta");

    store.clear();

    EXPECT_TRUE(store.empty());
    EXPECT_EQ(store.size(), 0u);
    EXPECT_TRUE(store.packets().empty());
    EXPECT_FALSE(store.contains(10));
    EXPECT_FALSE(store.contains(20));

    EXPECT_TRUE(store.observe(10, "alpha", false, std::nullopt, false));
    EXPECT_EQ(store.size(), 1u);
    EXPECT_TRUE(store.contains(10));
}

TEST(ConfigurationPacketStoreTest, DuplicatePayloadSuppressionReturnsFalseWithoutAppending) {
    ConfigurationPacketStore store;

    EXPECT_TRUE(store.observe(10, "v1", false, std::nullopt, false));
    EXPECT_FALSE(store.observe(10, "v1", false, std::nullopt, false));
    EXPECT_FALSE(store.observe(10, "v1", false, std::nullopt, true));
    EXPECT_EQ(store.size(), 1u);

    EXPECT_TRUE(store.observe(20, "seq-a", false, std::nullopt, true));
    EXPECT_TRUE(store.observe(20, "seq-b", false, std::nullopt, true));
    EXPECT_FALSE(store.observe(20, "seq-b", false, std::nullopt, true));
    ASSERT_EQ(store.size(), 3u);
    EXPECT_EQ(store.packets()[1].payload, "seq-a");
    EXPECT_EQ(store.packets()[2].payload, "seq-b");
}

TEST(ConfigurationPacketStoreTest, InPlaceUpdateVersusSequenceAppend) {
    ConfigurationPacketStore store;

    EXPECT_TRUE(store.observe(10, "a1", false, std::nullopt, false));
    EXPECT_TRUE(store.observe(20, "b1", false, std::nullopt, false));

    EXPECT_TRUE(store.observe(10, "a2", false, std::nullopt, false));
    ASSERT_EQ(store.size(), 2u);
    EXPECT_EQ(store.packets()[0].packetId, 10u);
    EXPECT_EQ(store.packets()[0].payload, "a2");
    EXPECT_EQ(store.packets()[1].packetId, 20u);
    EXPECT_EQ(store.packets()[1].payload, "b1");

    EXPECT_TRUE(store.observe(20, "b2", false, std::nullopt, true));
    ASSERT_EQ(store.size(), 3u);
    EXPECT_EQ(store.packets()[0].packetId, 10u);
    EXPECT_EQ(store.packets()[0].payload, "a2");
    EXPECT_EQ(store.packets()[1].packetId, 20u);
    EXPECT_EQ(store.packets()[1].payload, "b1");
    EXPECT_EQ(store.packets()[2].packetId, 20u);
    EXPECT_EQ(store.packets()[2].payload, "b2");

    EXPECT_TRUE(store.observe(20, "b3", false, std::nullopt, false));
    ASSERT_EQ(store.size(), 3u);
    EXPECT_EQ(store.packets()[1].payload, "b1");
    EXPECT_EQ(store.packets()[2].payload, "b3");
}

TEST(ConfigurationPacketStoreTest, StartsEpochResetsPriorEntries) {
    ConfigurationPacketStore store;

    EXPECT_TRUE(store.observe(10, "a", false, std::nullopt, false));
    EXPECT_TRUE(store.observe(20, "b", false, std::nullopt, false));
    EXPECT_EQ(store.size(), 2u);

    EXPECT_TRUE(store.observe(30, "epoch-1", true, std::nullopt, false));
    ASSERT_EQ(store.size(), 1u);
    EXPECT_FALSE(store.contains(10));
    EXPECT_FALSE(store.contains(20));
    EXPECT_TRUE(store.contains(30));
    EXPECT_EQ(store.packets()[0].packetId, 30u);
    EXPECT_EQ(store.packets()[0].payload, "epoch-1");

    EXPECT_TRUE(store.observe(30, "epoch-1", true, std::nullopt, false));
    ASSERT_EQ(store.size(), 1u);
    EXPECT_EQ(store.packets()[0].payload, "epoch-1");
}

TEST(ConfigurationPacketStoreTest, SupersedesErasesAllMatchingEntriesAndRebuildsIndices) {
    ConfigurationPacketStore store;

    EXPECT_TRUE(store.observe(10, "old-1", false, std::nullopt, true));
    EXPECT_TRUE(store.observe(20, "keep", false, std::nullopt, false));
    EXPECT_TRUE(store.observe(10, "old-2", false, std::nullopt, true));
    EXPECT_TRUE(store.observe(30, "tail", false, std::nullopt, false));
    EXPECT_EQ(store.size(), 4u);

    EXPECT_TRUE(store.observe(40, "replacement", false, uint16_t{10}, false));
    ASSERT_EQ(store.size(), 3u);
    EXPECT_FALSE(store.contains(10));
    EXPECT_TRUE(store.contains(20));
    EXPECT_TRUE(store.contains(30));
    EXPECT_TRUE(store.contains(40));
    EXPECT_EQ(store.packets()[0].packetId, 20u);
    EXPECT_EQ(store.packets()[0].payload, "keep");
    EXPECT_EQ(store.packets()[1].packetId, 30u);
    EXPECT_EQ(store.packets()[1].payload, "tail");
    EXPECT_EQ(store.packets()[2].packetId, 40u);
    EXPECT_EQ(store.packets()[2].payload, "replacement");

    EXPECT_FALSE(store.observe(30, "tail", false, std::nullopt, false));
    EXPECT_TRUE(store.observe(20, "keep-updated", false, std::nullopt, false));
    ASSERT_EQ(store.size(), 3u);
    EXPECT_EQ(store.packets()[0].payload, "keep-updated");
}

TEST(ConfigurationPacketStoreTest, EraseRemovesMultipleEntriesAndKeepsRemainingIndicesValid) {
    ConfigurationPacketStore store;

    EXPECT_TRUE(store.observe(5, "first", false, std::nullopt, false));
    EXPECT_TRUE(store.observe(10, "dup-1", false, std::nullopt, true));
    EXPECT_TRUE(store.observe(15, "middle", false, std::nullopt, false));
    EXPECT_TRUE(store.observe(10, "dup-2", false, std::nullopt, true));
    EXPECT_TRUE(store.observe(20, "last", false, std::nullopt, false));
    ASSERT_EQ(store.size(), 5u);

    store.erase(999);
    EXPECT_EQ(store.size(), 5u);

    store.erase(10);
    ASSERT_EQ(store.size(), 3u);
    EXPECT_FALSE(store.contains(10));
    EXPECT_TRUE(store.contains(5));
    EXPECT_TRUE(store.contains(15));
    EXPECT_TRUE(store.contains(20));
    EXPECT_EQ(store.packets()[0].packetId, 5u);
    EXPECT_EQ(store.packets()[1].packetId, 15u);
    EXPECT_EQ(store.packets()[2].packetId, 20u);

    EXPECT_FALSE(store.observe(15, "middle", false, std::nullopt, false));
    EXPECT_TRUE(store.observe(20, "last-updated", false, std::nullopt, false));
    EXPECT_TRUE(store.observe(5, "first-updated", false, std::nullopt, false));
    ASSERT_EQ(store.size(), 3u);
    EXPECT_EQ(store.packets()[0].payload, "first-updated");
    EXPECT_EQ(store.packets()[1].payload, "middle");
    EXPECT_EQ(store.packets()[2].payload, "last-updated");
}

TEST(ConfigurationPacketStoreTest, MaxPacketsEvictsOldestEntriesAndKeepsIndexMapConsistent) {
    ConfigurationPacketStore store;

    EXPECT_TRUE(store.observe(1, "p1", false, std::nullopt, false, 3));
    EXPECT_TRUE(store.observe(2, "p2", false, std::nullopt, false, 3));
    EXPECT_TRUE(store.observe(3, "p3", false, std::nullopt, false, 3));
    ASSERT_EQ(store.size(), 3u);

    EXPECT_TRUE(store.observe(4, "p4", false, std::nullopt, false, 3));
    ASSERT_EQ(store.size(), 3u);
    EXPECT_FALSE(store.contains(1));
    EXPECT_TRUE(store.contains(2));
    EXPECT_TRUE(store.contains(3));
    EXPECT_TRUE(store.contains(4));
    EXPECT_EQ(store.packets()[0].packetId, 2u);
    EXPECT_EQ(store.packets()[1].packetId, 3u);
    EXPECT_EQ(store.packets()[2].packetId, 4u);

    EXPECT_FALSE(store.observe(2, "p2", false, std::nullopt, false, 3));
    EXPECT_TRUE(store.observe(3, "p3-updated", false, std::nullopt, false, 3));
    ASSERT_EQ(store.size(), 3u);
    EXPECT_EQ(store.packets()[1].payload, "p3-updated");

    EXPECT_TRUE(store.observe(5, "p5", false, std::nullopt, false, 2));
    ASSERT_EQ(store.size(), 2u);
    EXPECT_FALSE(store.contains(2));
    EXPECT_FALSE(store.contains(3));
    EXPECT_TRUE(store.contains(4));
    EXPECT_TRUE(store.contains(5));
    EXPECT_EQ(store.packets()[0].packetId, 4u);
    EXPECT_EQ(store.packets()[1].packetId, 5u);
    EXPECT_FALSE(store.observe(4, "p4", false, std::nullopt, false, 2));
}

TEST(ConfigurationPacketStoreTest, ProtectedPacketsResistEvictionAndFallbackToIndexZeroWhenAllProtected) {
    // Protected early packets survive eviction while oldest unprotected packet is evicted first.
    {
        ConfigurationPacketStore store;
        EXPECT_TRUE(store.observe(1, "p1", false, std::nullopt, false, 3, true));
        EXPECT_TRUE(store.observe(2, "p2", false, std::nullopt, false, 3, false));
        EXPECT_TRUE(store.observe(3, "p3", false, std::nullopt, false, 3, true));

        EXPECT_TRUE(store.observe(4, "p4", false, std::nullopt, false, 3, false));
        ASSERT_EQ(store.size(), 3u);
        EXPECT_TRUE(store.contains(1));
        EXPECT_FALSE(store.contains(2));
        EXPECT_TRUE(store.contains(3));
        EXPECT_TRUE(store.contains(4));
        EXPECT_EQ(store.packets()[0].packetId, 1u);
        EXPECT_EQ(store.packets()[1].packetId, 3u);
        EXPECT_EQ(store.packets()[2].packetId, 4u);

        // Index map remains consistent after selective eviction.
        EXPECT_FALSE(store.observe(1, "p1", false, std::nullopt, false, 3, false));
        EXPECT_TRUE(store.observe(3, "p3-v2", false, std::nullopt, false, 3, false));
        EXPECT_TRUE(store.observe(4, "p4-v2", false, std::nullopt, false, 3, false));
        ASSERT_EQ(store.size(), 3u);
        EXPECT_EQ(store.packets()[1].payload, "p3-v2");
        EXPECT_EQ(store.packets()[2].payload, "p4-v2");
    }

    // When every entry is protected, eviction falls back to index 0 and keeps index map consistent.
    {
        ConfigurationPacketStore store;
        EXPECT_TRUE(store.observe(10, "a", false, std::nullopt, false, 2, true));
        EXPECT_TRUE(store.observe(20, "b", false, std::nullopt, false, 2, true));
        EXPECT_TRUE(store.observe(30, "c", false, std::nullopt, false, 2, true));

        ASSERT_EQ(store.size(), 2u);
        EXPECT_FALSE(store.contains(10));
        EXPECT_TRUE(store.contains(20));
        EXPECT_TRUE(store.contains(30));
        EXPECT_EQ(store.packets()[0].packetId, 20u);
        EXPECT_EQ(store.packets()[1].packetId, 30u);

        EXPECT_FALSE(store.observe(20, "b", false, std::nullopt, false, 2, true));
        EXPECT_TRUE(store.observe(20, "b-updated", false, std::nullopt, false, 2, true));
        EXPECT_TRUE(store.observe(30, "c-updated", false, std::nullopt, false, 2, true));
        ASSERT_EQ(store.size(), 2u);
        EXPECT_EQ(store.packets()[0].payload, "b-updated");
        EXPECT_EQ(store.packets()[1].payload, "c-updated");
    }
}

} // namespace
} // namespace playback::core::recording
