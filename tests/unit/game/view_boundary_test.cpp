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
    state.stopDaylightCycle   = true;
    state.partialTickOverride = 0.375f;
    state.lockWeather         = true;
    state.timeOfDay           = 6000;
    state.solidSky            = true;
    ASSERT_TRUE(isOk(view::applyWorldEnvironment(ctx, guard, state)));
    const auto active = fake::activeWorldEnvironment(ctx);
    ASSERT_TRUE(active.has_value());
    EXPECT_EQ(active->timeOfDay, state.timeOfDay);
    EXPECT_TRUE(active->solidSky);
    EXPECT_TRUE(active->stopDaylightCycle);
    EXPECT_EQ(active->partialTickOverride, state.partialTickOverride);
    EXPECT_TRUE(active->lockWeather);
    EXPECT_TRUE(isOk(view::restoreWorldEnvironment(ctx, guard)));
    EXPECT_FALSE(fake::activeWorldEnvironment(ctx).has_value());
    EXPECT_TRUE(isOk(view::restoreWorldEnvironment(ctx, guard)));
    EXPECT_FALSE(fake::activeWorldEnvironment(ctx).has_value());
    ASSERT_TRUE(isOk(view::applyWorldEnvironment(ctx, guard, state)));
    fake::advanceWorldGuard(ctx, 1);
    EXPECT_FALSE(fake::activeWorldEnvironment(ctx).has_value());
}

TEST(ViewBoundaryTest, ClientCameraRequiresExplicitCaptureIndependentOfLivePose) {
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    const auto guard = fake::advanceWorldGuard(ctx, 1);
    CameraPose pose;
    pose.valid = true;
    pose.yaw   = 25.0f;
    fake::setLiveCameraPose(ctx, pose);
    const auto missing = view::captureClientCamera(ctx, guard);
    ASSERT_FALSE(isOk(missing));
    EXPECT_EQ(std::get<Error>(missing).code, ErrorCode::Unavailable);
    pose.yaw = 90.0f;
    pose.fov = 82.0f;
    fake::setClientCameraCapture(ctx, pose);
    const auto captured = std::get<CameraPose>(view::captureClientCamera(ctx, guard));
    EXPECT_TRUE(captured.valid);
    EXPECT_FLOAT_EQ(captured.yaw, pose.yaw);
    EXPECT_FLOAT_EQ(captured.fov, pose.fov);
    EXPECT_FLOAT_EQ(std::get<CameraPose>(view::liveCameraPose(ctx, guard)).yaw, 25.0f);
    fake::advanceWorldGuard(ctx, 2);
    EXPECT_EQ(std::get<Error>(view::captureClientCamera(ctx, guard)).code, ErrorCode::StaleSession);
}

TEST(ViewBoundaryTest, CameraRayAndFollowPresentationRespectWorldLifetime) {
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    const auto              guard = fake::advanceWorldGuard(ctx, 1);
    const core::model::Vec3 target{8, 4, -2};
    auto                    clip = [&] { return view::clipCameraRay(ctx, guard, {}, target); };
    EXPECT_FLOAT_EQ(std::get<0>(clip()).x, target.x);
    fake::setCameraRayClip(ctx, core::model::Vec3{4, 2, -1});
    CameraPose pose;
    pose.valid    = true;
    pose.position = std::get<0>(clip());
    EXPECT_FLOAT_EQ(pose.position.x, 4.0f);
    ASSERT_TRUE(isOk(view::setObserverPosition(ctx, guard, pose)));
    ASSERT_TRUE(isOk(view::setThirdPerson(ctx, guard, true)));
    ASSERT_TRUE(isOk(view::setFollowPresentation(ctx, guard, {42, true, false, true})));
    const auto state = fake::replayState(ctx).view;
    ASSERT_TRUE(state.observer.has_value());
    EXPECT_FLOAT_EQ(state.observer->position.z, -1.0f);
    EXPECT_TRUE(state.thirdPerson);
    EXPECT_EQ(state.follow.subjectActorId, 42);
    EXPECT_TRUE(state.follow.followActive);
    EXPECT_FALSE(state.follow.followingRecorder);
    EXPECT_TRUE(state.follow.thirdPerson);
    fake::advanceWorldGuard(ctx, 2);
    EXPECT_EQ(std::get<Error>(clip()).code, ErrorCode::StaleSession);
    EXPECT_EQ(std::get<Error>(view::setObserverPosition(ctx, guard, pose)).code, ErrorCode::StaleSession);
    EXPECT_FALSE(fake::replayState(ctx).view.observer.has_value());
    EXPECT_FALSE(fake::replayState(ctx).view.follow.followActive);
}

TEST(ViewBoundaryTest, ParticleVisibilityAndAgingCanBeReleasedAfterCapabilityLoss) {
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    const auto guard = fake::advanceWorldGuard(ctx, 1);
    ASSERT_TRUE(isOk(view::setParticlesHidden(ctx, guard, true)));
    EXPECT_FALSE(fake::replayState(ctx).view.particleAgingPaused);
    ASSERT_TRUE(isOk(view::setParticleAgingPaused(ctx, guard, true)));
    fake::failNextReplayCall(ctx, "clearParticles", ErrorCode::Busy);
    EXPECT_EQ(std::get<Error>(view::clearParticles(ctx, guard)).code, ErrorCode::Busy);
    ASSERT_TRUE(isOk(view::clearParticles(ctx, guard)));
    EXPECT_TRUE(fake::replayState(ctx).view.particlesHidden);
    EXPECT_TRUE(fake::replayState(ctx).view.particleAgingPaused);
    fake::setAllCapabilitiesAvailable(ctx, false);
    ASSERT_TRUE(isOk(view::setParticlesHidden(ctx, guard, false)));
    ASSERT_TRUE(isOk(view::setParticleAgingPaused(ctx, guard, false)));
    EXPECT_FALSE(fake::replayState(ctx).view.particlesHidden);
    EXPECT_FALSE(fake::replayState(ctx).view.particleAgingPaused);
    EXPECT_EQ(std::get<Error>(view::setParticleAgingPaused(ctx, guard, true)).code, ErrorCode::Unavailable);
}

TEST(ViewBoundaryTest, ScreenPreviewAndEntityVisibilityCanBeClearedIndependently) {
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    const auto stale = fake::advanceWorldGuard(ctx, 0);
    const auto guard = fake::advanceWorldGuard(ctx, 0);
    fake::setScreenState(ctx, {true, false, "inventory"});
    EXPECT_FALSE(view::queryScreenState(ctx).isReplayPreview);
    ASSERT_TRUE(isOk(view::setScreenPreviewActive(ctx, true)));
    const auto screen = view::queryScreenState(ctx);
    EXPECT_TRUE(screen.open);
    EXPECT_TRUE(screen.isReplayPreview);
    EXPECT_EQ(screen.screenName, "inventory");
    EXPECT_EQ(std::get<Error>(view::setEntityVisibility(ctx, stale, 7, true)).code, ErrorCode::StaleSession);
    ASSERT_TRUE(isOk(view::setEntityVisibility(ctx, guard, 7, false)));
    ASSERT_TRUE(isOk(view::setEntityVisibility(ctx, guard, 8, true)));
    const auto visibility = fake::replayState(ctx).view.entityVisibility;
    EXPECT_FALSE(visibility.at(7));
    EXPECT_TRUE(visibility.at(8));
    ASSERT_TRUE(isOk(view::clearEntityVisibility(ctx)));
    EXPECT_TRUE(fake::replayState(ctx).view.entityVisibility.empty());
    const std::vector<std::pair<std::uint64_t, bool>> expected{
        {7, false},
        {8, true }
    };
    EXPECT_EQ(fake::traceEntityVisibility(ctx), expected);
    EXPECT_TRUE(fake::replayState(ctx).screenPreviewActive);
    ASSERT_TRUE(isOk(view::setScreenPreviewActive(ctx, false)));
    EXPECT_FALSE(view::queryScreenState(ctx).isReplayPreview);
}

} // namespace
} // namespace playback::game
