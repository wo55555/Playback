#pragma once

#include "playback/core/format/ReplayCompatibility.h"
#include "playback/core/replay/ReplaySampleTime.h"
#include "playback/core/replay/ReplayWeatherMode.h"
#include "playback/exporting/ExportTypes.h"
#include "playback/keyframe/CameraRenderState.h"
#include "playback/state/editing/models/MathTypes.h"
#include "playback/state/editing/models/SceneVisibility.h"
#include "playback/state/editing/models/Track.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace playback::state::editing::model {
struct EditorStateExt;
}

namespace playback::ports {

enum class ServerResourcePackStatus : uint8_t { None, Skipped, Loaded, Failed, Unavailable };

struct ReplaySessionCapabilities {
    bool supportsLiveWorld{false};
    bool supportsSeekFreeze{false};
    bool supportsDimensionChange{false};
    bool supportsPersistentChunks{false};
    bool supportsResourcePacks{false};
    bool supportsMemoryAudio{false};
    bool supportsScreenPreview{false};
    bool supportsBlockRaycast{false};
    bool supportsCameraRoll{false};
    bool supportsHideParticles{false};
    bool supportsSolidSky{false};
};

// Mirrors the replay export-tick machine. Unavailable: no export timeline. Waiting: world or reader not settled.
// Ready: the requested tick is applied. Invalid: the tick is outside the active timeline. Failed: replay aborted.
enum class ReplayExportTickState : uint8_t { Unavailable, Waiting, Ready, Invalid, Failed };

struct ReplayPlayerInfo {
    std::string uuid;
    std::string name;
    bool        recorder{false};
    bool        present{false};
};

struct ReplayEntityInfo {
    std::string choice;
    std::string label;
    uint8_t     filter{};
    float       x{};
    float       y{};
    float       z{};
    float       height{};
    float       distance{};
    bool        recorder{false};
    bool        player{false};
    bool        mob{false};
};

struct OrbitCameraSnapshot {
    state::editing::model::Vec3 offset{};
    float                       distance{4.0f};
    float                       yaw{0.0f};
    float                       pitch{15.0f};
    float                       fov{70.0f};
};

struct CapturedCameraPose {
    double x{};
    double y{};
    double z{};
    float  yaw{};
    float  pitch{};
    float  roll{};
    float  fov{70.0f};

    [[nodiscard]] constexpr keyframe::CameraRenderState toRenderState() const noexcept {
        return {
            static_cast<float>(x),
            static_cast<float>(y),
            static_cast<float>(z),
            yaw,
            pitch,
            roll,
            fov,
        };
    }
};

// Platform-independent replay session port consumed by shared EditorController.
class IReplaySession {
public:
    virtual ~IReplaySession() = default;

    [[nodiscard]] virtual ReplaySessionCapabilities capabilities() const noexcept             = 0;
    [[nodiscard]] virtual ServerResourcePackStatus  serverResourcePackStatus() const noexcept = 0;

    // Lifecycle
    [[nodiscard]] virtual bool start(std::filesystem::path const& filePath) = 0;
    virtual void               requestStop()                                = 0;
    [[nodiscard]] virtual bool requestReloadCurrentReplay(int restoreTick) {
        (void)restoreTick;
        return false;
    }
    [[nodiscard]] virtual bool                  isActive() const noexcept             = 0;
    [[nodiscard]] virtual bool                  hasJoinedReplayWorld() const noexcept = 0;
    [[nodiscard]] virtual bool                  isReplayWorldReady() const            = 0;
    [[nodiscard]] virtual bool                  hasPendingReload() const noexcept { return false; }
    [[nodiscard]] virtual std::filesystem::path getReplayFilePath() const = 0;
    [[nodiscard]] virtual bool                  replayHasServerResourcePacks() const noexcept { return false; }
    [[nodiscard]] virtual bool                  loadedWithServerResourcePacksDisabled() const noexcept { return false; }
    [[nodiscard]] virtual std::string           recordedGameVersion() const                   = 0;
    [[nodiscard]] virtual core::format::ReplayCompatibilityReport compatibilityReport() const = 0;

    // Playback clock & speed
    [[nodiscard]] virtual bool             isPaused() const                        = 0;
    [[nodiscard]] virtual bool             setPaused(bool paused)                  = 0;
    [[nodiscard]] virtual int              getCurrentTick() const                  = 0;
    [[nodiscard]] virtual int              getAppliedReplayTick() const            = 0;
    [[nodiscard]] virtual int              getTotalTicks() const                   = 0;
    [[nodiscard]] virtual float            previewPartialTick() const noexcept     = 0;
    [[nodiscard]] virtual bool             isSeekPending() const noexcept          = 0;
    virtual void                           requestSeek(int tick)                   = 0;
    [[nodiscard]] virtual float            getPlaybackSpeed() const                = 0;
    virtual void                           adjustPlaybackSpeed(int direction)      = 0;
    virtual void                           setPlaybackSpeed(float speed)           = 0;
    virtual void                           setClipSpeedScale(float scale) noexcept = 0;
    [[nodiscard]] virtual std::vector<int> getDimensionTransitionTicks() const     = 0;

    // Camera / subject / spatial
    virtual void setPreviewFreezeTrack(state::editing::model::FreezeTrack const& track)                            = 0;
    [[nodiscard]] virtual std::optional<core::replay::ReplaySampleTime> getEntityRenderSampleTime() const noexcept = 0;
    [[nodiscard]] virtual std::optional<core::replay::ReplaySampleTime> getCameraRenderSampleTime() const noexcept = 0;
    [[nodiscard]] virtual std::optional<keyframe::CameraRenderState>
    sampleEntityAnchor(core::replay::ReplaySampleTime const& time, std::string const& choice) const = 0;
    [[nodiscard]] virtual state::editing::model::Vec3
    clipCameraRay(state::editing::model::Vec3 const& anchor, state::editing::model::Vec3 const& target) const = 0;
    // Pins `subject` (empty is the recorder) for a person camera track; nullopt hands the subject back.
    virtual void setShotSubject(std::optional<std::string> subject) { (void)subject; }
    // Pulls an eye pose back behind the subject like vanilla F5. Default keeps the eye pose.
    [[nodiscard]] virtual keyframe::CameraRenderState thirdPersonView(keyframe::CameraRenderState const& eye) const {
        return eye;
    }
    // Republishes the session snapshot other mods read. Default is a no-op until a platform adapter owns one.
    virtual void                                            publishCompatSnapshot() const {}
    [[nodiscard]] virtual std::optional<CapturedCameraPose> captureClientCamera() const                = 0;
    [[nodiscard]] virtual OrbitCameraSnapshot               thirdPersonOrbitSnapshot() const           = 0;
    [[nodiscard]] virtual std::string                       userReplaySubjectChoice() const            = 0;
    virtual void                                            setReplaySubjectChoice(std::string choice) = 0;
    [[nodiscard]] virtual std::optional<int64_t>            resolveReplaySubjectRawId(std::string const& choice) const {
        (void)choice;
        return std::nullopt;
    }
    [[nodiscard]] virtual bool isFollowingRecordedPlayer() const noexcept                                    = 0;
    virtual void               setFollowRecordedPlayer(bool follow)                                          = 0;
    [[nodiscard]] virtual bool isFollowThirdPerson() const noexcept                                          = 0;
    virtual void               setFollowThirdPerson(bool thirdPerson)                                        = 0;
    virtual void               adjustThirdPersonOrbit(float deltaYaw, float deltaPitch, float deltaDistance) = 0;
    virtual void adjustFreeCamera(float forward, float right, float up, float deltaYaw, float deltaPitch)    = 0;
    virtual void resetThirdPersonOrbit()                                                                     = 0;
    virtual void requestParkObserver(keyframe::CameraRenderState const& pose)                                = 0;
    virtual void requestTeleportToRecordedPlayer()                                                           = 0;
    [[nodiscard]] virtual std::vector<ReplayPlayerInfo> replayPlayers() const                                = 0;
    [[nodiscard]] virtual std::vector<ReplayEntityInfo> replayEntities() const                               = 0;
    [[nodiscard]] virtual uint64_t                      entityBindingRevision() const { return 0; }

    // World environment & entity visibility
    virtual void setTimeOfDayOverride(std::optional<double> ticks) noexcept { (void)ticks; }
    virtual void setWeatherOverride(core::replay::ReplayWeatherMode mode) noexcept { (void)mode; }
    virtual void enforceReplayWorldTime(std::optional<float> partialTickOverride = std::nullopt) {
        (void)partialTickOverride;
    }
    virtual void setSolidSky(bool enabled, uint32_t color) noexcept {
        (void)enabled;
        (void)color;
    }
    virtual void
    applyEntityVisibility(state::editing::model::SceneVisibility const& visibility, uint64_t subjectGeneration) {
        (void)visibility;
        (void)subjectGeneration;
    }
    virtual void clearEntityVisibility() {}
    virtual void invalidateEntityVisibility() noexcept {}

    // Export pipeline
    [[nodiscard]] virtual bool isExportAvailable() const { return false; }
    [[nodiscard]] virtual bool isExportFormatAvailable(exporting::ExportFormat format) const {
        (void)format;
        return false;
    }
    [[nodiscard]] virtual bool                    isExportActive() const { return false; }
    [[nodiscard]] virtual exporting::ExportStatus exportStatus() const { return {}; }
    virtual void                                  setExportRendererAvailable(bool available) { (void)available; }
    [[nodiscard]] virtual bool                    startExport(
                           exporting::ExportSettings                    settings,
                           state::editing::model::EditorStateExt const& project,
                           std::optional<std::string>                   cameraFallback = std::nullopt
                       ) {
        (void)settings;
        (void)project;
        (void)cameraFallback;
        return false;
    }
    virtual void failExport(exporting::ExportError error, std::string message) {
        (void)error;
        (void)message;
    }
    virtual void               cancelExport() {}
    [[nodiscard]] virtual bool pauseExport() { return false; }
    [[nodiscard]] virtual bool resumeExport() { return false; }
    virtual void               resetExport() {}
    virtual void               tickExportBeforeClientUpdate() { tickExport(); }
    virtual void               tickExportDuringGraphics() { tickExport(); }
    virtual void               tickExport() {}

    // Export timeline. Defaults are inert so a platform without a replay world still compiles.
    [[nodiscard]] virtual std::optional<keyframe::CameraRenderState> currentCameraViewpoint() const noexcept {
        return std::nullopt;
    }
    [[nodiscard]] virtual std::optional<keyframe::CameraRenderState> exportCameraViewpoint() const noexcept {
        return std::nullopt;
    }
    virtual void setExportCameraViewpoint(std::optional<keyframe::CameraRenderState>) noexcept {}
    virtual void updateExportObserver(keyframe::CameraRenderState const&) {}
    virtual void setExportCompatCamera(state::editing::model::CameraKeyframeMode, std::optional<std::string>) {}
    [[nodiscard]] virtual bool beginExportTimeline(int) { return false; }
    [[nodiscard]] virtual bool beginExportCutSeek(int, bool forceSnapshot = true) {
        (void)forceSnapshot;
        return false;
    }
    [[nodiscard]] virtual ReplayExportTickState prepareExportTick(int) { return ReplayExportTickState::Unavailable; }
    [[nodiscard]] virtual bool                  finishExportTimelineInitialization() { return false; }
    virtual void                                endExportTimeline() {}
    [[nodiscard]] virtual bool                  isDimensionTransitionPending() const noexcept { return false; }
    [[nodiscard]] virtual bool                  isReadyForExport() const { return false; }

    // Preview audio & layout hook
    virtual void                setPreviewClipMuted(bool muted) noexcept { (void)muted; }
    [[nodiscard]] virtual float previewAudioVolume() const noexcept { return 1.0f; }
    [[nodiscard]] virtual bool  isPreviewAudioMuted() const noexcept { return false; }
    virtual void                updateExternalAudioPreview(
                       state::editing::model::EditorStateExt const& project,
                       long double                                  replayTick,
                       bool                                         playing,
                       bool                                         seeking,
                       bool                                         exporting,
                       float                                        masterVolume,
                       bool                                         masterMuted
                   ) {
        (void)project;
        (void)replayTick;
        (void)playing;
        (void)seeking;
        (void)exporting;
        (void)masterVolume;
        (void)masterMuted;
    }
    virtual void stopExternalAudioPreview() {}
    virtual void saveLayoutPreferences() {}
};

} // namespace playback::ports
