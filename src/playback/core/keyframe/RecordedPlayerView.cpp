#include "playback/core/keyframe/RecordedPlayerView.h"

#include <cmath>

namespace playback::core::keyframe {

std::optional<::playback::keyframe::CameraRenderState>
recordedPlayerViewFromSubject(std::optional<replay::EntityRenderPose> const& pose, std::optional<float> const& fov) {
    if (!pose) return std::nullopt;
    auto const& position = pose->position;
    if (!std::isfinite(position.x) || !std::isfinite(position.y) || !std::isfinite(position.z)
        || !std::isfinite(pose->yaw) || !std::isfinite(pose->pitch)
        || (position.x == 0.0f && position.y == 0.0f && position.z == 0.0f)) {
        return std::nullopt;
    }
    return ::playback::keyframe::CameraRenderState{
        position.x,
        position.y,
        position.z,
        pose->yaw,
        pose->pitch,
        0.0f,
        fov && *fov > 1.0f && *fov < 179.0f ? *fov : 70.0f,
    };
}

} // namespace playback::core::keyframe
