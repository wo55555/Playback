#include "playback/core/replay/ReplaySampleTime.h"
#include "playback/exporting/ExportKeyframeApplier.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/state/editing/ClipOps.h"
#include "playback/state/editing/models/CameraEntity.h"
#include "playback/state/editing/models/EditorStateExt.h"

#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "testing/fakes/fake_replay_session.h"
#include "testing/test_framework.h"

namespace playback::exporting {
namespace {

using playback::testing::fakes::FakeReplaySession;

struct VisualCalls {
    int  hiddenCalls{};
    int  thirdPersonCalls{};
    bool lastHidden{true};
    bool lastThirdPerson{true};
};

state::editing::model::EditorStateExt makeCameraProject(state::editing::model::CameraKeyframeMode mode) {
    state::editing::model::EditorStateExt project;
    project.totalTicks = 40;
    state::editing::model::CameraEntity camera;
    camera.id   = "camera_1";
    camera.name = "Camera 1";
    state::editing::model::Clip clip;
    clip.id      = "clip_1";
    clip.name    = "Clip 1";
    clip.inTick  = 0;
    clip.outTick = 40;
    camera.clips.push_back(clip);
    state::editing::model::CameraKeyframe key;
    key.mode = mode;
    camera.keysByTick.emplace(0, key);
    project.cameras.push_back(std::move(camera));
    state::editing::ClipOps::ensureDefaultScene(project, "Scene 1", "Clip 1");
    return project;
}

ExportKeyframePorts makePorts(FakeReplaySession& session, VisualCalls& visuals, int& sampleCalls) {
    ExportKeyframePorts ports;
    ports.session                  = &session;
    ports.sampleRecordedPlayerView = [&sampleCalls](core::replay::ReplaySampleTime const&) {
        ++sampleCalls;
        return keyframe::CameraRenderState{1.0f, 2.0f, 3.0f, 10.0f, -5.0f, 0.0f, 70.0f};
    };
    ports.setSubjectHidden = [&visuals](bool hidden) {
        ++visuals.hiddenCalls;
        visuals.lastHidden = hidden;
    };
    ports.setSubjectThirdPerson = [&visuals](bool thirdPerson) {
        ++visuals.thirdPersonCalls;
        visuals.lastThirdPerson = thirdPerson;
    };
    return ports;
}

core::replay::ReplaySampleTime sampleTime() { return core::replay::ReplaySampleTime{0, 1}; }

TEST(ExportKeyframeApplierTest, ConfigureSkipsWhenProjectHasNoCameras) {
    FakeReplaySession     session;
    VisualCalls           visuals;
    int                   sampleCalls = 0;
    ExportKeyframeApplier applier(makePorts(session, visuals, sampleCalls));

    state::editing::model::EditorStateExt project;
    applier.configure(project);

    EXPECT_FALSE(keyframe::hasCameraTimeline(keyframe::CameraTimelineSource::Export));
    EXPECT_EQ(session.shotSubjectCalls, 0);
    EXPECT_EQ(visuals.hiddenCalls, 1);
    EXPECT_FALSE(visuals.lastHidden);
    EXPECT_EQ(visuals.thirdPersonCalls, 1);
    EXPECT_FALSE(visuals.lastThirdPerson);
}

TEST(ExportKeyframeApplierTest, ConfigureBuildsTimelineAndPublishesExportSource) {
    FakeReplaySession session;
    session.dimensionTransitions = {12};
    VisualCalls           visuals;
    int                   sampleCalls = 0;
    ExportKeyframeApplier applier(makePorts(session, visuals, sampleCalls));

    applier.configure(makeCameraProject(state::editing::model::CameraKeyframeMode::ThirdPerson));

    auto const timeline = keyframe::currentCameraTimeline(keyframe::CameraTimelineSource::Export);
    ASSERT_TRUE(timeline != nullptr);
    EXPECT_EQ(timeline->dimensionTransitionTicks(), std::vector<int>{12});
    auto const sampled = timeline->sample(sampleTime());
    ASSERT_TRUE(sampled.has_value());
    EXPECT_EQ(sampled->cameraId, "camera_1");
    EXPECT_EQ(sampled->mode, state::editing::model::CameraKeyframeMode::ThirdPerson);
    EXPECT_EQ(session.shotSubject, std::string{});
    EXPECT_EQ(sampleCalls, 1);
    EXPECT_EQ(session.thirdPersonCalls, 1);
    EXPECT_NEAR(sampled->state.z, -1.0f, 1e-4f);

    applier.reset();
    EXPECT_FALSE(keyframe::hasCameraTimeline(keyframe::CameraTimelineSource::Export));
}

TEST(ExportKeyframeApplierTest, ResetClearsHiddenAndThirdPersonAndSubject) {
    FakeReplaySession session;
    session.active = true;
    VisualCalls           visuals;
    int                   sampleCalls = 0;
    ExportKeyframeApplier applier(makePorts(session, visuals, sampleCalls));
    applier.configure(makeCameraProject(state::editing::model::CameraKeyframeMode::FirstPerson));
    auto const timeline = keyframe::currentCameraTimeline(keyframe::CameraTimelineSource::Export);
    ASSERT_TRUE(timeline != nullptr);
    EXPECT_TRUE(timeline->sample(sampleTime()).has_value());
    auto const shotCallsBeforeReset = session.shotSubjectCalls;
    auto const compatBeforeReset    = session.compatPublishes;

    applier.reset();

    EXPECT_GT(shotCallsBeforeReset, 0);
    EXPECT_EQ(session.shotSubjectCalls, shotCallsBeforeReset + 1);
    EXPECT_FALSE(session.shotSubject.has_value());
    EXPECT_EQ(session.compatPublishes, compatBeforeReset + 1);
    EXPECT_FALSE(visuals.lastHidden);
    EXPECT_FALSE(visuals.lastThirdPerson);
    EXPECT_GE(visuals.hiddenCalls, 2);
    EXPECT_GE(visuals.thirdPersonCalls, 2);

    auto const callsAfterIdleReset = session.shotSubjectCalls;
    applier.reset();
    EXPECT_EQ(session.shotSubjectCalls, callsAfterIdleReset);
    EXPECT_EQ(session.compatPublishes, compatBeforeReset + 2);
}

TEST(ExportKeyframeApplierTest, DestructorResets) {
    FakeReplaySession session;
    session.active = true;
    VisualCalls visuals;
    int         sampleCalls = 0;
    {
        ExportKeyframeApplier applier(makePorts(session, visuals, sampleCalls));
        applier.configure(makeCameraProject(state::editing::model::CameraKeyframeMode::Interpolated));
        EXPECT_TRUE(keyframe::hasCameraTimeline(keyframe::CameraTimelineSource::Export));
    }
    // configure resets before publishing, and the destructor resets again.
    EXPECT_FALSE(keyframe::hasCameraTimeline(keyframe::CameraTimelineSource::Export));
    EXPECT_FALSE(visuals.lastHidden);
    EXPECT_FALSE(visuals.lastThirdPerson);
    EXPECT_EQ(session.compatPublishes, 2);
}

} // namespace
} // namespace playback::exporting
