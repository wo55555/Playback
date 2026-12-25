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

inline constexpr float CameraWallMargin = 0.2f;

// Measure each hit from its own corner so the offset never contributes to the pull-back distance.
template <class Point, class CastRay>
[[nodiscard]] std::optional<float> clipCameraBoxDistance(
    Point const& anchor, Point const& target, float wallMargin, CastRay&& castRay
) {
    std::optional<float> nearest;
    for (int corner = 0; corner < 8; ++corner) {
        float const x = (corner & 1) ? 0.1f : -0.1f;
        float const y = (corner & 2) ? 0.1f : -0.1f;
        float const z = (corner & 4) ? 0.1f : -0.1f;
        Point const from{anchor.x + x, anchor.y + y, anchor.z + z};
        Point const to{target.x + x, target.y + y, target.z + z};
        if (auto const hit = castRay(from, to)) {
            float const dx = hit->x - from.x;
            float const dy = hit->y - from.y;
            float const dz = hit->z - from.z;
            float const d  = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (std::isfinite(d) && (!nearest || d < *nearest)) nearest = d;
        }
    }
    if (nearest) *nearest = std::max(0.0f, *nearest - wallMargin);
    return nearest;
}

template <class Point>
[[nodiscard]] Point clippedCameraPosition(
    Point const& anchor, Point const& target, float distance, std::optional<float> clipped
) {
    if (!clipped || *clipped >= distance) return target;
    float const scale = *clipped / distance;
    return {
        anchor.x + (target.x - anchor.x) * scale,
        anchor.y + (target.y - anchor.y) * scale,
        anchor.z + (target.z - anchor.z) * scale
    };
}

// First camera-blocking point along the segment, or nullopt when nothing blocks it.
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
