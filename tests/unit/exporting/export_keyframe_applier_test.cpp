#include "playback/core/replay/Replayer.h"
#include "playback/exporting/ExportKeyframeApplier.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/state/editing/ClipOps.h"
#include "playback/state/editing/models/CameraEntity.h"
#include "playback/state/editing/models/EditorStateExt.h"

#include "testing/playback_archive_writer.h"
#include "testing/replay_tick_driver.h"
#include "testing/scoped_temp_dir.h"
#include "testing/test_framework.h"

#include <utility>

namespace playback::exporting {
namespace {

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

struct CameraFixture : testing::ReplayTestContext {
    testing::ScopedTempDir dir;
    core::replay::Replayer replay{ctx};

    void start() {
        core::format::PlaybackArchiveWriter writer;
        writer.begin({"Camera", "1.26.60", 944}, {.dimensionId = 0, .dimensionName = "overworld"});
        for (int i = 0; i < 40; ++i) {
            writer.updatePlayerPose(1.f, 65.f, 3.f, 10.f, -5.f, 70.f);
            writer.recordTick();
        }
        auto const path = dir.child("camera.playback");
        ASSERT_TRUE(writer.finishAndSave(path));
        ASSERT_TRUE(replay.start(path));
        testing::makeReadyReplayWorld(replay);
    }
};

TEST(ExportKeyframeApplierTest, ConfigureSkipsWhenProjectHasNoCameras) {
    CameraFixture         f;
    ExportKeyframeApplier applier(&f.replay);
    applier.configure({});
    EXPECT_FALSE(keyframe::hasCameraTimeline(keyframe::CameraTimelineSource::Export));
}

TEST(ExportKeyframeApplierTest, ConfigureBuildsTimelineAndPublishesExportSource) {
    CameraFixture f;
    f.start();
    ExportKeyframeApplier applier(&f.replay);
    applier.configure(makeCameraProject(core::model::CameraKeyframeMode::ThirdPerson));
    auto const timeline = keyframe::currentCameraTimeline(keyframe::CameraTimelineSource::Export);
    ASSERT_TRUE(timeline != nullptr);
    EXPECT_EQ(timeline->dimensionTransitionTicks(), f.replay.getDimensionTransitionTicks());
    core::replay::ReplaySampleTime const time{1, 1};
    auto const                           eye = f.replay.sampleRecordedPlayerView(time);
    ASSERT_TRUE(eye.has_value());
    auto const expected = f.replay.thirdPersonView(*eye);
    auto const sampled  = timeline->sample(time);
    ASSERT_TRUE(sampled.has_value());
    EXPECT_EQ(sampled->cameraId, "camera_1");
    EXPECT_EQ(sampled->mode, core::model::CameraKeyframeMode::ThirdPerson);
    EXPECT_NEAR(sampled->state.x, expected.x, 1e-4f);
    EXPECT_NEAR(sampled->state.y, expected.y, 1e-4f);
    EXPECT_NEAR(sampled->state.z, expected.z, 1e-4f);
}

TEST(ExportKeyframeApplierTest, ResetRestoresUserSubjectAndClearsTimeline) {
    CameraFixture f;
    f.start();
    f.replay.setReplaySubjectChoice("missing-actor");
    core::replay::ReplaySampleTime const time{1, 1};
    ASSERT_FALSE(f.replay.sampleRecordedPlayerView(time).has_value());
    ExportKeyframeApplier applier(&f.replay);
    applier.configure(makeCameraProject(core::model::CameraKeyframeMode::FirstPerson));
    ASSERT_TRUE(keyframe::sampleCameraTimeline(keyframe::CameraTimelineSource::Export, time).has_value());
    EXPECT_TRUE(f.replay.sampleRecordedPlayerView(time).has_value());
    applier.reset();
    EXPECT_FALSE(f.replay.sampleRecordedPlayerView(time).has_value());
    EXPECT_FALSE(keyframe::hasCameraTimeline(keyframe::CameraTimelineSource::Export));
    applier.reset();
    EXPECT_EQ(f.replay.userReplaySubjectChoice(), "missing-actor");
}

TEST(ExportKeyframeApplierTest, DestructorResets) {
    CameraFixture f;
    {
        ExportKeyframeApplier applier(&f.replay);
        applier.configure(makeCameraProject(core::model::CameraKeyframeMode::Interpolated));
        EXPECT_TRUE(keyframe::hasCameraTimeline(keyframe::CameraTimelineSource::Export));
    }
    EXPECT_FALSE(keyframe::hasCameraTimeline(keyframe::CameraTimelineSource::Export));
}

} // namespace
} // namespace playback::exporting
