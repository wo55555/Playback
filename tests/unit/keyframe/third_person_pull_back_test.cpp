#include "playback/keyframe/ThirdPersonPullBack.h"

#include <cmath>
#include <optional>

#include "testing/test_framework.h"

namespace playback::keyframe {
namespace {

constexpr float kDegToRad = 0.017453292519943295f;

CameraRenderState eyeAt(float yaw, float pitch) { return CameraRenderState{0.0f, 1.5f, 0.0f, yaw, pitch, 7.0f, 60.0f}; }

struct ClipProbe {
    std::optional<ThirdPersonClipHit> hit;
    CameraRenderState                 seenEye{};
    CameraRenderState                 seenTarget{};
    int                               calls{0};
};

std::optional<ThirdPersonClipHit>
recordClip(CameraRenderState const& eye, CameraRenderState const& target, void* user) {
    auto* probe        = static_cast<ClipProbe*>(user);
    probe->seenEye     = eye;
    probe->seenTarget  = target;
    probe->calls      += 1;
    return probe->hit;
}

TEST(ThirdPersonPullBackTest, NoClipSitsFullDistanceBehindView) {
    auto const eye  = eyeAt(0.0f, 0.0f);
    auto const pose = thirdPersonFollowPose(eye, nullptr);

    EXPECT_NEAR(pose.x, 0.0f, 1e-5f);
    EXPECT_NEAR(pose.y, 1.5f, 1e-5f);
    EXPECT_NEAR(pose.z, -4.0f, 1e-5f);
    EXPECT_FLOAT_EQ(pose.yaw, eye.yaw);
    EXPECT_FLOAT_EQ(pose.pitch, eye.pitch);
    EXPECT_FLOAT_EQ(pose.roll, eye.roll);
    EXPECT_FLOAT_EQ(pose.fov, eye.fov);
}

TEST(ThirdPersonPullBackTest, YawAndPitchPointOppositeTheViewDirection) {
    auto const eye  = eyeAt(90.0f, 30.0f);
    auto const pose = thirdPersonFollowPose(eye, nullptr, nullptr, 4.0f, 0.2f);

    float const yaw   = eye.yaw * kDegToRad;
    float const pitch = eye.pitch * kDegToRad;
    float const backX = std::sin(yaw) * std::cos(pitch);
    float const backY = std::sin(pitch);
    float const backZ = -std::cos(yaw) * std::cos(pitch);
    EXPECT_NEAR(pose.x, eye.x + backX * 4.0f, 1e-5f);
    EXPECT_NEAR(pose.y, eye.y + backY * 4.0f, 1e-5f);
    EXPECT_NEAR(pose.z, eye.z + backZ * 4.0f, 1e-5f);
    EXPECT_NEAR(pose.x, eye.x + std::cos(pitch) * 4.0f, 1e-4f);
    EXPECT_NEAR(pose.z, eye.z, 1e-4f);
}

TEST(ThirdPersonPullBackTest, HitStopsShortOfTheBlockByTheWallMargin) {
    auto const eye = eyeAt(0.0f, 0.0f);
    ClipProbe  probe;
    probe.hit = ThirdPersonClipHit{0.0f, 1.5f, -2.0f};

    auto const pose = thirdPersonFollowPose(eye, recordClip, &probe);

    EXPECT_EQ(probe.calls, 1);
    EXPECT_FLOAT_EQ(probe.seenEye.x, eye.x);
    EXPECT_NEAR(probe.seenTarget.z, -4.0f, 1e-5f);
    EXPECT_NEAR(pose.x, 0.0f, 1e-5f);
    EXPECT_NEAR(pose.y, 1.5f, 1e-5f);
    EXPECT_NEAR(pose.z, -1.8f, 1e-5f);
    EXPECT_FLOAT_EQ(pose.fov, 60.0f);
}

TEST(ThirdPersonPullBackTest, HitBeyondTheSegmentClampsToTheRequestedDistance) {
    auto const eye = eyeAt(180.0f, 0.0f);
    ClipProbe  probe;
    probe.hit = ThirdPersonClipHit{0.0f, 1.5f, 12.0f};

    auto const pose = thirdPersonFollowPose(eye, recordClip, &probe, 3.0f, 0.2f);

    EXPECT_NEAR(probe.seenTarget.z, 3.0f, 1e-5f);
    EXPECT_NEAR(pose.z, 3.0f, 1e-5f);
    EXPECT_NEAR(pose.x, 0.0f, 1e-5f);
}

TEST(ThirdPersonPullBackTest, HitInsideTheMarginClampsToTheEye) {
    auto const eye = eyeAt(0.0f, -90.0f);
    ClipProbe  probe;
    probe.hit = ThirdPersonClipHit{0.0f, 1.4f, 0.0f};

    auto const pose = thirdPersonFollowPose(eye, recordClip, &probe, 4.0f, 0.2f);

    EXPECT_NEAR(pose.x, eye.x, 1e-5f);
    EXPECT_NEAR(pose.y, eye.y, 1e-5f);
    EXPECT_NEAR(pose.z, eye.z, 1e-5f);
    EXPECT_NEAR(probe.seenTarget.y, eye.y - 4.0f, 1e-4f);
}

TEST(ThirdPersonPullBackTest, MissKeepsTheFullPullBack) {
    auto const eye = eyeAt(0.0f, 0.0f);
    ClipProbe  probe;

    auto const pose = thirdPersonFollowPose(eye, recordClip, &probe, 2.5f, 0.5f);

    EXPECT_EQ(probe.calls, 1);
    EXPECT_FALSE(probe.hit.has_value());
    EXPECT_NEAR(pose.z, -2.5f, 1e-5f);
    EXPECT_FLOAT_EQ(pose.roll, eye.roll);
}

} // namespace
} // namespace playback::keyframe
