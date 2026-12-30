#pragma once

#include "playback/keyframe/CameraRenderState.h"

#include <glm/gtc/quaternion.hpp>
#include <glm/mat3x3.hpp>
#include <glm/mat4x4.hpp>
#include <glm/matrix.hpp>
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
inline constexpr float kDegreesPerRadian      = 180.0f / std::numbers::pi_v<float>;
inline constexpr float kMinCameraPitchDegrees = -89.9f;
inline constexpr float kMaxCameraPitchDegrees = 89.9f;
inline constexpr float kDefaultCameraFov      = 70.0f;
inline constexpr float kMinRuntimeCameraFov   = 5.0f;
inline constexpr float kMaxRuntimeCameraFov   = 130.0f;
inline constexpr float kCameraRollEpsilon     = 1e-3f;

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

[[nodiscard]] inline std::optional<float> validateCameraPitch(float pitchDegrees) noexcept {
    if (!std::isfinite(pitchDegrees)) {
        return std::nullopt;
    }
    return std::clamp(pitchDegrees, -90.0f, 90.0f);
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

[[nodiscard]] inline bool isValidCameraDirection(glm::vec3 const& value) noexcept {
    return isFiniteVec3(value) && dotVec3(value, value) > 0.0001f;
}

[[nodiscard]] inline bool
isValidCameraBasis(glm::vec3 const& right, glm::vec3 const& up, glm::vec3 const& forward) noexcept {
    if (!isValidCameraDirection(right) || !isValidCameraDirection(up) || !isValidCameraDirection(forward)) {
        return false;
    }
    auto const      normalizedRight   = normalizeVec3(right);
    auto const      normalizedUp      = normalizeVec3(up);
    auto const      normalizedForward = normalizeVec3(forward);
    constexpr float kOrthogonalityTol = 0.08f;
    return std::abs(dotVec3(normalizedRight, normalizedUp)) < kOrthogonalityTol
        && std::abs(dotVec3(normalizedRight, normalizedForward)) < kOrthogonalityTol
        && std::abs(dotVec3(normalizedUp, normalizedForward)) < kOrthogonalityTol;
}

[[nodiscard]] inline std::optional<CameraBasis>
basisFromAxes(glm::vec3 const& right, glm::vec3 const& up, glm::vec3 const& forward) noexcept {
    if (!isValidCameraBasis(right, up, forward)) {
        return std::nullopt;
    }
    return CameraBasis{
        normalizeVec3(right),
        normalizeVec3(up),
        normalizeVec3(forward),
    };
}

[[nodiscard]] inline std::optional<CameraBasis> basisFromModelView(glm::mat4x4 const& modelView) noexcept {
    auto const cameraToWorld = glm::transpose(glm::mat3{modelView});
    return basisFromAxes(cameraToWorld[0], cameraToWorld[1], -cameraToWorld[2]);
}

[[nodiscard]] inline std::optional<CameraBasis> basisFromInverseView(glm::mat4x4 const& inverseView) noexcept {
    auto const cameraToWorld = glm::mat3{inverseView};
    return basisFromAxes(cameraToWorld[0], cameraToWorld[1], -cameraToWorld[2]);
}

[[nodiscard]] inline std::optional<CameraBasis> basisFromOrientation(glm::qua<float> orientation) noexcept {
    float const length = std::sqrt(
        orientation.w * orientation.w + orientation.x * orientation.x + orientation.y * orientation.y
        + orientation.z * orientation.z
    );
    if (!std::isfinite(length) || length <= 0.0001f) {
        return std::nullopt;
    }
    auto const cameraToWorld = glm::mat3_cast(orientation / length);
    return basisFromAxes(cameraToWorld[0], cameraToWorld[1], -cameraToWorld[2]);
}

[[nodiscard]] inline float cameraFovDegrees(float fov) noexcept {
    if (!std::isfinite(fov) || fov <= 0.0f) {
        return kDefaultCameraFov;
    }
    return fov <= std::numbers::pi_v<float> ? fov * kDegreesPerRadian : fov;
}

struct CameraEulerAngles {
    float yaw{0.0f};
    float pitch{0.0f};
    float roll{0.0f};
};

[[nodiscard]] inline CameraEulerAngles anglesFromBasis(CameraBasis const& basis) noexcept {
    float const yaw   = std::atan2(-basis.forward.x, basis.forward.z) * kDegreesPerRadian;
    float const pitch = std::atan2(-basis.forward.y, std::hypot(basis.forward.x, basis.forward.z)) * kDegreesPerRadian;

    float const     yawRadians   = yaw * kRadiansPerDegree;
    float const     pitchRadians = pitch * kRadiansPerDegree;
    float const     sinYaw       = std::sin(yawRadians);
    float const     cosYaw       = std::cos(yawRadians);
    float const     sinPitch     = std::sin(pitchRadians);
    float const     cosPitch     = std::cos(pitchRadians);
    glm::vec3 const noRollRight{-cosYaw, 0.0f, -sinYaw};
    glm::vec3 const noRollUp{-sinYaw * sinPitch, cosPitch, cosYaw * sinPitch};
    float const     roll =
        std::atan2(dotVec3(basis.right, noRollUp), dotVec3(basis.right, noRollRight)) * kDegreesPerRadian;
    return CameraEulerAngles{yaw, pitch, roll};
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

namespace detail {
[[nodiscard]] inline bool rewriteViewMatrix(
    float* mat4ColMajor, CameraBasis const& basis, glm::vec3 const* worldPosition
) noexcept {
    if (!mat4ColMajor || !isFiniteVec3(basis.right) || !isFiniteVec3(basis.up) || !isFiniteVec3(basis.forward)) {
        return false;
    }
    auto const* m = mat4ColMajor;
    for (int i = 0; i < 16; ++i) {
        if (!std::isfinite(m[i])) return false;
    }

    // Recover the eye as -R^T t. Local-space views have zero translation.
    glm::vec3 const translation{m[12], m[13], m[14]};
    glm::vec3       camPos{}, axes[3];
    for (int col = 0; col < 3; ++col) {
        int const       i = 4 * col;
        auto& axis = axes[col];
        axis = {m[i], m[i + 1], m[i + 2]};
        if (std::abs(dotVec3(axis, axis) - 1.f) >= 1.e-2f) return false;
        for (int prev = 0; prev < col; ++prev) {
            if (std::abs(dotVec3(axis, axes[prev])) >= 1.e-2f) return false;
        }
        camPos[col] = -dotVec3(axis, translation);
    }
    if (!isFiniteVec3(camPos)) return false;
    if (worldPosition) {
        if (!isFiniteVec3(*worldPosition)) return false;
        camPos = dotVec3(camPos, camPos) < 1.e-6f ? glm::vec3{0.f} : *worldPosition;
    }

    auto const next = viewMatrix(camPos, basis);
    for (int i = 0; i < 16; ++i) {
        if (!std::isfinite(next[i / 4][i % 4])) return false;
    }
    for (int i = 0; i < 16; ++i) {
        mat4ColMajor[i] = next[i / 4][i % 4];
    }
    return true;
}

} // namespace detail

[[nodiscard]] inline bool applyOrientationToViewMatrix(float* matrix, CameraBasis const& basis) noexcept {
    return detail::rewriteViewMatrix(matrix, basis, nullptr);
}

[[nodiscard]] inline bool applyCameraPoseToViewMatrix(
    float* matrix, glm::vec3 const& worldPosition, CameraBasis const& basis
) noexcept {
    return detail::rewriteViewMatrix(matrix, basis, &worldPosition);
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

[[nodiscard]] inline float sanitizeCameraRoll(float roll, float fallback = 0.0f) noexcept {
    float const safe    = std::isfinite(roll) ? roll : (std::isfinite(fallback) ? fallback : 0.0f);
    float const wrapped = wrapDegrees180(safe);
    return wrapped == 0.0f ? 0.0f : wrapped;
}

[[nodiscard]] inline bool hasSignificantRoll(float rollDegrees) noexcept {
    return std::isfinite(rollDegrees) && std::abs(rollDegrees) > kCameraRollEpsilon;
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
