#pragma once

#include "playback/game/caps/CameraPresentationCap.h"

namespace playback::core::replay {

struct CameraClearContext {
    bool userTakeoverActive{false};
    bool teardownOrReset{false};
};

[[nodiscard]] constexpr game::ClearCameraMode resolveCameraClearMode(CameraClearContext const& ctx) noexcept {
    if (ctx.teardownOrReset) return game::ClearCameraMode::RestoreAndCancel;
    if (ctx.userTakeoverActive) return game::ClearCameraMode::PreserveLiveUserInput;
    return game::ClearCameraMode::ParkAtPose;
}

} // namespace playback::core::replay
