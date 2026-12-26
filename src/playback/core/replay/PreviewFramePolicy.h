#pragma once

#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/replay/ReplayPlaybackClock.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>

namespace playback::core::replay {

struct LiveRenderClockState {
    int32_t              playheadTick{-1};
    int32_t              appliedTick{-1};
    float                effectiveSpeed{1.0f};
    bool                 seekPending{false};
    std::optional<float> previewPartial{};
    std::optional<float> cameraOffset{};
    int32_t              totalTicks{std::numeric_limits<int32_t>::max()};
    bool                 freezeTrackActive{}; // At this playhead, including the transition into a freeze.
};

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

struct PreviewFrameSource {
    uint64_t generation{}, sessionId{}, poseGeneration{}, seekGeneration{};
    bool     following{}, freeView{}, hasTimeline{};
    bool     operator==(PreviewFrameSource const&) const = default;
};

struct PreviewFrameInputs {
    LiveRenderClockState clock;
    PreviewFrameSource   source;
    std::optional<float> overridePartial;
    bool                 simPaused{}, levelPaused{}, previewPaused{}, seekPending{}, parked{}, nonSpectator{};
};

struct PreviewFrameState {
    struct Progress {
        int   tick{-1};
        float partial{};

        // Native alpha can wrap while replay injection is still holding this tick.
        float advance(int next, float value) noexcept {
            partial = next == tick ? std::max(partial, value) : value;
            tick    = next;
            return partial;
        }
    };
    PreviewFrameSource  source;
    PreviewPartialState worldPause, cameraPause;
    Progress            camera, entity, initialSubject;
    bool                slowEntity{};
};

struct PreviewFrameSamples {
    float                           worldPartial{};
    bool                            worldPaused{}, cameraPaused{};
    std::optional<ReplaySampleTime> cameraTime, entityTime, followTime;
};

[[nodiscard]] inline PreviewFrameSamples
resolvePreviewFrame(PreviewFrameState& state, PreviewFrameInputs const& frame, float nativePartial) noexcept {
    auto const& clock   = frame.clock;
    auto const& source  = frame.source;
    if (frame.nonSpectator) {
        state = {.source = source};
        PreviewFrameSamples out;
        out.worldPartial = std::isfinite(nativePartial) ? nativePartial : 0.0f;
        return out;
    }
    bool const  seeking = frame.seekPending || clock.seekPending;
    if (state.source != source || seeking || clock.playheadTick < 0) {
        state        = {};
        state.source = source;
    }
    PreviewFrameSamples out;
    out.worldPaused  = isPreviewPaused(frame.simPaused, frame.levelPaused, frame.previewPaused);
    out.cameraPaused = isCameraPreviewPaused(frame.simPaused, frame.previewPaused);
    out.worldPartial = resolvePreviewPartial(
        state.worldPause,
        nativePartial,
        frame.overridePartial,
        out.worldPaused,
        frame.parked,
        seeking,
        source.seekGeneration
    );
    if (seeking || clock.playheadTick < 0) return out;

    float const cameraPartial = resolveCameraPreviewPartial(
        state.cameraPause,
        nativePartial,
        frame.overridePartial,
        out.cameraPaused,
        frame.parked,
        false,
        source.seekGeneration,
        out.worldPaused,
        clock.effectiveSpeed,
        clock.previewPartial
    );
    if (out.cameraPaused) state.camera = {};
    bool const sampleTimeline = canSamplePreview(
        clock.playheadTick,
        out.cameraPaused,
        seeking,
        source.following,
        source.freeView,
        source.hasTimeline
    );
    // Manual follow can own the view even without an active camera track.
    if (sampleTimeline || (source.following && !out.cameraPaused)) {
        auto& time     = source.following ? out.followTime : out.cameraTime;
        float progress = std::clamp(cameraPartial, 0.0f, std::nextafter(1.0f, 0.0f));
        if (std::fabs(clock.effectiveSpeed - 1.0f) > 1e-3f && clock.cameraOffset && std::isfinite(*clock.cameraOffset)
            && *clock.cameraOffset >= 0.0f) {
            progress = *clock.cameraOffset;
        }
        // Preserve the last displayed time across a slowdown or a partially delivered batch.
        if (state.camera.tick >= 0 && clock.playheadTick > state.camera.tick) {
            auto const advance = clock.playheadTick - state.camera.tick;
            progress           = std::max(progress, state.camera.partial - static_cast<float>(advance));
        }
        auto const offset = state.camera.advance(clock.playheadTick, progress);
        auto const whole  = std::floor(offset);
        if (whole >= static_cast<double>(clock.totalTicks) - clock.playheadTick) {
            time = ReplaySampleTime::fromPreview(clock.totalTicks, 0.0f);
        } else {
            time = ReplaySampleTime::fromPreview(clock.playheadTick + static_cast<int64_t>(whole), offset - whole);
        }
    }

    // Slow playback holds the native level between commits. Its alpha can wrap or stay frozen while
    // the replay fraction advances. The offset includes the remainder carried into this interval.
    float      entityPartial = out.worldPartial;
    bool const slow          = clock.effectiveSpeed > 0.0f && clock.effectiveSpeed < 1.0f;
    bool const playing       = !out.cameraPaused && !clock.freezeTrackActive && clock.playheadTick == clock.appliedTick;
    auto const progress      = clock.cameraOffset ? clock.cameraOffset : clock.previewPartial;
    bool const interpolate   = playing && slow && progress && std::isfinite(*progress) && *progress >= 0.0f;
    // A speed change can precede the client tick that releases the old slow-motion level hold.
    bool const held  = playing && frame.levelPaused && state.slowEntity && state.entity.tick == clock.appliedTick;
    state.slowEntity = interpolate || held;
    if (interpolate) entityPartial = std::min(*progress, std::nextafter(1.0f, 0.0f));
    else if (held) entityPartial = state.entity.partial;
    if ((out.worldPaused && !state.slowEntity) || clock.appliedTick < 0) state.entity = {};
    else entityPartial = state.entity.advance(clock.appliedTick, entityPartial);
    if (out.cameraPaused || clock.playheadTick != 0) state.initialSubject = {};
    if (clock.appliedTick > 0) {
        out.entityTime = ReplayPlaybackClock::entitySample(clock.appliedTick, entityPartial);
    } else if (clock.appliedTick == 0 && source.following) {
        // Hands and subject hiding need a sample before the first interval, even when frozen at zero.
        if (slow) {
            entityPartial = 0.0f;
        } else if (clock.playheadTick == 0) {
            entityPartial = out.cameraPaused ? cameraPartial : state.initialSubject.advance(0, cameraPartial);
        }
        out.entityTime = ReplayPlaybackClock::cameraSample(0, entityPartial);
    }
    return out;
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
