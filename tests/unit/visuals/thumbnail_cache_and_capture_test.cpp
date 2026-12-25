#include "playback/visuals/CaptureArbitrator.h"
#include "playback/visuals/ThumbnailCacheIndex.h"

#include "testing/test_framework.h"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

struct CacheEntry {
    uint64_t bytes{0};
    uint64_t lastUsedFrame{0};
    bool     evictable{true};
};

} // namespace

TEST(ThumbnailCacheAndCaptureTest, ThumbnailStampDiffDetectsUnchangedDeletedAndRewritten) {
    playback::visuals::ThumbnailStampMap const before{
        {"alpha", {100, 512} },
        {"beta",  {200, 1024}},
    };

    playback::visuals::ThumbnailStampMap const unchanged = before;
    EXPECT_TRUE(playback::visuals::isThumbnailStampUnchanged(before, unchanged, "alpha"));
    EXPECT_FALSE(playback::visuals::isThumbnailStampUnchanged(before, unchanged, "missing"));
    EXPECT_FALSE(playback::visuals::hasRewrittenThumbnailStamp(before, unchanged));

    playback::visuals::ThumbnailStampMap const deletedAndAdded{
        {"alpha", {100, 512} },
        {"gamma", {300, 2048}},
    };
    EXPECT_TRUE(playback::visuals::isThumbnailStampUnchanged(before, deletedAndAdded, "alpha"));
    EXPECT_FALSE(playback::visuals::isThumbnailStampUnchanged(before, deletedAndAdded, "beta"));
    EXPECT_FALSE(playback::visuals::isThumbnailStampUnchanged(before, deletedAndAdded, "gamma"));
    EXPECT_FALSE(playback::visuals::hasRewrittenThumbnailStamp(before, deletedAndAdded));

    playback::visuals::ThumbnailStampMap const modifiedTimestamp{
        {"alpha", {101, 512} },
        {"beta",  {200, 1024}},
    };
    EXPECT_FALSE(playback::visuals::isThumbnailStampUnchanged(before, modifiedTimestamp, "alpha"));
    EXPECT_TRUE(playback::visuals::hasRewrittenThumbnailStamp(before, modifiedTimestamp));

    playback::visuals::ThumbnailStampMap const modifiedSize{
        {"alpha", {100, 512} },
        {"beta",  {200, 2048}},
    };
    EXPECT_FALSE(playback::visuals::isThumbnailStampUnchanged(before, modifiedSize, "beta"));
    EXPECT_TRUE(playback::visuals::hasRewrittenThumbnailStamp(before, modifiedSize));
}

TEST(ThumbnailCacheAndCaptureTest, FrameBudgetCapsUploadsPerFrameAndResetsOnBeginFrame) {
    playback::visuals::ThumbnailFrameBudget budget;
    EXPECT_EQ(budget.currentFrame, 0u);
    EXPECT_EQ(budget.uploadsThisFrame, 0u);

    budget.beginFrame();
    EXPECT_EQ(budget.currentFrame, 1u);
    EXPECT_EQ(budget.uploadsThisFrame, 0u);

    EXPECT_TRUE(budget.canUpload());
    budget.recordUpload();
    EXPECT_EQ(budget.uploadsThisFrame, 1u);

    EXPECT_TRUE(budget.canUpload());
    budget.recordUpload();
    EXPECT_EQ(budget.uploadsThisFrame, 2u);

    EXPECT_FALSE(budget.canUpload());

    budget.beginFrame();
    EXPECT_EQ(budget.currentFrame, 2u);
    EXPECT_EQ(budget.uploadsThisFrame, 0u);
    EXPECT_TRUE(budget.canUpload());
}

TEST(ThumbnailCacheAndCaptureTest, MakeRoomEvictsOldestEvictableAndRespectsMinAgeAndBudget) {
    auto const getBytes         = [](CacheEntry const& entry) noexcept { return entry.bytes; };
    auto const getLastUsedFrame = [](CacheEntry const& entry) noexcept { return entry.lastUsedFrame; };
    auto const isEvictable      = [](CacheEntry const& entry) noexcept { return entry.evictable; };

    {
        std::unordered_map<std::string, CacheEntry> cache{
            {"pinned",   {100, 1, false}},
            {"oldA",     {100, 3, true} },
            {"oldB",     {100, 6, true} },
            {"tooYoung", {100, 8, true} },
        };
        std::vector<std::string>                      evicted;
        playback::visuals::ThumbnailCacheLimits const limits{
            .maxTextures  = 3,
            .maxBytes     = 1000,
            .minAgeFrames = 2,
        };

        EXPECT_FALSE(
            playback::visuals::
                makeThumbnailCacheRoom(cache, 1001, 10, limits, getBytes, getLastUsedFrame, isEvictable, [&](auto it) {
                    evicted.push_back(it->first);
                    cache.erase(it);
                })
        );
        EXPECT_TRUE(evicted.empty());
        EXPECT_EQ(cache.size(), 4u);

        EXPECT_TRUE(
            playback::visuals::
                makeThumbnailCacheRoom(cache, 50, 10, limits, getBytes, getLastUsedFrame, isEvictable, [&](auto it) {
                    evicted.push_back(it->first);
                    cache.erase(it);
                })
        );
        ASSERT_EQ(evicted.size(), 2u);
        EXPECT_EQ(evicted[0], "oldA");
        EXPECT_EQ(evicted[1], "oldB");
        EXPECT_TRUE(cache.contains("pinned"));
        EXPECT_TRUE(cache.contains("tooYoung"));
        EXPECT_EQ(cache.size(), 2u);
    }

    {
        std::unordered_map<std::string, CacheEntry> cache{
            {"mid",   {150, 10, true}},
            {"old",   {200, 5, true} },
            {"newer", {150, 12, true}},
            {"fresh", {100, 18, true}},
        };
        std::vector<std::string>                      evicted;
        playback::visuals::ThumbnailCacheLimits const limits{
            .maxTextures  = 10,
            .maxBytes     = 500,
            .minAgeFrames = 2,
        };

        EXPECT_TRUE(
            playback::visuals::
                makeThumbnailCacheRoom(cache, 200, 20, limits, getBytes, getLastUsedFrame, isEvictable, [&](auto it) {
                    evicted.push_back(it->first);
                    cache.erase(it);
                })
        );
        ASSERT_EQ(evicted.size(), 2u);
        EXPECT_EQ(evicted[0], "old");
        EXPECT_EQ(evicted[1], "mid");
        EXPECT_TRUE(cache.contains("newer"));
        EXPECT_TRUE(cache.contains("fresh"));
        EXPECT_EQ(cache.size(), 2u);
    }

    {
        std::unordered_map<std::string, CacheEntry> cache{
            {"pinned", {300, 1, false}},
            {"young",  {200, 18, true}},
        };
        std::vector<std::string>                      evicted;
        playback::visuals::ThumbnailCacheLimits const limits{
            .maxTextures  = 10,
            .maxBytes     = 500,
            .minAgeFrames = 2,
        };

        EXPECT_FALSE(
            playback::visuals::
                makeThumbnailCacheRoom(cache, 100, 20, limits, getBytes, getLastUsedFrame, isEvictable, [&](auto it) {
                    evicted.push_back(it->first);
                    cache.erase(it);
                })
        );
        EXPECT_TRUE(evicted.empty());
        EXPECT_EQ(cache.size(), 2u);
    }
}

TEST(ThumbnailCacheAndCaptureTest, CaptureArbitratorBlocksThumbnailWhileExportActive) {
    playback::visuals::CaptureArbitrator arbitrator;
    EXPECT_FALSE(arbitrator.isExportActive());
    EXPECT_TRUE(arbitrator.canStartThumbnail());
    EXPECT_TRUE(arbitrator.canServiceThumbnail());
    EXPECT_TRUE(arbitrator.canSaveThumbnail());

    arbitrator.setExportActive(true);
    EXPECT_TRUE(arbitrator.isExportActive());
    EXPECT_FALSE(arbitrator.canStartThumbnail());
    EXPECT_FALSE(arbitrator.canServiceThumbnail());
    EXPECT_FALSE(arbitrator.canSaveThumbnail());

    arbitrator.setExportActive(false);
    EXPECT_FALSE(arbitrator.isExportActive());
    EXPECT_TRUE(arbitrator.canStartThumbnail());
    EXPECT_TRUE(arbitrator.canServiceThumbnail());
    EXPECT_TRUE(arbitrator.canSaveThumbnail());
}
