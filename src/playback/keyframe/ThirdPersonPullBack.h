#pragma once

#include "CameraRenderState.h"

#include <algorithm>
#include <cmath>
#include <optional>

namespace playback::keyframe {

struct ThirdPersonClipHit {
    float x{};
    float y{};
    float z{};
};

// Distance from the eye to the first camera-blocking block along the segment, or nullopt when nothing blocks it.
// The callback receives the eye and the point `distance` back along the view ray.
using ThirdPersonClip =
    std::optional<ThirdPersonClipHit> (*)(CameraRenderState const& eye, CameraRenderState const& target, void* user);

// Vanilla third person: step back along the view ray from the eyes and stop short of the first blocking block.
// `clip` may be null, which leaves the camera the full distance behind the eye.
[[nodiscard]] inline CameraRenderState thirdPersonFollowPose(
    CameraRenderState const& eye,
    ThirdPersonClip          clip,
    void*                    clipUser   = nullptr,
    float                    distance   = 4.0f,
    float                    wallMargin = 0.2f
) noexcept {
    constexpr float DegToRadians = 0.017453292519943295f;
    float const     yaw          = eye.yaw * DegToRadians;
    float const     pitch        = eye.pitch * DegToRadians;
    // Opposite of the view direction {-sin(yaw)cos(pitch), -sin(pitch), cos(yaw)cos(pitch)}.
    float const backX = std::sin(yaw) * std::cos(pitch);
    float const backY = std::sin(pitch);
    float const backZ = -std::cos(yaw) * std::cos(pitch);

    CameraRenderState target = eye;
    target.x                 = eye.x + backX * distance;
    target.y                 = eye.y + backY * distance;
    target.z                 = eye.z + backZ * distance;

    float clipped = distance;
    if (clip) {
        if (auto const hit = clip(eye, target, clipUser)) {
            float const dx = hit->x - eye.x;
            float const dy = hit->y - eye.y;
            float const dz = hit->z - eye.z;
            clipped        = std::clamp(std::sqrt(dx * dx + dy * dy + dz * dz) - wallMargin, 0.0f, distance);
        }
    }

    CameraRenderState pose = eye;
    pose.x                 = eye.x + backX * clipped;
    pose.y                 = eye.y + backY * clipped;
    pose.z                 = eye.z + backZ * clipped;
    return pose;
}

} // namespace playback::keyframe
