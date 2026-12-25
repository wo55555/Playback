#include "playback/game/caps/CameraPresentationCap.h"
#include "playback/game/caps/SessionCap.h"
#include "playback/game/caps/WorldTypes.h"

#include "fakes/FakeGame.h"
#include "testing/test_framework.h"

namespace playback::game {
namespace {

TEST(ViewBoundaryTest, CameraOverrideLeavesRenderedFrameAndFovIndependent) {
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    const auto            stale = fake::advanceWorldGuard(ctx, 0);
    const auto            guard = fake::advanceWorldGuard(ctx, 1);
    fake::RecordingInputs inputs;
    auto&                 frame = inputs.camera.emplace();
    frame.frameIndex            = 17;
    frame.pose                  = CameraPose{
                         {1, 2, 3},
        25,
        10,
        0,
        85,
        true
    };
    fake::setRecordingInputs(ctx, inputs);
    Presentation state;
    state.camera.mode      = CameraMode::Override;
    state.camera.pose      = frame.pose;
    state.camera.pose->yaw = 90;
    ASSERT_TRUE(isOk(view::applyPresentation(ctx, guard, state)));
    EXPECT_EQ(std::get<Error>(view::applyPresentation(ctx, stale, {})).code, ErrorCode::StaleSession);
    EXPECT_EQ(std::get<Error>(view::readRenderedCamera(ctx, stale)).code, ErrorCode::StaleSession);
    EXPECT_EQ(std::get<Error>(view::resetMovementCorrection(ctx, stale)).code, ErrorCode::StaleSession);
    const auto active = fake::activeCameraOverride(ctx);
    ASSERT_TRUE(active.has_value());
    EXPECT_FLOAT_EQ(active->yaw, 90.f);
    const auto rendered = std::get<RenderedCamera>(view::readRenderedCamera(ctx, guard));
    EXPECT_FLOAT_EQ(rendered.pose.yaw, 25.f);
    EXPECT_EQ(rendered.frameIndex, 17u);
    EXPECT_FLOAT_EQ(std::get<float>(view::readRenderedFov(ctx, guard, 17)), 85.f);
    EXPECT_EQ(std::get<Error>(view::readRenderedFov(ctx, guard, 18)).code, ErrorCode::Unavailable);
    ASSERT_TRUE(isOk(view::resetMovementCorrection(ctx, guard)));
    ASSERT_TRUE(isOk(view::applyPresentation(ctx, guard, {})));
    EXPECT_FALSE(fake::activeCameraOverride(ctx).has_value());
}

TEST(ViewBoundaryTest, InputFocusAndCaptureAreIndependentOfCameraMode) {
    fake::ScopedFakeContext ctx;
    InputAuthorityState     input;
    input.uiHitRects.push_back({1, 2, 30, 40});
    for (auto mode :
         {CameraMode::NativeFree, CameraMode::Override, CameraMode::FollowThirdPerson, CameraMode::ExportDriven}) {
        input.cameraMode = mode;
        for (bool focused : {true, false}) {
            input.focused = focused;
            for (bool capture : {false, true}) {
                input.consumeAllInput      = capture;
                input.showMovementControls = !capture;
                ASSERT_TRUE(isOk(view::setInputAuthority(ctx, input)));
                const auto actual = fake::lastInputAuthority(ctx);
                EXPECT_EQ(actual.cameraMode, mode);
                EXPECT_EQ(actual.focused, focused);
                EXPECT_EQ(actual.consumeAllInput, capture);
                EXPECT_EQ(actual.showMovementControls, !capture);
                ASSERT_EQ(actual.uiHitRects.size(), 1u);
                EXPECT_FLOAT_EQ(actual.uiHitRects.front().width, 30.f);
            }
        }
    }
}

TEST(ViewBoundaryTest, PresentationReplacesVisibilityEnvironmentAndFollowStateTogether) {
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    const auto   guard = fake::advanceWorldGuard(ctx, 0);
    Presentation state;
    state.observer.followActive      = true;
    state.observer.followedRuntimeId = 42;
    state.visibility.hideHud = state.visibility.screenPreview = state.visibility.pauseParticleAging = true;
    state.visibility.hiddenRuntimeIds                                                               = {7, 8};
    state.environment.timeOfDay                                                                     = 9000;
    ASSERT_TRUE(isOk(view::applyPresentation(ctx, guard, state)));
    EXPECT_TRUE(fake::forceHideHud(ctx));
    EXPECT_TRUE(client::sessionState(ctx).replayPreview);
    fake::failNextReplayCall(ctx, "clearParticles", ErrorCode::Busy);
    EXPECT_EQ(std::get<Error>(view::clearParticles(ctx, guard)).code, ErrorCode::Busy);
    ASSERT_TRUE(isOk(view::clearParticles(ctx, guard)));
    const auto saved = fake::replayState(ctx).view;
    EXPECT_TRUE(saved.visibility.pauseParticleAging);
    EXPECT_EQ(saved.visibility.hiddenRuntimeIds, state.visibility.hiddenRuntimeIds);
    EXPECT_EQ(saved.observer.followedRuntimeId, 42u);
    EXPECT_EQ(saved.environment.timeOfDay, state.environment.timeOfDay);
    state.visibility.hiddenRuntimeIds.clear();
    ASSERT_TRUE(isOk(view::applyPresentation(ctx, guard, state)));
    EXPECT_TRUE(fake::replayState(ctx).view.visibility.hiddenRuntimeIds.empty());
    EXPECT_TRUE(client::sessionState(ctx).replayPreview);
    ASSERT_TRUE(isOk(view::applyPresentation(ctx, guard, {})));
    EXPECT_FALSE(fake::forceHideHud(ctx));
    EXPECT_FALSE(client::sessionState(ctx).replayPreview);
    EXPECT_FALSE(fake::replayState(ctx).view.environment.timeOfDay.has_value());
}

TEST(ViewBoundaryTest, ServerObserverMoveIsCancelledWhenWorldChanges) {
    std::vector<Status>     results;
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    const auto guard = fake::advanceWorldGuard(ctx, 0);
    const Vec3 feet{8, 4, -2};
    ASSERT_TRUE(isOk(view::setObserverFeet(ctx, guard, feet, 30, 10)));
    const auto observer = fake::replayState(ctx).observer;
    ASSERT_TRUE(observer.has_value());
    EXPECT_FLOAT_EQ(observer->position.x, feet.x);
    auto done = [&](Status status) { results.push_back(std::move(status)); };
    ASSERT_TRUE(isOk(view::setServerObserverFeet(ctx, guard, feet, 30, 10, done)));
    fake::advanceWorldGuard(ctx, 1);
    EXPECT_TRUE(fake::runNextTask(ctx));
    ASSERT_EQ(results.size(), 1u);
    EXPECT_EQ(std::get<Error>(results.front()).code, ErrorCode::Cancelled);
    EXPECT_FALSE(fake::replayState(ctx).serverObserver.has_value());
}

} // namespace
} // namespace playback::game
