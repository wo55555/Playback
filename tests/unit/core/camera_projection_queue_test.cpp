#include "playback/core/camera/CameraProjectionQueue.h"

#include <glm/ext/matrix_clip_space.hpp>
#include <glm/vec4.hpp>

#include <cmath>
#include <limits>

#include "testing/test_framework.h"

namespace playback::core::camera {
namespace {

TEST(CameraProjectionQueueTest, EmptyQueueReturnsNullopt) {
    CameraProjectionQueue<int> queue;
    EXPECT_FALSE(queue.current().has_value());

    queue.consumeSubmitted();
    EXPECT_FALSE(queue.current().has_value());
}

TEST(CameraProjectionQueueTest, PublishVisibleBeforeSubmitAndClearLatest) {
    CameraProjectionQueue<int> queue;
    queue.publish(42);
    ASSERT_TRUE(queue.current().has_value());
    EXPECT_EQ(*queue.current(), 42);

    queue.clearLatest();
    EXPECT_FALSE(queue.current().has_value());
}

TEST(CameraProjectionQueueTest, FifoOrderAcrossMultipleFrames) {
    CameraProjectionQueue<int> queue;

    queue.publish(1);
    queue.enqueueFrame();
    queue.publish(2);
    queue.enqueueFrame();
    queue.publish(3);
    queue.enqueueFrame();

    // Before any submit, current() falls back to latest published value.
    ASSERT_TRUE(queue.current().has_value());
    EXPECT_EQ(*queue.current(), 3);

    queue.consumeSubmitted();
    ASSERT_TRUE(queue.current().has_value());
    EXPECT_EQ(*queue.current(), 1);

    queue.consumeSubmitted();
    ASSERT_TRUE(queue.current().has_value());
    EXPECT_EQ(*queue.current(), 2);

    queue.consumeSubmitted();
    ASSERT_TRUE(queue.current().has_value());
    EXPECT_EQ(*queue.current(), 3);

    // Extra consume on empty ring keeps the last submitted value.
    queue.consumeSubmitted();
    ASSERT_TRUE(queue.current().has_value());
    EXPECT_EQ(*queue.current(), 3);
}

TEST(CameraProjectionQueueTest, OverflowSkipsOverwrittenSlotsToOldestLiveEntry) {
    CameraProjectionQueue<int, 4> queue;

    for (int value = 1; value <= 6; ++value) {
        queue.publish(value);
        queue.enqueueFrame();
    }

    // Slots 1 and 2 were overwritten; oldest live entry is 3, followed by 4, 5, 6.
    for (int expected = 3; expected <= 6; ++expected) {
        queue.consumeSubmitted();
        ASSERT_TRUE(queue.current().has_value());
        EXPECT_EQ(*queue.current(), expected);
    }
}

TEST(CameraProjectionQueueTest, EmptySlotPreservesPriorSubmitted) {
    CameraProjectionQueue<int> queue;

    queue.publish(10);
    queue.enqueueFrame();
    queue.consumeSubmitted();
    ASSERT_TRUE(queue.current().has_value());
    EXPECT_EQ(*queue.current(), 10);

    queue.clearLatest();
    queue.enqueueFrame();
    queue.consumeSubmitted();
    ASSERT_TRUE(queue.current().has_value());
    EXPECT_EQ(*queue.current(), 10);

    queue.publish(20);
    queue.enqueueFrame();
    queue.consumeSubmitted();
    ASSERT_TRUE(queue.current().has_value());
    EXPECT_EQ(*queue.current(), 20);
}

TEST(CameraProjectionQueueTest, EmptySceneDoesNotConsumeTheNextScenesProjection) {
    CameraProjectionQueue<int> queue;
    queue.publish(10);
    queue.enqueueFrame();
    queue.consumeSubmitted();
    queue.clearLatest();
    queue.enqueueFrame();
    queue.clearLatest();
    queue.publish(19);
    queue.publish(20);
    queue.enqueueFrame();
    queue.consumeSubmitted();
    EXPECT_EQ(queue.current().value_or(-1), 10);
    queue.consumeSubmitted();
    EXPECT_EQ(queue.current().value_or(-1), 20);
}

TEST(CameraProjectionQueueTest, UpdateLatestMutatesWhenPresentAndNoOpsWhenEmpty) {
    CameraProjectionQueue<int> queue;
    bool                       invoked = false;
    queue.updateLatest([&](int& value) {
        invoked  = true;
        value   += 5;
    });
    EXPECT_FALSE(invoked);

    queue.publish(7);
    queue.updateLatest([&](int& value) {
        invoked  = true;
        value   += 5;
    });
    EXPECT_TRUE(invoked);
    ASSERT_TRUE(queue.current().has_value());
    EXPECT_EQ(*queue.current(), 12);
}

TEST(CameraProjectionQueueTest, ResetClearsLatestSubmittedAndQueuedSlots) {
    CameraProjectionQueue<int> queue;
    queue.publish(100);
    queue.enqueueFrame();
    queue.consumeSubmitted();
    queue.publish(200);
    queue.enqueueFrame();

    queue.reset();
    EXPECT_FALSE(queue.current().has_value());

    queue.consumeSubmitted();
    EXPECT_FALSE(queue.current().has_value());
}

TEST(CameraProjectionQueueTest, IsPerspectiveProjectionValidatesPerspectiveAndRejectsInvalid) {
    auto const perspective = glm::perspective(70.0f * kRadiansPerDegree, 16.0f / 9.0f, 0.05f, 1000.0f);
    EXPECT_TRUE(isPerspectiveProjection(perspective));

    auto const ortho = glm::ortho(-10.0f, 10.0f, -10.0f, 10.0f, 0.1f, 100.0f);
    EXPECT_FALSE(isPerspectiveProjection(ortho));
    EXPECT_FALSE(isPerspectiveProjection(glm::mat4x4{1.0f}));

    auto withNan  = perspective;
    withNan[0][0] = std::numeric_limits<float>::quiet_NaN();
    EXPECT_FALSE(isPerspectiveProjection(withNan));
}

TEST(CameraProjectionQueueTest, NearPlaneOfProjectionHandlesStandardReverseZInfiniteFarAndFallback) {
    float constexpr kFallback = 0.05f;

    auto const standard = glm::perspective(70.0f * kRadiansPerDegree, 16.0f / 9.0f, 0.125f, 2048.0f);
    EXPECT_NEAR(nearPlaneOfProjection(standard, kFallback), 0.125f, 1.0e-4f);

    // Reverse-Z (c = 0, s = +1, d = zNear) and (c = 1, s = -1, d = zNear).
    glm::mat4x4 reverseZZeroC{0.0f};
    reverseZZeroC[2][2] = 0.0f;
    reverseZZeroC[2][3] = 1.0f;
    reverseZZeroC[3][2] = 0.25f;
    EXPECT_NEAR(nearPlaneOfProjection(reverseZZeroC, kFallback), 0.25f, 1.0e-5f);

    glm::mat4x4 reverseZCancelDenom{0.0f};
    reverseZCancelDenom[2][2] = 1.0f;
    reverseZCancelDenom[2][3] = -1.0f;
    reverseZCancelDenom[3][2] = 0.3f;
    EXPECT_NEAR(nearPlaneOfProjection(reverseZCancelDenom, kFallback), 0.3f, 1.0e-5f);

    // Infinite-far standard-Z (c = -1, s = -1, d = -2 * zNear).
    glm::mat4x4 infiniteFar{0.0f};
    infiniteFar[2][2] = -1.0f;
    infiniteFar[2][3] = -1.0f;
    infiniteFar[3][2] = -0.4f;
    EXPECT_NEAR(nearPlaneOfProjection(infiniteFar, kFallback), 0.2f, 1.0e-5f);

    // Non-perspective, NaN, and out-of-range near planes fall back cleanly.
    EXPECT_FLOAT_EQ(nearPlaneOfProjection(glm::mat4x4{1.0f}, kFallback), kFallback);

    auto nanProj  = standard;
    nanProj[3][2] = std::numeric_limits<float>::quiet_NaN();
    EXPECT_FLOAT_EQ(nearPlaneOfProjection(nanProj, kFallback), kFallback);

    auto tooLargeNear = glm::perspective(70.0f * kRadiansPerDegree, 16.0f / 9.0f, 20.0f, 2048.0f);
    EXPECT_FLOAT_EQ(nearPlaneOfProjection(tooLargeNear, kFallback), kFallback);

    auto tooSmallNear = glm::perspective(70.0f * kRadiansPerDegree, 16.0f / 9.0f, 1.0e-5f, 2048.0f);
    EXPECT_FLOAT_EQ(nearPlaneOfProjection(tooSmallNear, kFallback), kFallback);
}

TEST(CameraProjectionQueueTest, BuildViewProjectionValidatesMatricesAndComputesNearClipW) {
    auto const view       = glm::mat4x4{1.0f};
    auto const projection = glm::perspective(70.0f * kRadiansPerDegree, 16.0f / 9.0f, 0.1f, 512.0f);

    auto const built = buildViewProjection(view, projection, 0.05f);
    ASSERT_TRUE(built.has_value());
    EXPECT_NEAR(built->nearClipW, 0.1f, 1.0e-4f);
    EXPECT_TRUE(isFiniteMat4(built->viewProjection));

    auto const ortho = glm::ortho(-1.0f, 1.0f, -1.0f, 1.0f, 0.1f, 10.0f);
    EXPECT_FALSE(buildViewProjection(view, ortho).has_value());

    auto nanView  = view;
    nanView[3][1] = std::numeric_limits<float>::quiet_NaN();
    EXPECT_FALSE(buildViewProjection(nanView, projection).has_value());
}

TEST(CameraProjectionQueueTest, SynthesizeViewProjectionProjectsForwardPointAndRejectsInvalidInputs) {
    keyframe::CameraRenderState const state{10.0f, 64.0f, -5.0f, 0.0f, 0.0f, 0.0f, 70.0f};
    auto const                        vp = synthesizeViewProjection(state, 16.0f / 9.0f, 0.05f, 4096.0f);
    ASSERT_TRUE(vp.has_value());
    EXPECT_NEAR(vp->nearClipW, 0.05f, 1.0e-4f);

    // At yaw=0, pitch=0, Bedrock forward is +Z.
    glm::dvec4 const forwardWorld{10.0, 64.0, 5.0, 1.0};
    glm::dvec4 const forwardClip = vp->viewProjection * forwardWorld;
    EXPECT_GT(forwardClip.w, static_cast<double>(vp->nearClipW));
    EXPECT_NEAR(forwardClip.x / forwardClip.w, 0.0, 1.0e-5);
    EXPECT_NEAR(forwardClip.y / forwardClip.w, 0.0, 1.0e-5);
    EXPECT_GT(forwardClip.z / forwardClip.w, -1.0);
    EXPECT_LT(forwardClip.z / forwardClip.w, 1.0);

    glm::dvec4 const behindWorld{10.0, 64.0, -15.0, 1.0};
    glm::dvec4 const behindClip = vp->viewProjection * behindWorld;
    EXPECT_LT(behindClip.w, 0.0);

    EXPECT_FALSE(synthesizeViewProjection(state, 0.0f).has_value());
    EXPECT_FALSE(synthesizeViewProjection(state, std::numeric_limits<float>::quiet_NaN()).has_value());
    EXPECT_FALSE(synthesizeViewProjection(state, 16.0f / 9.0f, 0.0f, 4096.0f).has_value());
    EXPECT_FALSE(synthesizeViewProjection(state, 16.0f / 9.0f, 10.0f, 5.0f).has_value());

    auto badState = state;
    badState.x    = std::numeric_limits<float>::quiet_NaN();
    EXPECT_FALSE(synthesizeViewProjection(badState, 16.0f / 9.0f).has_value());
}

} // namespace
} // namespace playback::core::camera
