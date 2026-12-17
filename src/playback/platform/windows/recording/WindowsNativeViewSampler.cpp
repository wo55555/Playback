#include "WindowsNativeViewSampler.h"

#include "playback/configuration/Config.h"
#include "playback/platform/windows/game/Services.h"
#include "playback/ports/PlatformHost.h"
#include "playback/visuals/ClientCameraCapture.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/entity/components/VanillaOffsetComponent.h"
#include "mc/entity/systems/VanillaOffsetSystem.h"

#include <atomic>
#include <cmath>

namespace playback::platform::windows::recording {
namespace {
std::atomic<float> renderedFov{70.0f};
} // namespace

void WindowsNativeViewSampler::publishRenderedFov(float fov) noexcept {
    if (std::isfinite(fov) && fov > 1.0f && fov < 179.0f) {
        renderedFov.store(fov, std::memory_order_relaxed);
    }
}

float WindowsNativeViewSampler::latestRenderedFov() noexcept { return renderedFov.load(std::memory_order_relaxed); }

ports::RecordingViewRotation WindowsNativeViewSampler::readLocalViewRotation() const {
    auto const client      = playback::game::clientInstance();
    auto*      localPlayer = client ? client->getLocalPlayer() : nullptr;
    if (!localPlayer) return {};

    auto const rotation = localPlayer->getRotation();
    if (!std::isfinite(rotation.x) || !std::isfinite(rotation.y)) return {};
    return {rotation.x, rotation.y, true};
}

int WindowsNativeViewSampler::localViewSampleRate() const noexcept {
    int const rate =
        ports::platformHost().withConfigLock([](auto const& cfg) { return cfg.record.localPlayerUpdatesPerSecond; });
    return configuration::clampLocalPlayerUpdatesPerSecond(rate);
}

std::optional<ports::RecordingCameraSample>
WindowsNativeViewSampler::captureCameraSample(ports::LivePose const* /*pinnedPose*/) const {
    auto const client      = playback::game::clientInstance();
    auto*      localPlayer = client ? client->getLocalPlayer() : nullptr;
    if (!localPlayer) return std::nullopt;

    ports::RecordingCameraSample sample{};
    sample.fov = latestRenderedFov();
    if (localPlayer->getEntityContext().hasComponent<VanillaOffsetComponent>()) {
        auto const position = localPlayer->getPosition();
        auto const camera   = VanillaOffsetSystem::getCameraPosition(*localPlayer, 1.0f);
        sample.offsetX      = camera.x - position.x;
        sample.offsetY      = camera.y - position.y;
        sample.offsetZ      = camera.z - position.z;
    }

    auto*      cameraActor   = client->getCameraActor();
    bool const foreignCamera = cameraActor && cameraActor != localPlayer;
    if (localPlayer->isSleeping() && !foreignCamera) {
        if (auto const view = visuals::captureClientCamera()) {
            sample.hasView   = true;
            sample.viewX     = view->x;
            sample.viewY     = view->y;
            sample.viewZ     = view->z;
            sample.viewYaw   = view->yaw;
            sample.viewPitch = view->pitch;
        }
    }
    return sample;
}

} // namespace playback::platform::windows::recording
