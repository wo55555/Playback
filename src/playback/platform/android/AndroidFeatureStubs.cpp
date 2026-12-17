#include "playback/editor/graphics/CameraRenderHooks.h"
#include "playback/editor/graphics/SeekFreezeHooks.h"
#include "playback/exporting/OfflineRenderTimeHooks.h"
#include "playback/platform/android/runtime/AndroidGameRuntime.h"
#include "playback/ports/PlatformHost.h"
#include "playback/screen/RecordControlsHooks.h"
#include "playback/visuals/ClientCameraCapture.h"
#include "playback/visuals/ReplayContainerKeepOpenHook.h"
#include "playback/visuals/ReplayEntityVisibility.h"
#include "playback/visuals/ReplayHudVisibility.h"
#include "playback/visuals/ReplayWorldEnvHooks.h"
#include "playback/visuals/ReplayWorldEnvState.h"

#include <utility>

namespace playback::editor::graphics {

// --- CameraRenderHooks.h ---

bool hookCameraRender(bool enable) {
    return platform::android::AndroidGameRuntime::instance().setCameraRenderEnabled(enable);
}

bool isCameraRenderInstalled() { return platform::android::AndroidGameRuntime::instance().isCameraRenderInstalled(); }

bool isCameraRenderHooked() noexcept { return false; }

std::optional<keyframe::CameraRenderState> currentRendererCameraState() {
    if (auto state = platform::android::AndroidGameRuntime::instance().currentRendererCameraState()) {
        return state;
    }
    return visuals::captureClientCamera();
}

std::optional<RenderCameraProjection> currentRenderCameraProjection() {
    return platform::android::AndroidGameRuntime::instance().currentRenderCameraProjection();
}

void useSubmittedCameraProjection() {
    platform::android::AndroidGameRuntime::instance().useSubmittedCameraProjection();
}

// --- SeekFreezeHooks.h ---

bool hookSeekFreeze(bool enable) {
    return platform::android::AndroidGameRuntime::instance().setSeekFreezeEnabled(enable);
}

bool isSeekDisplayFrozen() noexcept { return platform::android::AndroidGameRuntime::instance().isSeekDisplayFrozen(); }

bool isSeekFreezeHooked() noexcept { return platform::android::AndroidGameRuntime::instance().isSeekFreezeHooked(); }

} // namespace playback::editor::graphics

namespace playback::screen {

// --- RecordControlsHooks.h ---

void hookRecordControls(bool enable) {
    platform::android::AndroidGameRuntime::instance().setRecordControlsEnabled(enable);
}

} // namespace playback::screen

namespace playback::exporting {

// --- OfflineRenderTimeHooks.h ---

void beginOfflineRenderTime() { platform::android::AndroidGameRuntime::instance().beginOfflineRenderTime(); }

void endOfflineRenderTime() { platform::android::AndroidGameRuntime::instance().endOfflineRenderTime(); }

void advanceOfflineRenderTime(OfflineRenderClockKind kind, float deltaTicks, bool firstRender) {
    platform::android::AndroidGameRuntime::instance().advanceOfflineRenderTime(kind, deltaTicks, firstRender);
}

void finishOfflineRenderTime() { platform::android::AndroidGameRuntime::instance().finishOfflineRenderTime(); }

void advanceOfflineRenderTimeForNativeFrame() {
    platform::android::AndroidGameRuntime::instance().advanceOfflineRenderTimeForNativeFrame();
}

void releaseOfflineRenderTimeHooks() {
    platform::android::AndroidGameRuntime::instance().releaseOfflineRenderTimeHooks();
}

} // namespace playback::exporting

namespace playback::visuals {

// --- ReplayContainerKeepOpenHook.h ---

bool containerKeepOpen::isInstalled() noexcept {
    return platform::android::AndroidGameRuntime::instance().isContainerKeepOpenInstalled();
}

bool containerKeepOpen::isAvailable() noexcept {
    return platform::android::AndroidGameRuntime::instance().isContainerKeepOpenAvailable();
}

bool setReplayContainerKeepOpen(bool enable) {
    return platform::android::AndroidGameRuntime::instance().setContainerKeepOpen(enable);
}

bool tryUnhookReplayContainerKeepOpen() { return true; }

void releaseReplayContainerKeepOpen() { platform::android::AndroidGameRuntime::instance().releaseContainerKeepOpen(); }

uint64_t replayContainerKeepOpenOverrides() {
    return platform::android::AndroidGameRuntime::instance().containerKeepOpenOverrides();
}

// --- ClientCameraCapture.h ---

std::optional<keyframe::CameraRenderState> captureClientCamera() noexcept {
    auto const pose = platform::android::AndroidGameRuntime::instance().readLivePose();
    if (!pose.valid) {
        return std::nullopt;
    }
    return keyframe::CameraRenderState{
        pose.x,
        pose.y,
        pose.z,
        pose.yaw,
        pose.pitch,
        0.0f,
        pose.fov > 1.0f ? pose.fov : 70.0f,
    };
}

// --- ReplayEntityVisibility.h ---

[[nodiscard]] bool tryHookReplayEntityVisibility(bool enable) {
    if (!enable) {
        clearEntityVisibility();
    }
    auto& runtime = platform::android::AndroidGameRuntime::instance();
    return runtime.setEntityRenderHooksEnabled(enable) && (!enable || runtime.isSubjectHidingInstalled());
}

void hookReplayEntityVisibility(bool enable) {
    if (!tryHookReplayEntityVisibility(enable)) {
        ports::logWarn("Android: failed to set entity visibility hooks (enable={})", enable);
    }
}

void setEntityVisibility(EntityVisibilitySnapshot snapshot) {
    platform::android::AndroidGameRuntime::instance().setEntityVisibility(std::move(snapshot));
}

void clearEntityVisibility() { platform::android::AndroidGameRuntime::instance().clearEntityVisibility(); }

bool areReplayParticlesHidden() noexcept {
    return platform::android::AndroidGameRuntime::instance().areReplayParticlesHidden();
}

bool isReplayParticleHideHooked() noexcept { return false; }

// --- ReplayHudVisibility.h ---

void hookReplayHudVisibility(bool enable) {
    platform::android::AndroidGameRuntime::instance().setHudVisibilityEnabled(enable);
}

// --- ReplayWorldEnvHooks.h ---

bool hookReplayWorldEnv(bool enable) {
    if (!enable) {
        (void)platform::android::AndroidGameRuntime::instance().setSolidSkyEnabled(false);
        setReplaySolidSkyHooksReady(false);
        setReplayWorldEnvActive(false);
        return true;
    }
    bool const solidSkyOk = platform::android::AndroidGameRuntime::instance().setSolidSkyEnabled(true);
    setReplaySolidSkyHooksReady(solidSkyOk);
    return platform::android::AndroidGameRuntime::instance().isWorldEnvHooked();
}

} // namespace playback::visuals
