#pragma once

#include <algorithm>
#include <cmath>

namespace playback::core::ui {

struct JoystickOutput {
    float right{0.0f};
    float forward{0.0f};
    float thumbOffsetX{0.0f};
    float thumbOffsetY{0.0f};
    float magnitude{0.0f};
};

[[nodiscard]] inline JoystickOutput
evaluateVirtualJoystick(float dx, float dy, float maxRadius, float deadzoneFraction = 0.14f) noexcept {
    if (!std::isfinite(dx) || !std::isfinite(dy) || !std::isfinite(maxRadius) || maxRadius <= 0.0f) {
        return JoystickOutput{};
    }

    float const dz   = std::isfinite(deadzoneFraction) ? std::clamp(deadzoneFraction, 0.0f, 0.99f) : 0.14f;
    float const dist = std::hypot(dx, dy);
    if (dist <= 0.0f) {
        return JoystickOutput{};
    }

    float const clampScale = (dist > maxRadius) ? (maxRadius / dist) : 1.0f;
    float const thumbX     = dx * clampScale;
    float const thumbY     = dy * clampScale;

    float const normMag = std::clamp(dist / maxRadius, 0.0f, 1.0f);
    if (normMag <= dz) {
        return JoystickOutput{0.0f, 0.0f, thumbX, thumbY, 0.0f};
    }

    float const effective = (normMag - dz) / (1.0f - dz);
    float const curved    = effective * (0.45f + 0.55f * effective);
    float const dirX      = dx / dist;
    float const dirY      = dy / dist;

    return JoystickOutput{
        .right        = dirX * curved,
        .forward      = -dirY * curved,
        .thumbOffsetX = thumbX,
        .thumbOffsetY = thumbY,
        .magnitude    = curved,
    };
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

    float const yawRad = pose.yawDeg * (3.14159265358979323846f / 180.0f);
    float const fwdX   = -std::sin(yawRad);
    float const fwdZ   = std::cos(yawRad);
    float const rightX = -std::cos(yawRad);
    float const rightZ = -std::sin(yawRad);

    pose.x += fwdX * forward + rightX * right;
    pose.y += up;
    pose.z += fwdZ * forward + rightZ * right;
    return pose;
}

} // namespace playback::core::ui
