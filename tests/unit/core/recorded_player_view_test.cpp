#include "playback/core/keyframe/RecordedPlayerView.h"

#include <cmath>
#include <limits>

#include "testing/test_framework.h"

namespace playback::core::keyframe {
namespace {

replay::EntityRenderPose poseAt(float x, float y, float z, float yaw, float pitch) {
    return {
        replay::EntityRenderPosition{x, y, z},
        pitch,
        yaw,
        0.0f,
        0.0f
    };
}

TEST(RecordedPlayerViewTest, FinitePosePasses) {
    auto const view = recordedPlayerViewFromSubject(poseAt(1.5f, 64.0f, -3.0f, 90.0f, -12.0f), 60.0f);
    ASSERT_TRUE(view.has_value());
    EXPECT_FLOAT_EQ(view->x, 1.5f);
    EXPECT_FLOAT_EQ(view->y, 64.0f);
    EXPECT_FLOAT_EQ(view->z, -3.0f);
    EXPECT_FLOAT_EQ(view->yaw, 90.0f);
    EXPECT_FLOAT_EQ(view->pitch, -12.0f);
    EXPECT_FLOAT_EQ(view->roll, 0.0f);
    EXPECT_FLOAT_EQ(view->fov, 60.0f);
}

TEST(RecordedPlayerViewTest, NonFinitePoseRejected) {
    float const nan = std::numeric_limits<float>::quiet_NaN();
    float const inf = std::numeric_limits<float>::infinity();
    EXPECT_FALSE(recordedPlayerViewFromSubject(poseAt(nan, 1.0f, 1.0f, 0.0f, 0.0f), 70.0f).has_value());
    EXPECT_FALSE(recordedPlayerViewFromSubject(poseAt(1.0f, inf, 1.0f, 0.0f, 0.0f), 70.0f).has_value());
    EXPECT_FALSE(recordedPlayerViewFromSubject(poseAt(1.0f, 1.0f, -inf, 0.0f, 0.0f), 70.0f).has_value());
    EXPECT_FALSE(recordedPlayerViewFromSubject(poseAt(1.0f, 1.0f, 1.0f, nan, 0.0f), 70.0f).has_value());
    EXPECT_FALSE(recordedPlayerViewFromSubject(poseAt(1.0f, 1.0f, 1.0f, 0.0f, inf), 70.0f).has_value());
}

TEST(RecordedPlayerViewTest, ZeroPositionRejected) {
    EXPECT_FALSE(recordedPlayerViewFromSubject(poseAt(0.0f, 0.0f, 0.0f, 45.0f, 10.0f), 70.0f).has_value());
    EXPECT_TRUE(recordedPlayerViewFromSubject(poseAt(0.0f, 0.0f, 1.0f, 0.0f, 0.0f), 70.0f).has_value());
}

TEST(RecordedPlayerViewTest, FovClampsToDefault) {
    auto const pose = poseAt(1.0f, 2.0f, 3.0f, 0.0f, 0.0f);
    EXPECT_FLOAT_EQ(recordedPlayerViewFromSubject(pose, 1.0f)->fov, 70.0f);
    EXPECT_FLOAT_EQ(recordedPlayerViewFromSubject(pose, 179.0f)->fov, 70.0f);
    EXPECT_FLOAT_EQ(recordedPlayerViewFromSubject(pose, std::nextafter(1.0f, 2.0f))->fov, std::nextafter(1.0f, 2.0f));
    EXPECT_FLOAT_EQ(
        recordedPlayerViewFromSubject(pose, std::nextafter(179.0f, 0.0f))->fov,
        std::nextafter(179.0f, 0.0f)
    );
}

TEST(RecordedPlayerViewTest, MissingFovDefaults) {
    auto const view = recordedPlayerViewFromSubject(poseAt(1.0f, 2.0f, 3.0f, 10.0f, 20.0f), std::nullopt);
    ASSERT_TRUE(view.has_value());
    EXPECT_FLOAT_EQ(view->fov, 70.0f);
}

TEST(RecordedPlayerViewTest, MissingPoseReturnsEmpty) {
    EXPECT_FALSE(recordedPlayerViewFromSubject(std::nullopt, 60.0f).has_value());
    EXPECT_FALSE(recordedPlayerViewFromSubject(std::nullopt, std::nullopt).has_value());
}

} // namespace
} // namespace playback::core::keyframe
