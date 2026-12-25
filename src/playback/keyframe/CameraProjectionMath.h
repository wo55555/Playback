#pragma once

#include "playback/state/editing/models/MathTypes.h"

#include <glm/mat4x4.hpp>
#include <glm/matrix.hpp>
#include <glm/vec3.hpp>
#include <glm/vec4.hpp>

#include <cmath>
#include <optional>

namespace playback::keyframe {

// World-space direction through an NDC point, pointing away from the camera. Two points on the pixel's line are
// un-projected; the one with the larger clip w is the farther one, which works for both normal and reversed depth.
[[nodiscard]] inline std::optional<state::editing::model::Vec3>
unprojectDirection(::glm::dmat4 const& viewProjection, double ndcX, double ndcY) noexcept {
    ::glm::dmat4 const inverse = ::glm::inverse(viewProjection);
    auto const         point   = [&](double depth) -> std::optional<::glm::dvec4> {
        ::glm::dvec4 p = inverse * ::glm::dvec4{ndcX, ndcY, depth, 1.0};
        if (!std::isfinite(p.w) || std::abs(p.w) < 1e-12) return std::nullopt;
        p /= p.w;
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) return std::nullopt;
        return p;
    };
    auto const a = point(0.25);
    auto const b = point(0.75);
    if (!a || !b) return std::nullopt;
    double const wa = (viewProjection * *a).w;
    double const wb = (viewProjection * *b).w;
    ::glm::dvec3 dir{b->x - a->x, b->y - a->y, b->z - a->z};
    if (wb < wa) dir = -dir;
    double const length = std::sqrt(dir.x * dir.x + dir.y * dir.y + dir.z * dir.z);
    if (!std::isfinite(length) || length < 1e-12) return std::nullopt;
    dir /= length;
    return state::editing::model::Vec3{
        static_cast<float>(dir.x),
        static_cast<float>(dir.y),
        static_cast<float>(dir.z),
    };
}

// Vertical FOV in degrees from a perspective projection matrix.
[[nodiscard]] inline std::optional<float> fovYFromProjection(::glm::mat4x4 const& projection) noexcept {
    for (int column = 0; column < 4; ++column) {
        for (int row = 0; row < 4; ++row) {
            if (!std::isfinite(projection[column][row])) return std::nullopt;
        }
    }
    if (std::abs(projection[2][3]) <= 0.5f) return std::nullopt;
    double const yScale = std::abs(static_cast<double>(projection[1][1]));
    if (yScale <= 1e-6) return std::nullopt;
    constexpr double degrees = 180.0 / 3.14159265358979323846;
    float const      fov     = static_cast<float>(2.0 * std::atan(1.0 / yScale) * degrees);
    if (!std::isfinite(fov) || fov <= 1.0f || fov >= 179.0f) return std::nullopt;
    return fov;
}

} // namespace playback::keyframe
