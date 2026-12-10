#include "playback/platform/android/runtime/LocalDimensionReadLatch.h"

#include "testing/test_framework.h"

namespace playback::platform::android {
namespace {

TEST(LocalDimensionReadLatchTest, StartsUnread) {
    LocalDimensionReadLatch latch;
    EXPECT_FALSE(latch.hasObserved());
}

TEST(LocalDimensionReadLatchTest, UnknownIdDoesNotLatch) {
    LocalDimensionReadLatch latch;
    latch.observe(-1);
    EXPECT_FALSE(latch.hasObserved());
}

TEST(LocalDimensionReadLatchTest, LatchesOnFirstReadableId) {
    LocalDimensionReadLatch latch;
    latch.observe(0);
    EXPECT_TRUE(latch.hasObserved());
    latch.observe(-1);
    EXPECT_TRUE(latch.hasObserved());
    latch.observe(2);
    EXPECT_TRUE(latch.hasObserved());
}

TEST(LocalDimensionReadLatchTest, ResetClearsTheLatch) {
    LocalDimensionReadLatch latch;
    latch.observe(1);
    EXPECT_TRUE(latch.hasObserved());
    latch.reset();
    EXPECT_FALSE(latch.hasObserved());
    latch.observe(-1);
    EXPECT_FALSE(latch.hasObserved());
}

} // namespace
} // namespace playback::platform::android
