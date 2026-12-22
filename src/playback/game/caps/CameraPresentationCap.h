#pragma once
#include "playback/game/System.h"
#include "playback/core/model/SceneVisibility.h"
#include "playback/core/recording/CaptureValues.h"

namespace playback::core::replay {
enum class ReplayWeatherMode : std::uint8_t;
}

namespace playback::game {
using CameraPose = core::recording::CameraPose;
using PlayerPose = core::recording::LivePoseSample;
enum class CameraMode : std::uint8_t { NativeFree, Override, FollowThirdPerson, ExportDriven };
enum class ClearCameraMode : std::uint8_t {
    ParkAtPose = 0,
    PreserveLiveUserInput,
    RestoreAndCancel,
};
struct CameraState {
    CameraMode mode{CameraMode::NativeFree};
    std::optional<CameraPose> pose;
    bool thirdPerson{};
    ClearCameraMode clearMode{ClearCameraMode::ParkAtPose};
};
struct ObserverState {
    std::optional<std::int64_t> subjectActorId;
    std::uint64_t followedRuntimeId{};
    bool followActive{}, followingRecorder{}, mirrorSkin{}, mirrorHud{};
};
struct VisibilityState {
    core::model::SceneVisibility scene;
    std::vector<std::uint64_t> hiddenRuntimeIds;
    bool hideSubject{}, hideHud{}, firstPersonHandsVisible{true}, pauseParticleAging{}, screenPreview{};
};
struct EnvironmentState {
    std::optional<std::int32_t> timeOfDay;
    std::optional<float> rainLevel, lightningLevel, partialTickOverride;
    std::optional<core::model::Vec3> solidSkyColor;
    bool disableFog{}, stopDaylightCycle{}, lockWeather{};
    core::replay::ReplayWeatherMode weatherMode{}; // Recorded
};
struct Presentation {
    CameraState camera;
    ObserverState observer;
    VisibilityState visibility;
    EnvironmentState environment;
};
struct RenderedCamera {
    CameraPose pose;
    std::optional<CameraPose> sleepingView;
    bool foreignCamera{};
    std::uint64_t frameIndex{};
};
struct ScreenRect { float x{}, y{}, width{}, height{}; };
struct InputAuthorityState {
    bool showMovementControls{true}, consumeAllInput{}, focused{true};
    CameraMode cameraMode{CameraMode::NativeFree};
    std::vector<ScreenRect> uiHitRects, passthroughExclusions;
};
namespace view {
[[nodiscard]] Status applyPresentation(Context&, WorldGuard, Presentation const&);
[[nodiscard]] Result<PlayerPose> readPlayerPose(Context&, WorldGuard);
[[nodiscard]] Result<RenderedCamera> readRenderedCamera(Context&, WorldGuard);
[[nodiscard]] Result<float> readRenderedFov(Context&, WorldGuard, std::uint64_t frameIndex);
[[nodiscard]] Status setObserverFeet(Context&, WorldGuard, core::model::Vec3 feet, float yaw, float pitch);
[[nodiscard]] Result<Ticket> setServerObserverFeet(Context&, WorldGuard, core::model::Vec3 feet, float yaw,
                                                 float pitch, std::function<void(Status)> completion);
[[nodiscard]] Status resetMovementCorrection(Context&, WorldGuard);
[[nodiscard]] Status setInputAuthority(Context&, InputAuthorityState const&);
[[nodiscard]] Status clearParticles(Context&, WorldGuard);
}
}
