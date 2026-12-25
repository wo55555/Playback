#pragma once

#include "playback/keyframe/CameraRenderState.h"

#include <optional>

namespace playback::visuals {

[[nodiscard]] std::optional<keyframe::CameraRenderState> captureClientCamera() noexcept;

} // namespace playback::visuals
