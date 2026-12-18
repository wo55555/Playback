#include "playback/game/View.h"

#include "fakes/FakeGame.h"
#include "testing/test_framework.h"

namespace playback::game {
namespace {

TEST(ViewBoundaryTest, CameraOperationsRequireCurrentGuardAndKeepLivePoseSeparate) {
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    const auto stale = fake::advanceWorldGuard(ctx, 1);
    const auto guard = fake::advanceWorldGuard(ctx, 1);
    CameraPose pose;
    pose.valid = true;
    pose.yaw   = 25.0f;
    fake::setLiveCameraPose(ctx, pose);
    pose.yaw  = 90.0f;
    pose.roll = 5.0f;
    ASSERT_TRUE(isOk(view::setCameraOverride(ctx, guard, pose)));
    pose.yaw = 180.0f;
    EXPECT_EQ(std::get<Error>(view::setCameraOverride(ctx, stale, pose)).code, ErrorCode::StaleSession);
    EXPECT_EQ(std::get<Error>(view::clearCameraOverride(ctx, stale)).code, ErrorCode::StaleSession);
    EXPECT_EQ(std::get<Error>(view::liveCameraPose(ctx, stale)).code, ErrorCode::StaleSession);
    EXPECT_EQ(std::get<Error>(view::resetMovementCorrection(ctx, stale)).code, ErrorCode::StaleSession);
    const auto active = fake::activeCameraOverride(ctx);
    ASSERT_TRUE(active.has_value());
    EXPECT_FLOAT_EQ(active->yaw, 90.0f);
    EXPECT_FLOAT_EQ(active->roll, 5.0f);
    EXPECT_FLOAT_EQ(std::get<CameraPose>(view::liveCameraPose(ctx, guard)).yaw, 25.0f);
    EXPECT_TRUE(isOk(view::resetMovementCorrection(ctx, guard)));
    EXPECT_TRUE(isOk(view::clearCameraOverride(ctx, guard)));
    EXPECT_FALSE(fake::activeCameraOverride(ctx).has_value());
}

TEST(ViewBoundaryTest, RecordingCameraUsesLiveRotationAndOffsetsRelativeToPinnedPose) {
    fake::ScopedFakeContext ctx;
    fake::RecordingInputs   inputs;
    inputs.localViewSampleRate = 90;
    fake::setRecordingInputs(ctx, inputs);
    EXPECT_EQ(view::localViewSampleRate(ctx), 0);
    fake::setAllCapabilitiesAvailable(ctx, true);
    EXPECT_EQ(view::localViewSampleRate(ctx), 90);
    const auto guard = fake::advanceWorldGuard(ctx, 1);
    CameraPose live;
    live.valid    = true;
    live.position = {10, 72, -3};
    live.yaw      = 45.0f;
    live.pitch    = -15.0f;
    live.fov      = 82.0f;
    fake::setLiveCameraPose(ctx, live);
    const auto rotation = std::get<ViewRotation>(view::readLocalViewRotation(ctx, guard));
    EXPECT_TRUE(rotation.valid);
    EXPECT_FLOAT_EQ(rotation.pitch, live.pitch);
    EXPECT_FLOAT_EQ(rotation.yaw, live.yaw);
    auto capture = [&](const CameraPose* anchor) {
        return std::get<0>(view::captureRecordingCameraSample(ctx, guard, anchor));
    };
    const auto sample = capture(nullptr);
    ASSERT_TRUE(sample.has_value());
    EXPECT_TRUE(sample->hasView);
    EXPECT_FLOAT_EQ(sample->offsetX, 0.0f);
    EXPECT_FLOAT_EQ(sample->offsetY, 0.0f);
    EXPECT_FLOAT_EQ(sample->offsetZ, 0.0f);
    CameraPose pinned;
    pinned.valid        = true;
    pinned.position     = {8, 70, 4};
    const auto relative = capture(&pinned);
    ASSERT_TRUE(relative.has_value());
    EXPECT_FLOAT_EQ(relative->offsetX, 2.0f);
    EXPECT_FLOAT_EQ(relative->offsetY, 2.0f);
    EXPECT_FLOAT_EQ(relative->offsetZ, -7.0f);
    EXPECT_FLOAT_EQ(relative->viewYaw, live.yaw);
    EXPECT_FLOAT_EQ(relative->viewPitch, live.pitch);
    EXPECT_FLOAT_EQ(relative->viewZ, live.position.z);
    EXPECT_FLOAT_EQ(relative->fov, live.fov);
    fake::setLiveCameraPose(ctx, {});
    const auto cached = capture(nullptr);
    ASSERT_TRUE(cached.has_value());
    EXPECT_FLOAT_EQ(cached->offsetZ, relative->offsetZ);
    ASSERT_TRUE(isOk(view::resetRecordingCameraSampleCache(ctx)));
    EXPECT_FALSE(capture(nullptr).has_value());
}

TEST(ViewBoundaryTest, StaleRecordingReadsCannotPopulateCameraCache) {
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    const auto stale   = fake::advanceWorldGuard(ctx, 0);
    const auto current = fake::advanceWorldGuard(ctx, 1);
    CameraPose pose;
    pose.valid = true;
    fake::setLiveCameraPose(ctx, pose);
    EXPECT_EQ(std::get<Error>(view::readLocalViewRotation(ctx, stale)).code, ErrorCode::StaleSession);
    EXPECT_EQ(std::get<Error>(view::captureRecordingCameraSample(ctx, stale, &pose)).code, ErrorCode::StaleSession);
    EXPECT_FALSE(fake::recordingState(ctx).cachedCamera.has_value());
    EXPECT_TRUE(std::get<0>(view::captureRecordingCameraSample(ctx, current, nullptr)).has_value());
}

TEST(ViewBoundaryTest, MovementControlsInputCaptureAndCameraModeAreIndependent) {
    fake::ScopedFakeContext ctx;
    InputAuthorityState     input;
    for (auto mode :
         {CameraMode::NativeFree, CameraMode::Override, CameraMode::FollowThirdPerson, CameraMode::ExportDriven}) {
        for (bool show : {false, true}) {
            for (bool consume : {false, true}) {
                input.cameraMode           = mode;
                input.showMovementControls = show;
                input.consumeAllInput      = consume;
                ASSERT_TRUE(isOk(view::setInputAuthority(ctx, input)));
                const auto actual = fake::lastInputAuthority(ctx);
                EXPECT_EQ(actual.cameraMode, mode);
                EXPECT_EQ(actual.showMovementControls, show);
                EXPECT_EQ(actual.consumeAllInput, consume);
            }
        }
    }
}

TEST(ViewBoundaryTest, FocusLossReleasesInputWithoutChangingCameraMode) {
    fake::ScopedFakeContext ctx;
    InputAuthorityState     input;
    input.cameraMode      = CameraMode::FollowThirdPerson;
    input.consumeAllInput = true;
    input.uiHitRects.push_back({1, 1, 20, 30});
    input.passthroughExclusions.push_back({2, 2, 5, 5});
    ASSERT_TRUE(isOk(view::setInputAuthority(ctx, input)));
    ASSERT_TRUE(isOk(view::releaseInputForFocusLoss(ctx)));
    const auto actual = fake::lastInputAuthority(ctx);
    EXPECT_EQ(actual.cameraMode, input.cameraMode);
    EXPECT_FALSE(actual.consumeAllInput);
    EXPECT_TRUE(actual.uiHitRects.empty());
    EXPECT_TRUE(actual.passthroughExclusions.empty());
}

TEST(ViewBoundaryTest, SceneAndSubjectOverridesRespectWorldLifetime) {
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    const auto guard = fake::advanceWorldGuard(ctx, 0);
    EXPECT_TRUE(isOk(view::setForceHideHud(ctx, true)));
    EXPECT_TRUE(fake::forceHideHud(ctx));
    EXPECT_TRUE(isOk(view::setForceHideHud(ctx, false)));
    EXPECT_FALSE(fake::forceHideHud(ctx));
    core::model::SceneVisibility visibility;
    visibility.hideParticles = true;
    const SubjectSkinHudState skin{12, true, true};
    EXPECT_TRUE(isOk(view::setSceneVisibility(ctx, guard, visibility)));
    EXPECT_TRUE(isOk(view::setSubjectHidden(ctx, guard, 12, true)));
    EXPECT_TRUE(isOk(view::setObserverSkinAndHud(ctx, guard, skin)));
    EXPECT_TRUE(isOk(view::setFirstPersonHandsVisible(ctx, guard, false)));
    fake::advanceWorldGuard(ctx, 2);
    EXPECT_EQ(std::get<Error>(view::setSceneVisibility(ctx, guard, visibility)).code, ErrorCode::StaleSession);
    EXPECT_EQ(std::get<Error>(view::setSubjectHidden(ctx, guard, 12, false)).code, ErrorCode::StaleSession);
    EXPECT_EQ(std::get<Error>(view::setObserverSkinAndHud(ctx, guard, skin)).code, ErrorCode::StaleSession);
    EXPECT_EQ(std::get<Error>(view::setFirstPersonHandsVisible(ctx, guard, true)).code, ErrorCode::StaleSession);
}

TEST(ViewBoundaryTest, RepeatedEnvironmentRestoreIsSafeAndWorldChangeClearsOverrides) {
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    const auto            guard = fake::advanceWorldGuard(ctx, 0);
    WorldEnvironmentState state;
    state.timeOfDay = 6000;
    state.solidSky  = true;
    ASSERT_TRUE(isOk(view::applyWorldEnvironment(ctx, guard, state)));
    const auto active = fake::activeWorldEnvironment(ctx);
    ASSERT_TRUE(active.has_value());
    EXPECT_EQ(active->timeOfDay, state.timeOfDay);
    EXPECT_TRUE(active->solidSky);
    EXPECT_TRUE(isOk(view::restoreWorldEnvironment(ctx, guard)));
    EXPECT_FALSE(fake::activeWorldEnvironment(ctx).has_value());
    EXPECT_TRUE(isOk(view::restoreWorldEnvironment(ctx, guard)));
    EXPECT_FALSE(fake::activeWorldEnvironment(ctx).has_value());
    ASSERT_TRUE(isOk(view::applyWorldEnvironment(ctx, guard, state)));
    fake::advanceWorldGuard(ctx, 1);
    EXPECT_FALSE(fake::activeWorldEnvironment(ctx).has_value());
}

} // namespace
} // namespace playback::game
