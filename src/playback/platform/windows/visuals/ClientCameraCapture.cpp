#include "playback/visuals/ClientCameraCapture.h"

#include "playback/core/camera/CameraBasisMath.h"
#include "playback/platform/windows/game/Services.h"
#include "playback/platform/windows/replay/WindowsReplayHookBridge.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/client/renderer/game/LevelRenderer.h"
#include "mc/client/renderer/game/LevelRendererCamera.h"
#include "mc/client/renderer/game/LevelRendererPlayer.h"
#include "mc/deps/core/math/Matrix.h"
#include "mc/deps/ecs/gamerefs_entity/GameRefsEntity.h"
#include "mc/deps/minecraft_camera/CameraRegistry.h"
#include "mc/deps/minecraft_camera/components/CameraComponent.h"
#include "mc/deps/renderer/Camera.h"
#include "mc/world/actor/Actor.h"

#include <cmath>

namespace playback::visuals {

namespace {

std::optional<core::camera::CameraBasis> basisFromCamera(::mce::Camera const& camera) {
    if (auto basis = core::camera::basisFromAxes(camera.mRight.get(), camera.mUp.get(), camera.mForward.get())) {
        return basis;
    }
    return core::camera::basisFromInverseView(camera.mInverseViewMatrix.get());
}

Actor* resolveCameraActor(ClientInstance& client) {
    if (auto* actor = client.getCameraActor()) return actor;
    if (auto* bridge = replay::tryActiveReplayHookBridge()) {
        if (auto* actor = bridge->getReplayPlayer()) return actor;
    }
    return client.getLocalPlayer();
}

MinecraftCamera::CameraComponent* resolveGameCamera(ClientInstance& client) {
    auto registry = client.getCameraRegistry();
    if (!registry) return nullptr;
    auto& gameCamera = registry->mGameCamera.get();
    if (!gameCamera) return nullptr;
    return gameCamera->tryGetComponent<MinecraftCamera::CameraComponent>().as_ptr();
}

} // namespace

std::optional<keyframe::CameraRenderState> captureClientCamera() noexcept {
    auto client = playback::game::clientInstance();
    if (!client) return std::nullopt;

    auto* actor = resolveCameraActor(*client);

    auto const* camera = static_cast<mce::Camera const*>(nullptr);
    if (auto* renderer = client->getLevelRenderer()) {
        auto const& playerRenderer = renderer->mLevelRendererPlayer.get();
        if (playerRenderer) camera = &playerRenderer->mWorldSpaceCamera.get();
    }
    if (!camera || !core::camera::isValidCameraBasis(camera->mRight.get(), camera->mUp.get(), camera->mForward.get())) {
        camera = &client->getCamera();
    }

    auto const* gameCamera = resolveGameCamera(*client);
    auto const  position   = gameCamera && core::camera::isFiniteVec3(gameCamera->mPosition.get())
                               ? gameCamera->mPosition.get()
                               : camera->mPosition.get();
    if (!core::camera::isFiniteVec3(position)) return std::nullopt;

    float const fov = gameCamera && std::isfinite(gameCamera->mFieldOfView) && gameCamera->mFieldOfView > 0.0f
                        ? core::camera::cameraFovDegrees(gameCamera->mFieldOfView)
                        : core::camera::cameraFovDegrees(camera->mFov);

    std::optional<core::camera::CameraBasis> basis;
    if (gameCamera) {
        basis = core::camera::basisFromOrientation(gameCamera->mOrientation.get());
        if (!basis) basis = core::camera::basisFromModelView(gameCamera->mSavedModelView->_m.get());
    }
    if (!basis) basis = basisFromCamera(*camera);

    float yaw{};
    float pitch{};
    float roll{};
    if (basis) {
        auto const angles = core::camera::anglesFromBasis(*basis);
        yaw               = angles.yaw;
        pitch             = angles.pitch;
        roll              = angles.roll;
    } else {
        if (!actor) return std::nullopt;
        auto const rotation = actor->getRotation();
        if (!std::isfinite(rotation.x) || !std::isfinite(rotation.y)) return std::nullopt;
        yaw   = rotation.y;
        pitch = rotation.x;
    }

    return keyframe::CameraRenderState{position.x, position.y, position.z, yaw, pitch, roll, fov};
}

} // namespace playback::visuals
