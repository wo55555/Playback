#pragma once

#include "playback/core/model/SceneVisibility.h"
#include "playback/core/model/Vec3.h"
#include "playback/game/System.h"
#include <optional>

namespace playback::game {

struct ViewRotation {
    float pitch{};
    float yaw{};
    bool  valid{};
};

struct RecordingCameraSample {
    float offsetX{};
    float offsetY{};
    float offsetZ{};
    float fov{70.0f};
    bool  hasView{};
    float viewX{};
    float viewY{};
    float viewZ{};
    float viewYaw{};
    float viewPitch{};
};

struct CameraPose {
    core::model::Vec3 position{};
    float             yaw{0.0f};
    float             pitch{0.0f};
    float             roll{0.0f};
    float             fov{70.0f};
    bool              valid{false};
};

enum class CameraMode : std::uint8_t { NativeFree, Override, FollowThirdPerson, ExportDriven };

struct ScreenRect {
    float x{0.0f};
    float y{0.0f};
    float width{0.0f};
    float height{0.0f};
};

// Control visibility and camera mode never capture input. Assign each pointer on down and keep
// ownership until up or cancel. Free movement and look use live time even when replay is paused.
struct InputAuthorityState {
    bool                    showMovementControls{true};
    bool                    consumeAllInput{false};
    CameraMode              cameraMode{CameraMode::NativeFree};
    std::vector<ScreenRect> uiHitRects;
    std::vector<ScreenRect> passthroughExclusions;
};

struct WorldEnvironmentState {
    std::optional<std::int32_t>      timeOfDay;
    std::optional<float>             rainLevel;
    std::optional<float>             lightningLevel;
    bool                             hideParticles{false};
    bool                             solidSky{false};
    std::optional<core::model::Vec3> solidSkyColor;
    bool                             disableFog{false};
    bool                             stopDaylightCycle{false};
    std::optional<float>             partialTickOverride{};
    bool                             lockWeather{false};
};

struct ScreenState {
    bool        open{false};
    bool        isReplayPreview{false};
    std::string screenName;
};

struct FollowPresentationState {
    std::optional<std::int64_t> subjectActorId;
    bool                        followActive{false};
    bool                        followingRecorder{false};
    bool                        thirdPerson{false};
};

struct SubjectSkinHudState {
    std::uint64_t followedRuntimeId{0};
    bool          mirrorSkin{false};
    bool          mirrorHud{false};
};

namespace view {

// Game thread only. Copy state before returning; validate the guard and prerequisites before
// changing overrides. World overrides expire with the guard. Focus loss cancels all owned pointers.
[[nodiscard]] Status             setCameraOverride(Context&, WorldGuard guard, const CameraPose& pose);
[[nodiscard]] Status             clearCameraOverride(Context&, WorldGuard guard);
[[nodiscard]] Result<CameraPose> liveCameraPose(Context&, WorldGuard guard);
[[nodiscard]] Result<CameraPose> captureClientCamera(Context&, WorldGuard guard);
[[nodiscard]] Result<core::model::Vec3>
                          clipCameraRay(Context&, WorldGuard guard, core::model::Vec3 anchor, core::model::Vec3 target);
[[nodiscard]] Status      setObserverPosition(Context&, WorldGuard guard, const CameraPose& pose);
[[nodiscard]] Status      setThirdPerson(Context&, WorldGuard guard, bool enabled);
[[nodiscard]] Status      setFollowPresentation(Context&, WorldGuard guard, const FollowPresentationState& state);
[[nodiscard]] Status      setParticlesHidden(Context&, WorldGuard guard, bool hidden);
[[nodiscard]] Status      clearParticles(Context&, WorldGuard guard);
[[nodiscard]] Status      setParticleAgingPaused(Context&, WorldGuard guard, bool paused);
[[nodiscard]] ScreenState queryScreenState(Context&);
[[nodiscard]] Status      setScreenPreviewActive(Context&, bool active);
[[nodiscard]] Status      setEntityVisibility(Context&, WorldGuard guard, std::uint64_t runtimeId, bool visible);
[[nodiscard]] Status      clearEntityVisibility(Context&);

[[nodiscard]] Result<ViewRotation> readLocalViewRotation(Context&, WorldGuard guard);
[[nodiscard]] int                  localViewSampleRate(Context&);
[[nodiscard]] Result<std::optional<RecordingCameraSample>>
                     captureRecordingCameraSample(Context&, WorldGuard guard, const CameraPose* pinnedPose);
[[nodiscard]] Status resetRecordingCameraSampleCache(Context&);
[[nodiscard]] Status resetMovementCorrection(Context&, WorldGuard guard);
[[nodiscard]] Status setInputAuthority(Context&, const InputAuthorityState& state);
[[nodiscard]] Status releaseInputForFocusLoss(Context&);
[[nodiscard]] Status setForceHideHud(Context&, bool hidden);
[[nodiscard]] Status setSceneVisibility(Context&, WorldGuard guard, const core::model::SceneVisibility& visibility);
[[nodiscard]] Status setSubjectHidden(Context&, WorldGuard guard, std::uint64_t runtimeId, bool hidden);
[[nodiscard]] Status setObserverSkinAndHud(Context&, WorldGuard guard, const SubjectSkinHudState& state);
[[nodiscard]] Status setFirstPersonHandsVisible(Context&, WorldGuard guard, bool visible);
// Preserve the original environment on first apply; repeated restore is safe in the same session.
[[nodiscard]] Status applyWorldEnvironment(Context&, WorldGuard guard, const WorldEnvironmentState& state);
[[nodiscard]] Status restoreWorldEnvironment(Context&, WorldGuard guard);

} // namespace view
} // namespace playback::game
