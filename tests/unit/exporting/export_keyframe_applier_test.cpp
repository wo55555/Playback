#include "playback/exporting/ExportKeyframeApplier.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/ports/IReplaySession.h"
#include "playback/state/editing/ClipOps.h"
#include "playback/state/editing/models/CameraEntity.h"
#include "playback/state/editing/models/EditorStateExt.h"

#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "testing/test_framework.h"

namespace playback::exporting {
namespace {

class FakeReplaySession final : public ports::IReplaySession {
public:
    [[nodiscard]] ports::ReplaySessionCapabilities capabilities() const noexcept override { return {}; }
    [[nodiscard]] ports::ServerResourcePackStatus  serverResourcePackStatus() const noexcept override {
        return ports::ServerResourcePackStatus::None;
    }
    [[nodiscard]] bool                  start(std::filesystem::path const&) override { return false; }
    void                                requestStop() override {}
    [[nodiscard]] bool                  isActive() const noexcept override { return active; }
    [[nodiscard]] bool                  hasJoinedReplayWorld() const noexcept override { return false; }
    [[nodiscard]] bool                  isReplayWorldReady() const override { return false; }
    [[nodiscard]] std::filesystem::path getReplayFilePath() const override { return {}; }
    [[nodiscard]] std::string           recordedGameVersion() const override { return {}; }
    [[nodiscard]] core::format::ReplayCompatibilityReport compatibilityReport() const override { return {}; }

    [[nodiscard]] bool             isPaused() const override { return false; }
    [[nodiscard]] bool             setPaused(bool) override { return false; }
    [[nodiscard]] int              getCurrentTick() const override { return 0; }
    [[nodiscard]] int              getAppliedReplayTick() const override { return 0; }
    [[nodiscard]] int              getTotalTicks() const override { return 0; }
    [[nodiscard]] float            previewPartialTick() const noexcept override { return 0.0f; }
    [[nodiscard]] bool             isSeekPending() const noexcept override { return false; }
    void                           requestSeek(int) override {}
    [[nodiscard]] float            getPlaybackSpeed() const override { return 1.0f; }
    void                           adjustPlaybackSpeed(int) override {}
    void                           setPlaybackSpeed(float) override {}
    void                           setClipSpeedScale(float) noexcept override {}
    [[nodiscard]] std::vector<int> getDimensionTransitionTicks() const override { return dimensionTransitions; }

    void setPreviewFreezeTrack(state::editing::model::FreezeTrack const&) override {}
    [[nodiscard]] std::optional<core::replay::ReplaySampleTime> getEntityRenderSampleTime() const noexcept override {
        return std::nullopt;
    }
    [[nodiscard]] std::optional<core::replay::ReplaySampleTime> getCameraRenderSampleTime() const noexcept override {
        return std::nullopt;
    }
    [[nodiscard]] std::optional<keyframe::CameraRenderState>
    sampleEntityAnchor(core::replay::ReplaySampleTime const&, std::string const& choice) const override {
        lastAnchorChoice = choice;
        return anchor;
    }
    [[nodiscard]] state::editing::model::Vec3
    clipCameraRay(state::editing::model::Vec3 const&, state::editing::model::Vec3 const& target) const override {
        ++clipCalls;
        return target;
    }
    void setShotSubject(std::optional<std::string> subject) override {
        ++shotSubjectCalls;
        shotSubject = std::move(subject);
    }
    [[nodiscard]] keyframe::CameraRenderState thirdPersonView(keyframe::CameraRenderState const& eye) const override {
        ++thirdPersonCalls;
        auto pulled  = eye;
        pulled.z    -= 4.0f;
        return pulled;
    }
    void                                                   publishCompatSnapshot() const override { ++compatPublishes; }
    [[nodiscard]] std::optional<ports::CapturedCameraPose> captureClientCamera() const override { return std::nullopt; }
    [[nodiscard]] ports::OrbitCameraSnapshot               thirdPersonOrbitSnapshot() const override { return {}; }
    [[nodiscard]] std::string                              userReplaySubjectChoice() const override { return {}; }
    void                                                   setReplaySubjectChoice(std::string) override {}
    [[nodiscard]] bool isFollowingRecordedPlayer() const noexcept override { return false; }
    void               setFollowRecordedPlayer(bool) override {}
    [[nodiscard]] bool isFollowThirdPerson() const noexcept override { return false; }
    void               setFollowThirdPerson(bool) override {}
    void               adjustThirdPersonOrbit(float, float, float) override {}
    void               adjustFreeCamera(float, float, float, float, float) override {}
    void               resetThirdPersonOrbit() override {}
    void               requestParkObserver(keyframe::CameraRenderState const&) override {}
    void               requestTeleportToRecordedPlayer() override {}
    [[nodiscard]] std::vector<ports::ReplayPlayerInfo> replayPlayers() const override { return {}; }
    [[nodiscard]] std::vector<ports::ReplayEntityInfo> replayEntities() const override { return {}; }

    bool                                       active{false};
    std::vector<int>                           dimensionTransitions;
    std::optional<keyframe::CameraRenderState> anchor;
    mutable std::string                        lastAnchorChoice;
    mutable int                                clipCalls{};
    int                                        shotSubjectCalls{};
    std::optional<std::string>                 shotSubject{std::string{"user"}};
    mutable int                                thirdPersonCalls{};
    mutable int                                compatPublishes{};
};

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
    ports.sampleRecordedPlayerView = [&sampleCalls](visuals::ReplaySampleTime const&) {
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
