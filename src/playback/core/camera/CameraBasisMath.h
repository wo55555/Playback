#pragma once

#include "playback/keyframe/CameraRenderState.h"

#include <glm/mat4x4.hpp>
#include <glm/vec3.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <optional>

namespace playback::core::camera {

inline constexpr float kPlayerEyeHeight       = 1.62f;
inline constexpr float kDefaultMobEyeHeight   = 1.50f;
inline constexpr float kRadiansPerDegree      = std::numbers::pi_v<float> / 180.0f;
inline constexpr float kMinCameraPitchDegrees = -89.9f;
inline constexpr float kMaxCameraPitchDegrees = 89.9f;
inline constexpr float kDefaultCameraFov      = 70.0f;
inline constexpr float kMinRuntimeCameraFov   = 5.0f;
inline constexpr float kMaxRuntimeCameraFov   = 130.0f;

[[nodiscard]] constexpr float touchLookDegreesPerPixel(float dpiScale) noexcept {
    return 0.28f / (dpiScale > 1.0f ? dpiScale : 1.0f);
}

struct CameraBasis {
    glm::vec3 right{};
    glm::vec3 up{};
    glm::vec3 forward{};
};

[[nodiscard]] inline bool isValidCameraFov(float fov) noexcept {
    return std::isfinite(fov) && fov > 1.0f && fov < 179.0f;
}

[[nodiscard]] inline float sanitizeCameraPitch(float pitch, float fallback = 0.0f) noexcept {
    float const safe = std::isfinite(pitch) ? pitch : (std::isfinite(fallback) ? fallback : 0.0f);
    return std::clamp(safe, kMinCameraPitchDegrees, kMaxCameraPitchDegrees);
}

[[nodiscard]] inline float sanitizeCameraFov(float fov, float fallback = kDefaultCameraFov) noexcept {
    if (isValidCameraFov(fov)) {
        return fov;
    }
    return isValidCameraFov(fallback) ? fallback : kDefaultCameraFov;
}

[[nodiscard]] inline std::optional<float> clampRuntimeCameraFov(float fov) noexcept {
    if (!std::isfinite(fov) || fov <= 0.0f) {
        return std::nullopt;
    }
    return std::clamp(fov, kMinRuntimeCameraFov, kMaxRuntimeCameraFov);
}

struct SanitizedCameraOverride {
    float x{0.0f};
    float y{0.0f};
    float z{0.0f};
    float yaw{0.0f};
    float pitch{0.0f};
    float fov{kDefaultCameraFov};
};

[[nodiscard]] inline std::optional<SanitizedCameraOverride>
sanitizeCameraOverridePose(float x, float y, float z, float yaw, float pitch, float fov) noexcept {
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z) || !std::isfinite(yaw) || !std::isfinite(pitch)) {
        return std::nullopt;
    }
    return SanitizedCameraOverride{
        x,
        y,
        z,
        yaw,
        sanitizeCameraPitch(pitch),
        sanitizeCameraFov(fov, kDefaultCameraFov),
    };
}

[[nodiscard]] inline bool isFiniteCameraState(keyframe::CameraRenderState const& state) noexcept {
    return std::isfinite(state.x) && std::isfinite(state.y) && std::isfinite(state.z) && std::isfinite(state.yaw)
        && std::isfinite(state.pitch) && std::isfinite(state.roll) && isValidCameraFov(state.fov);
}

[[nodiscard]] inline bool isFiniteVec3(glm::vec3 const& v) noexcept {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

// Recorder placeholder height range used when a snapshot did not store its own.
inline constexpr float kFallbackDimensionMinHeight = -64.0f;
inline constexpr float kFallbackDimensionMaxHeight = 320.0f;

// A snapshot position is usable only when it is finite and inside the dimension's own height range.
// An unset range falls back to the recorder placeholder. PC never treats that placeholder as a pose.
[[nodiscard]] inline bool
snapshotPoseIsPlausible(float x, float y, float z, float minHeight, float maxHeight) noexcept {
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) {
        return false;
    }
    float const lo = std::isfinite(minHeight) ? minHeight : kFallbackDimensionMinHeight;
    float const hi = std::isfinite(maxHeight) ? maxHeight : kFallbackDimensionMaxHeight;
    if (!(lo < hi)) {
        return y >= kFallbackDimensionMinHeight && y <= kFallbackDimensionMaxHeight;
    }
    return y >= lo && y <= hi;
}

[[nodiscard]] inline bool snapshotPoseIsPlausible(float x, float y, float z) noexcept {
    return snapshotPoseIsPlausible(x, y, z, kFallbackDimensionMinHeight, kFallbackDimensionMaxHeight);
}

[[nodiscard]] inline float dotVec3(glm::vec3 const& left, glm::vec3 const& right) noexcept {
    return left.x * right.x + left.y * right.y + left.z * right.z;
}

[[nodiscard]] inline glm::vec3 normalizeVec3(glm::vec3 v) noexcept {
    float const length = std::sqrt(dotVec3(v, v));
    if (!std::isfinite(length) || length <= 0.0001f) return {};
    return v / length;
}

// Left-handed Bedrock convention: yaw=0 faces +Z, right=-X; pitch rotates around X; roll around forward.
[[nodiscard]] inline CameraBasis basisFromState(keyframe::CameraRenderState const& state) noexcept {
    float const yawRadians   = state.yaw * kRadiansPerDegree;
    float const pitchRadians = state.pitch * kRadiansPerDegree;
    float const sinYaw       = std::sin(yawRadians);
    float const cosYaw       = std::cos(yawRadians);
    float const sinPitch     = std::sin(pitchRadians);
    float const cosPitch     = std::cos(pitchRadians);

    CameraBasis result{
        {-cosYaw,            0.0f,      -sinYaw          },
        {-sinYaw * sinPitch, cosPitch,  cosYaw * sinPitch},
        {-sinYaw * cosPitch, -sinPitch, cosYaw * cosPitch},
    };

    float const rollRadians = state.roll * kRadiansPerDegree;
    if (std::abs(rollRadians) > std::numeric_limits<float>::epsilon()) {
        float const cosine = std::cos(rollRadians);
        float const sine   = std::sin(rollRadians);
        auto const  right  = result.right;
        auto const  up     = result.up;
        result.right       = right * cosine + up * sine;
        result.up          = up * cosine - right * sine;
    }

    result.right   = normalizeVec3(result.right);
    result.up      = normalizeVec3(result.up);
    result.forward = normalizeVec3(result.forward);
    return result;
}

[[nodiscard]] inline glm::mat4x4 viewMatrix(glm::vec3 const& position, CameraBasis const& basis) noexcept {
    auto result = glm::mat4x4{1.0f};
    result[0]   = {basis.right.x, basis.up.x, -basis.forward.x, 0.0f};
    result[1]   = {basis.right.y, basis.up.y, -basis.forward.y, 0.0f};
    result[2]   = {basis.right.z, basis.up.z, -basis.forward.z, 0.0f};
    result[3]   = {
        -dotVec3(basis.right, position),
        -dotVec3(basis.up, position),
        dotVec3(basis.forward, position),
        1.0f,
    };
    return result;
}

struct FreeCameraPose {
    float x{0.0f};
    float y{0.0f};
    float z{0.0f};
    float yawDeg{0.0f};
    float pitchDeg{0.0f};
};

[[nodiscard]] inline float wrapDegrees180(float deg) noexcept {
    if (!std::isfinite(deg)) {
        return 0.0f;
    }
    float wrapped = std::fmod(deg + 180.0f, 360.0f);
    if (wrapped < 0.0f) {
        wrapped += 360.0f;
    }
    wrapped -= 180.0f;
    if (wrapped == -180.0f && deg > 0.0f) {
        return 180.0f;
    }
    return wrapped;
}

[[nodiscard]] inline FreeCameraPose applyFreeCameraStep(
    FreeCameraPose pose,
    float          forward,
    float          right,
    float          up,
    float          deltaYawDeg,
    float          deltaPitchDeg
) noexcept {
    auto sanitize = [](float v) noexcept -> float { return std::isfinite(v) ? v : 0.0f; };

    pose.x        = sanitize(pose.x);
    pose.y        = sanitize(pose.y);
    pose.z        = sanitize(pose.z);
    pose.yawDeg   = sanitize(pose.yawDeg);
    pose.pitchDeg = sanitize(pose.pitchDeg);

    forward       = sanitize(forward);
    right         = sanitize(right);
    up            = sanitize(up);
    deltaYawDeg   = sanitize(deltaYawDeg);
    deltaPitchDeg = sanitize(deltaPitchDeg);

    pose.yawDeg   = wrapDegrees180(pose.yawDeg + deltaYawDeg);
    pose.pitchDeg = std::clamp(pose.pitchDeg + deltaPitchDeg, -89.0f, 89.0f);

    float const yawRad = pose.yawDeg * kRadiansPerDegree;
    float const fwdX   = -std::sin(yawRad);
    float const fwdZ   = std::cos(yawRad);
    float const rightX = -std::cos(yawRad);
    float const rightZ = -std::sin(yawRad);

    pose.x += fwdX * forward + rightX * right;
    pose.y += up;
    pose.z += fwdZ * forward + rightZ * right;
    return pose;
}

} // namespace playback::core::camera
