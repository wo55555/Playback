#pragma once

#include "playback/core/replay/EntityPoseInterpolation.h"
#include "playback/keyframe/CameraRenderState.h"

#include <optional>

namespace playback::core::keyframe {

// The recorded player's eye view from an already sampled pose and FOV, or empty when the pose is unusable.
// Position is already the eye position; a usable FOV carries the spyglass zoom, otherwise the view falls back to 70.
[[nodiscard]] std::optional<::playback::keyframe::CameraRenderState>
recordedPlayerViewFromSubject(std::optional<replay::EntityRenderPose> const& pose, std::optional<float> const& fov);

} // namespace playback::core::keyframe
