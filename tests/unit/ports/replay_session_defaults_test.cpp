#include "playback/keyframe/CameraRenderState.h"
#include "playback/ports/IReplaySession.h"
#include "playback/state/editing/models/CameraKeyframe.h"

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "testing/test_framework.h"

namespace {

class MinimalReplaySession final : public playback::ports::IReplaySession {
public:
    [[nodiscard]] playback::ports::ReplaySessionCapabilities capabilities() const noexcept override { return {}; }
    [[nodiscard]] playback::ports::ServerResourcePackStatus  serverResourcePackStatus() const noexcept override {
        return playback::ports::ServerResourcePackStatus::None;
    }
    [[nodiscard]] bool                  start(std::filesystem::path const&) override { return false; }
    void                                requestStop() override {}
    [[nodiscard]] bool                  isActive() const noexcept override { return false; }
    [[nodiscard]] bool                  hasJoinedReplayWorld() const noexcept override { return false; }
    [[nodiscard]] bool                  isReplayWorldReady() const override { return false; }
    [[nodiscard]] std::filesystem::path getReplayFilePath() const override { return {}; }
    [[nodiscard]] std::string           recordedGameVersion() const override { return {}; }
    [[nodiscard]] playback::core::format::ReplayCompatibilityReport compatibilityReport() const override { return {}; }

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
    [[nodiscard]] std::vector<int> getDimensionTransitionTicks() const override { return {}; }

    void setPreviewFreezeTrack(playback::state::editing::model::FreezeTrack const&) override {}
    [[nodiscard]] std::optional<playback::core::replay::ReplaySampleTime>
    getEntityRenderSampleTime() const noexcept override {
        return std::nullopt;
    }
    [[nodiscard]] std::optional<playback::core::replay::ReplaySampleTime>
    getCameraRenderSampleTime() const noexcept override {
        return std::nullopt;
    }
    [[nodiscard]] std::optional<playback::keyframe::CameraRenderState>
    sampleEntityAnchor(playback::core::replay::ReplaySampleTime const&, std::string const&) const override {
        return std::nullopt;
    }
    [[nodiscard]] playback::state::editing::model::Vec3 clipCameraRay(
        playback::state::editing::model::Vec3 const&,
        playback::state::editing::model::Vec3 const& target
    ) const override {
        return target;
    }
    [[nodiscard]] std::optional<playback::ports::CapturedCameraPose> captureClientCamera() const override {
        return std::nullopt;
    }
    [[nodiscard]] playback::ports::OrbitCameraSnapshot thirdPersonOrbitSnapshot() const override { return {}; }
    [[nodiscard]] std::string                          userReplaySubjectChoice() const override { return {}; }
    void                                               setReplaySubjectChoice(std::string) override {}
    [[nodiscard]] bool isFollowingRecordedPlayer() const noexcept override { return false; }
    void               setFollowRecordedPlayer(bool) override {}
    [[nodiscard]] bool isFollowThirdPerson() const noexcept override { return false; }
    void               setFollowThirdPerson(bool) override {}
    void               adjustThirdPersonOrbit(float, float, float) override {}
    void               adjustFreeCamera(float, float, float, float, float) override {}
    void               resetThirdPersonOrbit() override {}
    void               requestParkObserver(playback::keyframe::CameraRenderState const&) override {}
    void               requestTeleportToRecordedPlayer() override {}
    [[nodiscard]] std::vector<playback::ports::ReplayPlayerInfo> replayPlayers() const override { return {}; }
    [[nodiscard]] std::vector<playback::ports::ReplayEntityInfo> replayEntities() const override { return {}; }
};

} // namespace

TEST(ReplaySessionDefaultsTest, ExportDefaultsAreInert) {
    MinimalReplaySession session;

    EXPECT_FALSE(session.currentCameraViewpoint().has_value());
    EXPECT_FALSE(session.exportCameraViewpoint().has_value());
    session.setExportCameraViewpoint(playback::keyframe::CameraRenderState{});
    session.updateExportObserver(playback::keyframe::CameraRenderState{});
    session.setExportCompatCamera(playback::state::editing::model::CameraKeyframeMode::Interpolated, std::nullopt);
    EXPECT_FALSE(session.beginExportTimeline(0));
    EXPECT_FALSE(session.beginExportCutSeek(0));
    EXPECT_EQ(session.prepareExportTick(0), playback::ports::ReplayExportTickState::Unavailable);
    EXPECT_FALSE(session.finishExportTimelineInitialization());
    session.endExportTimeline();
    EXPECT_FALSE(session.isDimensionTransitionPending());
    EXPECT_FALSE(session.isReadyForExport());
}
