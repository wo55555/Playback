#pragma once

#include "playback/core/camera/CameraBasisMath.h"

#include <cmath>
#include <cstdint>
#include <optional>

namespace playback::core::replay {

struct PreviewPartialState {
    std::optional<float> frozenPartial;
    uint64_t             seekGeneration{0};

    void reset() noexcept {
        frozenPartial.reset();
        seekGeneration = 0;
    }
};

constexpr bool isPreviewPaused(bool simPaused, bool levelPaused, bool snapshotPaused) noexcept {
    return simPaused || levelPaused || snapshotPaused;
}

constexpr bool isCameraPreviewPaused(bool simPaused, bool snapshotPaused) noexcept {
    return simPaused || snapshotPaused;
}

inline float resolvePreviewPartial(
    PreviewPartialState& state,
    float                nativePartial,
    std::optional<float> overridePartial,
    bool                 paused,
    bool                 parked,
    bool                 seekPending,
    uint64_t             seekGeneration
) noexcept {
    if (!paused || seekPending || state.seekGeneration != seekGeneration) {
        state.frozenPartial.reset();
        state.seekGeneration = seekGeneration;
    }
    if (!paused) return std::isfinite(nativePartial) ? nativePartial : 0.0f;
    float const fraction = overridePartial && std::isfinite(*overridePartial) ? *overridePartial : 0.0f;
    if (seekPending) return fraction;
    if (!state.frozenPartial || parked) state.frozenPartial = fraction;
    return *state.frozenPartial;
}

inline float resolveCameraPreviewPartial(
    PreviewPartialState& state,
    float                nativePartial,
    std::optional<float> overridePartial,
    bool                 cameraPaused,
    bool                 parked,
    bool                 seekPending,
    uint64_t             seekGeneration,
    bool                 worldPaused   = false,
    float                playbackSpeed = 1.0f,
    std::optional<float> clockPartial  = std::nullopt
) noexcept {
    bool const useClockPartial = !cameraPaused && !seekPending && clockPartial && std::isfinite(*clockPartial)
        && (worldPaused || !std::isfinite(playbackSpeed) || std::fabs(playbackSpeed - 1.0f) > 1e-3f);
    float const livePartial = useClockPartial ? *clockPartial : nativePartial;
    return resolvePreviewPartial(state, livePartial, overridePartial, cameraPaused, parked, seekPending, seekGeneration);
}

constexpr bool canSamplePreview(
    int playheadTick, bool paused, bool seekPending, bool following, bool freeView, bool hasTimeline
) noexcept {
    return playheadTick >= 0 && !paused && !seekPending && !following && !freeView && hasTimeline;
}

template <class A, class B>
inline bool sameCameraView(A const& a, B const& b) noexcept {
    auto const finite = [](auto const& view) noexcept {
        return std::isfinite(view.x) && std::isfinite(view.y) && std::isfinite(view.z)
            && std::isfinite(view.yaw) && std::isfinite(view.pitch);
    };
    if (!finite(a) || !finite(b)) return false;
    return std::fabs(a.x - b.x) <= 0.05f && std::fabs(a.y - b.y) <= 0.05f && std::fabs(a.z - b.z) <= 0.05f
        && std::fabs(camera::wrapDegrees180(a.yaw - b.yaw)) <= 0.5f
        && std::fabs(camera::wrapDegrees180(a.pitch - b.pitch)) <= 0.5f;
}

} // namespace playback::core::replay
