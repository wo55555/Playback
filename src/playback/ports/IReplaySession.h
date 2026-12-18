#pragma once

#include "playback/core/format/ReplayCompatibility.h"
#include "playback/core/model/CameraKeyframeMode.h"
#include "playback/core/model/FreezeTrack.h"
#include "playback/core/model/SceneVisibility.h"
#include "playback/core/model/Vec3.h"
#include "playback/core/replay/ReplaySampleTime.h"
#include "playback/core/replay/ReplayWeatherMode.h"
#include "playback/exporting/ExportTypes.h"
#include "playback/keyframe/CameraRenderState.h"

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
    core::model::Vec3 offset{};
    float             distance{4.0f};
    float             yaw{0.0f};
    float             pitch{15.0f};
    float             fov{70.0f};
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
    [[nodiscard]] virtual bool                  start(std::filesystem::path const& filePath)           = 0;
    virtual void                                requestStop()                                          = 0;
    [[nodiscard]] virtual bool                  requestReloadCurrentReplay(int restoreTick)            = 0;
    [[nodiscard]] virtual bool                  isActive() const noexcept                              = 0;
    [[nodiscard]] virtual bool                  hasJoinedReplayWorld() const noexcept                  = 0;
    [[nodiscard]] virtual bool                  isReplayWorldReady() const                             = 0;
    [[nodiscard]] virtual bool                  hasPendingReload() const noexcept                      = 0;
    [[nodiscard]] virtual std::filesystem::path getReplayFilePath() const                              = 0;
    [[nodiscard]] virtual bool                  replayHasServerResourcePacks() const noexcept          = 0;
    [[nodiscard]] virtual bool                  loadedWithServerResourcePacksDisabled() const noexcept = 0;
    [[nodiscard]] virtual std::string           recordedGameVersion() const                            = 0;
    [[nodiscard]] virtual core::format::ReplayCompatibilityReport compatibilityReport() const          = 0;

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
    virtual void setPreviewFreezeTrack(core::model::FreezeTrack const& track)                                      = 0;
    [[nodiscard]] virtual std::optional<core::replay::ReplaySampleTime> getEntityRenderSampleTime() const noexcept = 0;
    [[nodiscard]] virtual std::optional<core::replay::ReplaySampleTime> getCameraRenderSampleTime() const noexcept = 0;
    [[nodiscard]] virtual std::optional<keyframe::CameraRenderState>
    sampleEntityAnchor(core::replay::ReplaySampleTime const& time, std::string const& choice) const = 0;
    [[nodiscard]] virtual core::model::Vec3
    clipCameraRay(core::model::Vec3 const& anchor, core::model::Vec3 const& target) const = 0;
    // Pins `subject` (empty is the recorder) for a person camera track; nullopt hands the subject back.
    virtual void setShotSubject(std::optional<std::string> subject) = 0;
    // Pulls an eye pose back behind the subject like vanilla F5.
    [[nodiscard]] virtual keyframe::CameraRenderState thirdPersonView(keyframe::CameraRenderState const& eye) const = 0;
    // Republishes the session snapshot other mods read.
    virtual void                                            publishCompatSnapshot() const                   = 0;
    [[nodiscard]] virtual std::optional<CapturedCameraPose> captureClientCamera() const                     = 0;
    [[nodiscard]] virtual OrbitCameraSnapshot               thirdPersonOrbitSnapshot() const                = 0;
    [[nodiscard]] virtual std::string                       userReplaySubjectChoice() const                 = 0;
    virtual void                                            setReplaySubjectChoice(std::string choice)      = 0;
    [[nodiscard]] virtual std::optional<int64_t> resolveReplaySubjectRawId(std::string const& choice) const = 0;
    [[nodiscard]] virtual bool                   isFollowingRecordedPlayer() const noexcept                 = 0;
    virtual void                                 setFollowRecordedPlayer(bool follow)                       = 0;
    [[nodiscard]] virtual bool                   isFollowThirdPerson() const noexcept                       = 0;
    virtual void                                 setFollowThirdPerson(bool thirdPerson)                     = 0;
    virtual void adjustThirdPersonOrbit(float deltaYaw, float deltaPitch, float deltaDistance)              = 0;
    virtual void adjustFreeCamera(float forward, float right, float up, float deltaYaw, float deltaPitch)   = 0;
    virtual void resetThirdPersonOrbit()                                                                    = 0;
    virtual void requestParkObserver(keyframe::CameraRenderState const& pose)                               = 0;
    virtual void requestTeleportToRecordedPlayer()                                                          = 0;
    [[nodiscard]] virtual std::vector<ReplayPlayerInfo> replayPlayers() const                               = 0;
    [[nodiscard]] virtual std::vector<ReplayEntityInfo> replayEntities() const                              = 0;
    [[nodiscard]] virtual uint64_t                      entityBindingRevision() const                       = 0;

    // World environment & entity visibility
    virtual void setTimeOfDayOverride(std::optional<double> ticks) noexcept                                        = 0;
    virtual void setWeatherOverride(core::replay::ReplayWeatherMode mode) noexcept                                 = 0;
    virtual void enforceReplayWorldTime(std::optional<float> partialTickOverride = std::nullopt)                   = 0;
    virtual void setSolidSky(bool enabled, uint32_t color) noexcept                                                = 0;
    virtual void applyEntityVisibility(core::model::SceneVisibility const& visibility, uint64_t subjectGeneration) = 0;
    virtual void clearEntityVisibility()                                                                           = 0;
    virtual void invalidateEntityVisibility() noexcept                                                             = 0;

    // Export pipeline
    [[nodiscard]] virtual bool                    isExportAvailable() const                                     = 0;
    [[nodiscard]] virtual bool                    isExportFormatAvailable(exporting::ExportFormat format) const = 0;
    [[nodiscard]] virtual bool                    isExportActive() const                                        = 0;
    [[nodiscard]] virtual exporting::ExportStatus exportStatus() const                                          = 0;
    virtual void                                  setExportRendererAvailable(bool available)                    = 0;
    [[nodiscard]] virtual bool                    startExport(
                           exporting::ExportSettings                    settings,
                           state::editing::model::EditorStateExt const& project,
                           std::optional<std::string>                   cameraFallback = std::nullopt
                       )                                                                     = 0;
    virtual void               failExport(exporting::ExportError error, std::string message) = 0;
    virtual void               cancelExport()                                                = 0;
    [[nodiscard]] virtual bool pauseExport()                                                 = 0;
    [[nodiscard]] virtual bool resumeExport()                                                = 0;
    virtual void               resetExport()                                                 = 0;
    virtual void               tickExportBeforeClientUpdate()                                = 0;
    virtual void               tickExportDuringGraphics()                                    = 0;
    virtual void               tickExport()                                                  = 0;

    // Export timeline
    [[nodiscard]] virtual std::optional<keyframe::CameraRenderState> currentCameraViewpoint() const noexcept      = 0;
    [[nodiscard]] virtual std::optional<keyframe::CameraRenderState> exportCameraViewpoint() const noexcept       = 0;
    virtual void               setExportCameraViewpoint(std::optional<keyframe::CameraRenderState>) noexcept      = 0;
    virtual void               updateExportObserver(keyframe::CameraRenderState const&)                           = 0;
    virtual void               setExportCompatCamera(core::model::CameraKeyframeMode, std::optional<std::string>) = 0;
    [[nodiscard]] virtual bool beginExportTimeline(int)                                                           = 0;
    [[nodiscard]] virtual bool beginExportCutSeek(int, bool forceSnapshot = true)                                 = 0;
    [[nodiscard]] virtual ReplayExportTickState prepareExportTick(int)                                            = 0;
    [[nodiscard]] virtual bool                  finishExportTimelineInitialization()                              = 0;
    virtual void                                endExportTimeline()                                               = 0;
    [[nodiscard]] virtual bool                  isDimensionTransitionPending() const noexcept                     = 0;
    [[nodiscard]] virtual bool                  isReadyForExport() const                                          = 0;

    // Preview audio & layout hook
    virtual void                setPreviewClipMuted(bool muted) noexcept = 0;
    [[nodiscard]] virtual float previewAudioVolume() const noexcept      = 0;
    [[nodiscard]] virtual bool  isPreviewAudioMuted() const noexcept     = 0;
    virtual void                updateExternalAudioPreview(
                       state::editing::model::EditorStateExt const& project,
                       long double                                  replayTick,
                       bool                                         playing,
                       bool                                         seeking,
                       bool                                         exporting,
                       float                                        masterVolume,
                       bool                                         masterMuted
                   )                        = 0;
    virtual void stopExternalAudioPreview() = 0;
    virtual void saveLayoutPreferences()    = 0;
};

} // namespace playback::ports
