#include "playback/core/protocol/PlayerSkinService.h"

#include "testing/test_framework.h"

#include <vector>

namespace playback::core::protocol {
namespace {

TEST(PlayerSkinServiceTest, ChecksRgbaBoundsAndExactByteCount) {
    EXPECT_TRUE(isValidSkinRgbaDimensions(1, 1, 4));
    EXPECT_TRUE(isValidSkinRgbaDimensions(64, 64, 16384));
    EXPECT_TRUE(isValidSkinRgbaDimensions(128, 128, 65536));
    EXPECT_TRUE(isValidSkinRgbaDimensions(4096, 4096, 67108864));
    EXPECT_FALSE(isValidSkinRgbaDimensions(0, 64, 0));
    EXPECT_FALSE(isValidSkinRgbaDimensions(64, 0, 0));
    EXPECT_FALSE(isValidSkinRgbaDimensions(4097, 1, 16388));
    EXPECT_FALSE(isValidSkinRgbaDimensions(1, 4097, 16388));
    EXPECT_FALSE(isValidSkinRgbaDimensions(64, 64, 16383));
    EXPECT_FALSE(isValidSkinRgbaDimensions(64, 64, 16385));
    EXPECT_FALSE(isValidSkinRgbaDimensions(0x40000001u, 1, 4));
    EXPECT_FALSE(isValidSkinRgbaDimensions(0xffffffffu, 0xffffffffu, 4));
}

std::vector<std::uint8_t> skinHeader(bool twoStrings) {
    std::vector<std::uint8_t> bytes(16, 0);
    bytes.insert(bytes.end(), {0x80, 0x01});
    bytes.insert(bytes.end(), 128, 's');
    if (!twoStrings) bytes.insert(bytes.end(), {1, 'a'});
    bytes.push_back(0); // Empty resource patch.
    return bytes;
}

TEST(PlayerSkinServiceTest, AcceptsBothWireLayoutsAndRejectsEveryTruncatedPrefix) {
    for (bool twoStrings : {false, true}) {
        auto bytes = skinHeader(twoStrings);
        bytes.insert(bytes.end(), {0, 1, 0, 0, 1, 0, 0, 0, 0x80, 0x08}); // 256 x 1, 1024 bytes.
        bytes.insert(bytes.end(), 1024, 0xff);
        EXPECT_TRUE(hasUsablePlayerSkinWirePayload(bytes, twoStrings));
        EXPECT_FALSE(hasUsablePlayerSkinWirePayload(bytes, !twoStrings));
        for (std::size_t n = 0; n < bytes.size(); ++n) {
            EXPECT_FALSE(hasUsablePlayerSkinWirePayload(std::span(bytes).first(n), twoStrings));
        }
        bytes.push_back(42);
        EXPECT_TRUE(hasUsablePlayerSkinWirePayload(bytes, twoStrings));
    }
}

TEST(PlayerSkinServiceTest, RejectsMalformedLengthsAndImagesInBothLayouts) {
    for (bool twoStrings : {false, true}) {
        auto bytes   = skinHeader(twoStrings);
        bytes.back() = 127;
        EXPECT_FALSE(hasUsablePlayerSkinWirePayload(bytes, twoStrings));
        bytes = skinHeader(twoStrings);
        bytes.insert(bytes.begin() + 16, 5, 0x80);
        EXPECT_FALSE(hasUsablePlayerSkinWirePayload(bytes, twoStrings));
        bytes = skinHeader(twoStrings);
        bytes.insert(bytes.end(), {1, 0, 0, 0, 1, 0, 0, 0});
        auto const count = bytes.size();
        bytes.insert(bytes.end(), {5, 0, 0, 0, 0, 0});
        EXPECT_FALSE(hasUsablePlayerSkinWirePayload(bytes, twoStrings));
        bytes[count] = 4;
        EXPECT_TRUE(hasUsablePlayerSkinWirePayload(bytes, twoStrings));
        bytes.insert(bytes.begin() + count, 5, 0x80);
        EXPECT_FALSE(hasUsablePlayerSkinWirePayload(bytes, twoStrings));
        bytes = skinHeader(twoStrings);
        bytes.insert(bytes.end(), {0, 0, 0, 0, 1, 0, 0, 0, 0});
        EXPECT_FALSE(hasUsablePlayerSkinWirePayload(bytes, twoStrings));
    }
}

TEST(PlayerSkinServiceTest, RejectsResourcePatchLengthOverflowingVarUInt32) {
    auto bytes = skinHeader(true);
    bytes.pop_back(); // Replace the empty patch length with 2^32, which would wrap to zero.
    bytes.insert(bytes.end(), {0x80, 0x80, 0x80, 0x80, 0x10});
    bytes.insert(bytes.end(), {1, 0, 0, 0, 1, 0, 0, 0, 4, 0, 0, 0, 0});
    EXPECT_FALSE(hasUsablePlayerSkinWirePayload(bytes, true));
}

using Cache = ReplaySkinCache<int>;
constexpr PlayerUuid a{3}, b{2}, c{1};

TEST(ReplaySkinCacheTest, IgnoresZeroUuidAndSupportsZeroCapacity) {
    Cache        cache(0);
    Cache::Batch batch;
    PlayerUuid   uuid{};
    EXPECT_TRUE(isZeroPlayerUuid(uuid));
    EXPECT_FALSE(cache.stageAdd(batch, uuid, 1));
    cache.stageRemove(batch, uuid);
    EXPECT_TRUE(batch.empty());
    uuid.back() = 1;
    EXPECT_FALSE(isZeroPlayerUuid(uuid));
    EXPECT_TRUE(cache.stageAdd(batch, uuid, 2));
    cache.commitBatch(std::move(batch));
    EXPECT_EQ(cache.size(), 0u);
    EXPECT_TRUE(batch.empty());
}

TEST(ReplaySkinCacheTest, RejectingMalformedUpdatesPreservesPendingAndCachedFallbacks) {
    Cache        cache;
    Cache::Batch batch;
    EXPECT_EQ(cache.capacity(), 512u);
    EXPECT_EQ(cache.resolveFallback(a, batch), nullptr);
    auto stage = [&](int value, std::size_t bytes) {
        return isValidSkinRgbaDimensions(1, 1, bytes) && cache.stageAdd(batch, a, value);
    };
    ASSERT_TRUE(stage(10, 4));
    cache.commitBatch(std::move(batch));
    EXPECT_FALSE(stage(11, 3));
    ASSERT_NE(cache.find(a), nullptr);
    EXPECT_EQ(cache.resolveFallback(a, batch), cache.find(a));
    ASSERT_TRUE(stage(20, 4));
    EXPECT_FALSE(stage(21, 5));
    ASSERT_NE(cache.resolveFallback(a, batch), nullptr);
    EXPECT_EQ(*cache.resolveFallback(a, batch), 20);
    EXPECT_EQ(*cache.find(a), 10);
    EXPECT_EQ(cache.resolveFallback(b, batch), nullptr);
}

TEST(ReplaySkinCacheTest, ExplicitRemovalMasksCacheUntilReaddedOrCommitted) {
    Cache        cache;
    Cache::Batch batch;
    cache.stageAdd(batch, a, 1);
    cache.commitBatch(std::move(batch));
    cache.stageAdd(batch, a, 2);
    cache.stageRemove(batch, a);
    cache.stageRemove(batch, a);
    EXPECT_FALSE(batch.empty());
    EXPECT_TRUE(batch.stagedAdds().empty());
    EXPECT_EQ(batch.stagedRemovals().size(), 1u);
    EXPECT_TRUE(batch.stagedRemovals().contains(a));
    EXPECT_EQ(cache.resolveFallback(a, batch), nullptr);
    EXPECT_NE(cache.find(a), nullptr);
    cache.stageAdd(batch, a, 3);
    EXPECT_TRUE(batch.stagedRemovals().empty());
    ASSERT_NE(cache.resolveFallback(a, batch), nullptr);
    EXPECT_EQ(*cache.resolveFallback(a, batch), 3);
    cache.commitBatch(std::move(batch));
    ASSERT_NE(cache.find(a), nullptr);
    EXPECT_EQ(*cache.find(a), 3);
    cache.stageRemove(batch, a);
    cache.commitBatch(std::move(batch));
    EXPECT_EQ(cache.find(a), nullptr);
}

TEST(ReplaySkinCacheTest, EvictsByLastPacketUpdateAcrossAndWithinBatches) {
    Cache        cache(2);
    Cache::Batch batch;
    cache.stageAdd(batch, a, 1);
    cache.stageAdd(batch, b, 2);
    cache.stageAdd(batch, a, 3);
    cache.stageAdd(batch, c, 4);
    ASSERT_EQ(batch.stagedAdds().size(), 3u);
    EXPECT_TRUE(batch.stagedAdds().front().first == b);
    EXPECT_TRUE(batch.stagedAdds().back().first == c);
    cache.commitBatch(std::move(batch));
    EXPECT_EQ(cache.size(), 2u);
    EXPECT_EQ(cache.find(b), nullptr);
    ASSERT_NE(cache.find(a), nullptr);
    EXPECT_EQ(*cache.find(a), 3);
    cache.stageAdd(batch, a, 5);
    cache.commitBatch(std::move(batch));
    EXPECT_NE(cache.find(c), nullptr); // A read must not refresh the oldest update.
    cache.stageAdd(batch, b, 6);
    cache.commitBatch(std::move(batch));
    EXPECT_EQ(cache.find(c), nullptr);
    EXPECT_NE(cache.find(b), nullptr);
    ASSERT_NE(cache.find(a), nullptr);
    EXPECT_EQ(*cache.find(a), 5);
    cache.clear();
    EXPECT_EQ(cache.size(), 0u);
    EXPECT_EQ(cache.find(a), nullptr);
    EXPECT_EQ(cache.capacity(), 2u);
}

TEST(ReplaySkinCacheTest, TransfersNonMovableOwnersWithoutCopying) {
    struct Owner {
        explicit Owner(int id) : value(id) {}
        Owner(Owner const&) = delete;
        int value;
    };
    ReplaySkinCache<Owner>        cache;
    ReplaySkinCache<Owner>::Batch batch;
    ASSERT_TRUE(cache.stageEmplace(batch, a, 7));
    auto const* staged = batch.findAdded(a);
    ASSERT_NE(staged, nullptr);
    cache.commitBatch(std::move(batch));
    ASSERT_EQ(cache.find(a), staged);
    EXPECT_EQ(cache.find(a)->value, 7);
}

} // namespace
} // namespace playback::core::protocol
