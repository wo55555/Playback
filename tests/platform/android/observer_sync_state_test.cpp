#include "playback/platform/android/mc/ObserverSyncState.h"
#include "testing/test_framework.h"

#include <limits>

namespace playback::platform::android::mc {
namespace {

constexpr game::CameraPose kPose{
    {-0.001f, 65.62f, -16.25f},
    45.0f,
    15.0f,
    0.0f,
    70.0f,
    true
};
constexpr float kNan = std::numeric_limits<float>::quiet_NaN();
constexpr float kInf = std::numeric_limits<float>::infinity();

TEST(ObserverSyncTracker, FloorsNegativeChunksAndDeduplicatesWithinChunk) {
    ObserverSyncTracker tracker;
    auto                pose  = kPose;
    auto const          first = tracker.planSync(pose, 7, 0);
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(first->sessionId, 7u);
    EXPECT_EQ(first->dimensionId, 0);
    EXPECT_EQ(first->chunkX, -1);
    EXPECT_EQ(first->chunkZ, -2);
    EXPECT_NEAR(first->feet.y, 64.0f, 1e-5f);
    EXPECT_TRUE(first->correctionResetRequired);
    pose.position.y += 0.001f;
    EXPECT_FALSE(tracker.planSync(pose, 7, 0).has_value());
    pose.position.x     = 0.0f;
    auto const boundary = tracker.planSync(pose, 7, 0);
    ASSERT_TRUE(boundary.has_value());
    EXPECT_EQ(boundary->chunkX, 0);
    EXPECT_TRUE(boundary->generation > first->generation);
}

TEST(ObserverSyncTracker, RequiresCorrectionForEachJumpAndDetectsSnapback) {
    ObserverSyncTracker tracker;
    auto const          before = tracker.planSync(kPose, 1, 0);
    ASSERT_TRUE(before.has_value());
    EXPECT_TRUE(tracker.markCorrectionApplied(before->generation));
    auto pose        = kPose;
    pose.position.y += 80.0f;
    auto const jump  = tracker.planSync(pose, 1, 0);
    ASSERT_TRUE(jump.has_value());
    EXPECT_FALSE(tracker.verifyNoSnapback(jump->feet, 0.05f));
    EXPECT_FALSE(tracker.markCorrectionApplied(before->generation));
    EXPECT_TRUE(tracker.markCorrectionApplied(jump->generation));
    auto next  = jump->feet;
    next.z    += 0.01f;
    EXPECT_TRUE(tracker.verifyNoSnapback(next, 0.05f));
    EXPECT_FALSE(tracker.verifyNoSnapback(before->feet, 0.05f));
    EXPECT_FALSE(tracker.verifyNoSnapback(next, kInf));
    next.x = kNan;
    EXPECT_FALSE(tracker.verifyNoSnapback(next, 0.05f));
}

TEST(ObserverSyncTracker, SessionDimensionAndResetCancelPreviousGenerations) {
    ObserverSyncTracker tracker;
    auto const          first     = tracker.planSync(kPose, 1, 0);
    auto const          dimension = tracker.planSync(kPose, 1, 1);
    auto const          session   = tracker.planSync(kPose, 2, 1);
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(dimension.has_value());
    ASSERT_TRUE(session.has_value());
    EXPECT_FALSE(tracker.markCorrectionApplied(first->generation));
    EXPECT_FALSE(tracker.markCorrectionApplied(dimension->generation));
    EXPECT_FALSE(tracker.planSync(kPose, 1, 0).has_value());
    EXPECT_TRUE(tracker.markCorrectionApplied(session->generation));
    tracker.invalidate();
    EXPECT_FALSE(tracker.verifyNoSnapback(session->feet, 0.01f));
    auto const rearmed = tracker.planSync(kPose, 2, 1);
    ASSERT_TRUE(rearmed.has_value());
    EXPECT_FALSE(tracker.markCorrectionApplied(session->generation));
}

TEST(ObserverSyncTracker, InvalidInputDoesNotReplaceCurrentPlan) {
    ObserverSyncTracker tracker;
    auto const          first = tracker.planSync(kPose, 1, 0);
    ASSERT_TRUE(first.has_value());
    EXPECT_FALSE(tracker.planSync(kPose, 0, 1).has_value());
    EXPECT_FALSE(tracker.planSync(kPose, 2, -1).has_value());
    auto pose  = kPose;
    pose.valid = false;
    EXPECT_FALSE(tracker.planSync(pose, 2, 1).has_value());
    pose            = kPose;
    pose.position.x = kNan;
    EXPECT_FALSE(tracker.planSync(pose, 2, 1).has_value());
    pose       = kPose;
    pose.pitch = kInf;
    EXPECT_FALSE(tracker.planSync(pose, 2, 1).has_value());
    pose            = kPose;
    pose.position.z = (std::numeric_limits<float>::max)();
    EXPECT_FALSE(tracker.planSync(pose, 2, 1).has_value());
    EXPECT_TRUE(tracker.isCurrent(first->generation));
}

TEST(RecordingCameraSampler, EmitsOffsetAndFovChangesAndRefreshesAfterReset) {
    RecordingCameraSampler sampler;
    auto                   eye  = kPose.position;
    eye.y                      += 0.25f;
    auto const first            = sampler.sample(eye, 70.0f, kPose);
    ASSERT_TRUE(first.has_value());
    EXPECT_NEAR(first->offsetY, 0.25f, 1e-5f);
    eye.x += 1e-5f;
    EXPECT_FALSE(sampler.sample(eye, 70.0f, kPose).has_value());
    auto const zoom = sampler.sample(eye, 60.0f, kPose);
    ASSERT_TRUE(zoom.has_value());
    EXPECT_EQ(zoom->fov, 60.0f);
    auto pin           = kPose;
    pin.position.z    += 2.0f;
    auto const pinned  = sampler.sample(eye, 60.0f, kPose, &pin);
    ASSERT_TRUE(pinned.has_value());
    EXPECT_NEAR(pinned->offsetZ, -2.0f, 1e-5f);
    EXPECT_FALSE(sampler.sample(eye, 60.0f, kPose, &pin).has_value());
    sampler.resetCache();
    EXPECT_TRUE(sampler.sample(eye, 60.0f, kPose, &pin).has_value());
}

TEST(RecordingCameraSampler, MissingStaleAndNonFiniteSamplesDoNotPoisonCache) {
    RecordingCameraSampler sampler;
    auto                   eye = kPose.position;
    EXPECT_TRUE(sampler.sample(eye, 70.0f, kPose).has_value());
    EXPECT_FALSE(sampler.sample(std::nullopt, 80.0f, kPose).has_value());
    EXPECT_FALSE(sampler.sample(eye, std::nullopt, kPose).has_value());
    EXPECT_FALSE(sampler.sample(eye, kInf, kPose).has_value());
    auto pin       = kPose;
    pin.position.z = kNan;
    EXPECT_FALSE(sampler.sample(eye, 80.0f, kPose, &pin).has_value());
    eye.x += 128.0f;
    EXPECT_FALSE(sampler.sample(eye, 80.0f, kPose).has_value());
    eye.y = kNan;
    EXPECT_FALSE(sampler.sample(eye, 80.0f, kPose).has_value());
    EXPECT_FALSE(sampler.sample(kPose.position, 70.0f, kPose).has_value());
}

} // namespace
} // namespace playback::platform::android::mc
