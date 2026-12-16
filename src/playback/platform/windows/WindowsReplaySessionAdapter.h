#pragma once

#include "playback/ports/IReplaySession.h"

#include <memory>

namespace playback::core::replay {
class ReplayEngine;
}

namespace playback::exporting {
class ReplayExportService;
}

namespace playback::platform::windows::replay {
class WindowsReplayBackend;
}

namespace playback::platform::windows {

class WindowsReplaySessionAdapter final : public ports::IReplaySession {
public:
    WindowsReplaySessionAdapter();
    ~WindowsReplaySessionAdapter() override;

    WindowsReplaySessionAdapter(WindowsReplaySessionAdapter const&)            = delete;
    WindowsReplaySessionAdapter& operator=(WindowsReplaySessionAdapter const&) = delete;

    [[nodiscard]] ports::ReplaySessionCapabilities capabilities() const noexcept override;
    [[nodiscard]] ports::ServerResourcePackStatus  serverResourcePackStatus() const noexcept override;

    // Lifecycle
    [[nodiscard]] bool                  start(std::filesystem::path const& filePath) override;
    void                                requestStop() override;
    [[nodiscard]] bool                  requestReloadCurrentReplay(int restoreTick) override;
    [[nodiscard]] bool                  isActive() const noexcept override;
    [[nodiscard]] bool                  hasJoinedReplayWorld() const noexcept override;
    [[nodiscard]] bool                  isReplayWorldReady() const override;
    [[nodiscard]] bool                  hasPendingReload() const noexcept override;
    [[nodiscard]] std::filesystem::path getReplayFilePath() const override;
    [[nodiscard]] bool                  replayHasServerResourcePacks() const noexcept override;
    [[nodiscard]] bool                  loadedWithServerResourcePacksDisabled() const noexcept override;
    [[nodiscard]] std::string           recordedGameVersion() const override;
    [[nodiscard]] core::format::ReplayCompatibilityReport compatibilityReport() const override;

    // Playback clock & speed
    [[nodiscard]] bool             isPaused() const override;
    [[nodiscard]] bool             setPaused(bool paused) override;
    [[nodiscard]] int              getCurrentTick() const override;
    [[nodiscard]] int              getAppliedReplayTick() const override;
    [[nodiscard]] int              getTotalTicks() const override;
    [[nodiscard]] float            previewPartialTick() const noexcept override;
    [[nodiscard]] bool             isSeekPending() const noexcept override;
    void                           requestSeek(int tick) override;
    [[nodiscard]] float            getPlaybackSpeed() const override;
    void                           adjustPlaybackSpeed(int direction) override;
    void                           setPlaybackSpeed(float speed) override;
    void                           setClipSpeedScale(float scale) noexcept override;
    [[nodiscard]] std::vector<int> getDimensionTransitionTicks() const override;

    // Camera / subject / spatial
    void setPreviewFreezeTrack(state::editing::model::FreezeTrack const& track) override;
    [[nodiscard]] std::optional<core::replay::ReplaySampleTime> getEntityRenderSampleTime() const noexcept override;
    [[nodiscard]] std::optional<core::replay::ReplaySampleTime> getCameraRenderSampleTime() const noexcept override;
    [[nodiscard]] std::optional<keyframe::CameraRenderState>
    sampleEntityAnchor(core::replay::ReplaySampleTime const& time, std::string const& choice) const override;
    [[nodiscard]] state::editing::model::Vec3
    clipCameraRay(state::editing::model::Vec3 const& anchor, state::editing::model::Vec3 const& target) const override;
    void                                      setShotSubject(std::optional<std::string> subject) override;
    [[nodiscard]] keyframe::CameraRenderState thirdPersonView(keyframe::CameraRenderState const& eye) const override;
    void                                      publishCompatSnapshot() const override;
    [[nodiscard]] std::optional<ports::CapturedCameraPose> captureClientCamera() const override;
    [[nodiscard]] ports::OrbitCameraSnapshot               thirdPersonOrbitSnapshot() const override;
    [[nodiscard]] std::string                              userReplaySubjectChoice() const override;
    void                                                   setReplaySubjectChoice(std::string choice) override;
    [[nodiscard]] std::optional<int64_t> resolveReplaySubjectRawId(std::string const& choice) const override;
    [[nodiscard]] bool                   isFollowingRecordedPlayer() const noexcept override;
    void                                 setFollowRecordedPlayer(bool follow) override;
    [[nodiscard]] bool                   isFollowThirdPerson() const noexcept override;
    void                                 setFollowThirdPerson(bool thirdPerson) override;
    void adjustThirdPersonOrbit(float deltaYaw, float deltaPitch, float deltaDistance) override;
    void adjustFreeCamera(float forward, float right, float up, float deltaYaw, float deltaPitch) override;
    void resetThirdPersonOrbit() override;
    void requestParkObserver(keyframe::CameraRenderState const& pose) override;
    void requestTeleportToRecordedPlayer() override;
    [[nodiscard]] std::vector<ports::ReplayPlayerInfo> replayPlayers() const override;
    [[nodiscard]] std::vector<ports::ReplayEntityInfo> replayEntities() const override;
    [[nodiscard]] uint64_t                             entityBindingRevision() const override;

    // World environment & entity visibility
    void setTimeOfDayOverride(std::optional<double> ticks) noexcept override;
    void setWeatherOverride(core::replay::ReplayWeatherMode mode) noexcept override;
    void enforceReplayWorldTime(std::optional<float> partialTickOverride = std::nullopt) override;
    void setSolidSky(bool enabled, uint32_t color) noexcept override;
    void applyEntityVisibility(
        state::editing::model::SceneVisibility const& visibility,
        uint64_t                                      subjectGeneration
    ) override;
    void clearEntityVisibility() override;
    void invalidateEntityVisibility() noexcept override;

    // Export pipeline
    [[nodiscard]] bool                    isExportAvailable() const override;
    [[nodiscard]] bool                    isExportFormatAvailable(exporting::ExportFormat format) const override;
    [[nodiscard]] bool                    isExportActive() const override;
    [[nodiscard]] exporting::ExportStatus exportStatus() const override;
    void                                  setExportRendererAvailable(bool available) override;
    [[nodiscard]] bool                    startExport(
                           exporting::ExportSettings                    settings,
                           state::editing::model::EditorStateExt const& project,
                           std::optional<std::string>                   cameraFallback = std::nullopt
                       ) override;
    void               failExport(exporting::ExportError error, std::string message) override;
    void               cancelExport() override;
    [[nodiscard]] bool pauseExport() override;
    [[nodiscard]] bool resumeExport() override;
    void               resetExport() override;
    void               tickExportBeforeClientUpdate() override;
    void               tickExportDuringGraphics() override;
    void               tickExport() override;

    // Export timeline
    [[nodiscard]] std::optional<keyframe::CameraRenderState> currentCameraViewpoint() const noexcept override;
    [[nodiscard]] std::optional<keyframe::CameraRenderState> exportCameraViewpoint() const noexcept override;
    void setExportCameraViewpoint(std::optional<keyframe::CameraRenderState> viewpoint) noexcept override;
    void updateExportObserver(keyframe::CameraRenderState const& viewpoint) override;
    void
    setExportCompatCamera(state::editing::model::CameraKeyframeMode mode, std::optional<std::string> subject) override;
    [[nodiscard]] bool                         beginExportTimeline(int startTick) override;
    [[nodiscard]] bool                         beginExportCutSeek(int targetTick, bool forceSnapshot = true) override;
    [[nodiscard]] ports::ReplayExportTickState prepareExportTick(int targetTick) override;
    [[nodiscard]] bool                         finishExportTimelineInitialization() override;
    void                                       endExportTimeline() override;
    [[nodiscard]] bool                         isDimensionTransitionPending() const noexcept override;
    [[nodiscard]] bool                         isReadyForExport() const override;

    // Preview audio & layout hook
    void                setPreviewClipMuted(bool muted) noexcept override;
    [[nodiscard]] float previewAudioVolume() const noexcept override;
    [[nodiscard]] bool  isPreviewAudioMuted() const noexcept override;
    void                updateExternalAudioPreview(
                       state::editing::model::EditorStateExt const& project,
                       long double                                  replayTick,
                       bool                                         playing,
                       bool                                         seeking,
                       bool                                         exporting,
                       float                                        masterVolume,
                       bool                                         masterMuted
                   ) override;
    void stopExternalAudioPreview() override;
    void saveLayoutPreferences() override;

private:
    std::unique_ptr<replay::WindowsReplayBackend>   mBackend;
    std::unique_ptr<core::replay::ReplayEngine>     mEngine;
    std::unique_ptr<exporting::ReplayExportService> mExportService;
};

} // namespace playback::platform::windows
