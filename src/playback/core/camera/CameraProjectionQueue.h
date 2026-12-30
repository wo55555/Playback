#pragma once

#include "playback/core/camera/CameraBasisMath.h"

#include <glm/ext/matrix_clip_space.hpp>
#include <glm/mat4x4.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <optional>
#include <utility>

namespace playback::core::camera {

template <typename MatT>
[[nodiscard]] inline bool isFiniteMat4(MatT const& matrix) noexcept {
    for (int column = 0; column < 4; ++column) {
        for (int row = 0; row < 4; ++row) {
            if (!std::isfinite(matrix[column][row])) return false;
        }
    }
    return true;
}

[[nodiscard]] inline bool isPerspectiveProjection(glm::mat4x4 const& projection) noexcept {
    return isFiniteMat4(projection) && std::abs(projection[2][3]) > 0.5f;
}

// Recover the near plane from the matrix itself; mZNear is not a dependable member offset.
[[nodiscard]] inline float nearPlaneOfProjection(glm::mat4x4 const& projection, float fallback) noexcept {
    float const c = projection[2][2];
    float const d = projection[3][2];
    float const s = projection[2][3];
    if (!std::isfinite(c) || !std::isfinite(d) || !std::isfinite(s) || std::abs(s) < 0.5f) return fallback;
    // Reverse-Z and infinite-far projections leave c at 0 or -1, where d alone gives the near plane.
    float const denom     = c + s;
    float const nearPlane = std::abs(denom) > 1.0e-6f ? d / denom : (std::abs(c) > 1.0e-6f ? d / c : d);
    return std::isfinite(nearPlane) && nearPlane > 1.0e-4f && nearPlane < 16.0f ? nearPlane : fallback;
}

struct ViewProjection {
    glm::dmat4 viewProjection{1.0};
    float      nearClipW{0.001f};
};

[[nodiscard]] inline std::optional<ViewProjection>
buildViewProjection(glm::mat4x4 const& view, glm::mat4x4 const& projection, float fallbackNear = 0.05f) noexcept {
    if (!isFiniteMat4(view) || !isPerspectiveProjection(projection)) {
        return std::nullopt;
    }
    auto const transform = glm::dmat4{projection} * glm::dmat4{view};
    if (!isFiniteMat4(transform)) {
        return std::nullopt;
    }
    // w equals view-space depth for a perspective projection, so the clip bound is the near plane itself.
    float const nearClipW = std::max(0.001f, nearPlaneOfProjection(projection, fallbackNear));
    return ViewProjection{transform, nearClipW};
}

inline constexpr float kMinProjectionAspect  = 0.01f;
inline constexpr float kDefaultProjectionFar = 4096.0f;

[[nodiscard]] inline std::optional<ViewProjection> synthesizeViewProjection(
    keyframe::CameraRenderState const& state,
    float                              aspect,
    float                              zNear = 0.05f,
    float                              zFar  = kDefaultProjectionFar
) noexcept {
    if (!isFiniteCameraState(state) || !std::isfinite(aspect) || aspect <= kMinProjectionAspect
        || !std::isfinite(zNear) || zNear <= 0.0f || !std::isfinite(zFar) || zFar <= zNear) {
        return std::nullopt;
    }
    auto const basis      = basisFromState(state);
    auto const view       = viewMatrix({state.x, state.y, state.z}, basis);
    auto const projection = glm::perspective(state.fov * kRadiansPerDegree, aspect, zNear, zFar);
    return buildViewProjection(view, projection, zNear);
}

template <typename T, size_t Capacity = 4>
class CameraProjectionQueue {
    static_assert(Capacity > 0, "CameraProjectionQueue capacity must be positive");

public:
    void publish(T value) { mLatest = std::move(value); }

    void clearLatest() noexcept { mLatest.reset(); }

    template <typename Fn>
    void updateLatest(Fn&& fn) {
        if (mLatest.has_value()) {
            fn(*mLatest);
        }
    }

    void enqueueFrame() { mSlots[mNextWrite++ % Capacity] = mLatest; }

    void consumeSubmitted() {
        if (mNextRead == mNextWrite) return;
        // Skip whatever the producer already overwrote so the oldest live entry is consumed next.
        if (mNextWrite - mNextRead > Capacity) {
            mNextRead = mNextWrite - Capacity;
        }
        auto& slot = mSlots[mNextRead++ % Capacity];
        if (slot.has_value()) {
            mSubmitted = std::move(*slot);
        }
        slot.reset();
    }

    [[nodiscard]] std::optional<T> current() const { return mSubmitted.has_value() ? mSubmitted : mLatest; }

    void reset() noexcept {
        mLatest.reset();
        mSubmitted.reset();
        mSlots     = {};
        mNextWrite = 0;
        mNextRead  = 0;
    }

private:
    std::optional<T>                       mLatest;
    std::optional<T>                       mSubmitted;
    std::array<std::optional<T>, Capacity> mSlots{};
    size_t                                 mNextWrite{};
    size_t                                 mNextRead{};
};

} // namespace playback::core::camera
