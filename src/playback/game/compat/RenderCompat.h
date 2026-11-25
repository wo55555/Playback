#pragma once

#include "playback/exporting/GuiScaleHooks.h"
#include "playback/generated/SdkExports.h"

#include "mc/client/game/IMinecraftGame.h"
#include "mc/deps/renderer/Camera.h"

#include <glm/mat4x4.hpp>

namespace playback::game::compat {

namespace detail {

template <class Stack>
[[nodiscard]] ::glm::mat4x4 readMatrixStackTop(Stack& stack) noexcept {
    if constexpr (requires { stack.top(); }) {
        return stack.top()._m.get();
    } else {
        return stack.getTop()._m.get();
    }
}

} // namespace detail

[[nodiscard]] inline ::glm::mat4x4 cameraViewMatrix(mce::Camera& camera) noexcept {
    return detail::readMatrixStackTop(*camera.viewMatrixStack);
}

[[nodiscard]] inline ::glm::mat4x4 cameraProjectionMatrix(mce::Camera& camera) noexcept {
#if PLAYBACK_SDK_HAS_MC_CAMERA_GET_PROJECTION_MATRIX
    return camera.getProjectionMatrix();
#else
    return detail::readMatrixStackTop(*camera.projectionMatrixStack);
#endif
}

inline void setUiSizeForExport(IMinecraftGame& game, int width, int height) {
#if PLAYBACK_SDK_HAS_MC_GAME_SET_UI_SIZE_AND_SCALE
    game.setUISizeAndScale(width, height, 0.0f);
#else
    exporting::clearForcedGuiScale();
    game.setUISize(width, height);
#endif
}

inline void restoreUiSizeFromExport(IMinecraftGame& game, int width, int height, float guiScale) {
#if PLAYBACK_SDK_HAS_MC_GAME_SET_UI_SIZE_AND_SCALE
    game.setUISizeAndScale(width, height, guiScale);
#else
    exporting::forceGuiScale(guiScale);
    game.setUISize(width, height);
#endif
}

} // namespace playback::game::compat
