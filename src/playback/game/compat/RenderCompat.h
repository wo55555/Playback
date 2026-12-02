#pragma once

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

[[nodiscard]] ::glm::mat4x4 cameraProjectionMatrix(mce::Camera& camera) noexcept;

void setUiSizeForExport(IMinecraftGame& game, int width, int height);
void restoreUiSizeFromExport(IMinecraftGame& game, int width, int height, float guiScale);

} // namespace playback::game::compat
