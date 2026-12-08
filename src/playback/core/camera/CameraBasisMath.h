#pragma once

#include "playback/keyframe/CameraRenderState.h"

#include <glm/mat4x4.hpp>
#include <glm/vec3.hpp>

#include <cmath>
#include <limits>
#include <numbers>

namespace playback::core::camera {

inline constexpr float kPlayerEyeHeight     = 1.62f;
inline constexpr float kDefaultMobEyeHeight = 1.50f;
inline constexpr float kRadiansPerDegree    = std::numbers::pi_v<float> / 180.0f;

[[nodiscard]] constexpr float touchLookDegreesPerPixel(float dpiScale) noexcept {
    return 0.28f / (dpiScale > 1.0f ? dpiScale : 1.0f);
}

struct CameraBasis {
    glm::vec3 right{};
    glm::vec3 up{};
    glm::vec3 forward{};
};

[[nodiscard]] inline bool isFiniteCameraState(keyframe::CameraRenderState const& state) noexcept {
    return std::isfinite(state.x) && std::isfinite(state.y) && std::isfinite(state.z) && std::isfinite(state.yaw)
        && std::isfinite(state.pitch) && std::isfinite(state.roll) && std::isfinite(state.fov) && state.fov > 1.0f
        && state.fov < 179.0f;
}

[[nodiscard]] inline bool isFiniteVec3(glm::vec3 const& v) noexcept {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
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

} // namespace playback::core::camera
