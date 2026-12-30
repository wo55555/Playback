#pragma once

#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/replay/ReplayPlaybackClock.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <utility>
#include <vector>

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
        state        = {};
        state.source = source;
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

inline constexpr std::uint32_t kMaxRenderFrameDimension = 16384u;

enum class CapturePixelFormat : std::uint8_t { Rgba8, Bgra8 };
enum class RenderValidationResult : std::uint8_t { Ok, Invalid, SizeMismatch, AlphaKeyMismatch };

struct OfflineRenderSpec {
    std::uint32_t width{}, height{}, capacity{1}, sampleCount{1};
};

struct FrameCaptureSpec {
    bool                         isExport{}, hasCallback{};
    std::uint32_t                targetWidth{}, targetHeight{};
    std::int64_t                 ptsDenominator{1};
    std::optional<std::uint32_t> alphaKey{};
    bool                         purposeValid{true};
};

struct RenderSampleSpec {
    bool  hasCallback{}, replayTimeValid{}, clientTimeValid{}, hasCapture{}, passValid{}, passIsCapture{};
    float deltaTicks{};
    int   wholeTicks{};
};

struct RenderUiStabilityInputs {
    bool clockApplied{true};
    bool inWorldNoMenu{}, noLoadingScreen{}, noProgressScreen{}, noWorldProgressScreen{}, noPendingAck{};
};

[[nodiscard]] inline bool validateOfflineRenderSpec(OfflineRenderSpec const& spec) noexcept {
    return spec.capacity && spec.sampleCount && bool(spec.width) == bool(spec.height)
        && (spec.width || spec.sampleCount == 1)
        && std::uint64_t(spec.width) * spec.sampleCount <= kMaxRenderFrameDimension
        && std::uint64_t(spec.height) * spec.sampleCount <= kMaxRenderFrameDimension;
}

[[nodiscard]] inline RenderValidationResult validateFrameCaptureSpec(
    FrameCaptureSpec const&                 spec,
    std::optional<OfflineRenderSpec> const& activeOffline,
    std::optional<std::uint32_t>           activeAlphaKey,
    bool                                   tapOpen
) noexcept {
    if (!spec.purposeValid || !spec.hasCallback || spec.ptsDenominator <= 0
        || bool(spec.targetWidth) != bool(spec.targetHeight) || spec.targetWidth > kMaxRenderFrameDimension
        || spec.targetHeight > kMaxRenderFrameDimension || spec.alphaKey.value_or(0) > 0xffffffu)
        return RenderValidationResult::Invalid;
    if (!spec.isExport) return RenderValidationResult::Ok;

    // Drivers check session availability separately. An unspecified target inherits the offline size.
    if (activeOffline && activeOffline->width && spec.targetWidth
        && (spec.targetWidth != activeOffline->width || spec.targetHeight != activeOffline->height))
        return RenderValidationResult::SizeMismatch;
    if (tapOpen && spec.alphaKey != activeAlphaKey) return RenderValidationResult::AlphaKeyMismatch;
    return RenderValidationResult::Ok;
}

[[nodiscard]] inline bool validateRenderSampleSpec(RenderSampleSpec const& spec) noexcept {
    return spec.hasCallback && spec.replayTimeValid && spec.clientTimeValid && std::isfinite(spec.deltaTicks)
        && spec.deltaTicks >= 0.0f && spec.wholeTicks >= 0 && spec.passValid && spec.hasCapture == spec.passIsCapture;
}

template <typename Range, typename Eligible>
[[nodiscard]] inline std::optional<std::uint64_t> selectReplayCaptureSequence(
    std::optional<std::uint64_t> exportSeq, Range const& thumbnails, Eligible&& isEligible
) {
    if (exportSeq) return exportSeq;
    for (auto const& [seq, work] : thumbnails) {
        if (isEligible(work)) return static_cast<std::uint64_t>(seq);
    }
    return std::nullopt;
}

template <typename Range, typename IsExport, typename FrameIndexOf>
[[nodiscard]] inline bool hasDuplicateExportFrameIndex(
    Range const& entries, std::uint64_t frameIndex, IsExport&& isExport, FrameIndexOf&& frameIndexOf
) {
    for (auto const& [seq, work] : entries) {
        (void)seq;
        if (isExport(work) && frameIndexOf(work) == frameIndex) return true;
    }
    return false;
}

struct ReplayCaptureQueueFacts {
    std::size_t exportCount{};
    bool        thumbnailPending{};
    bool        duplicateExportFrame{};
    bool        exportOpen{};
    bool        ending{};
};

struct ReplayCaptureAdmission {
    bool          busy{}, lockKey{};
    std::uint32_t width{}, height{};
};

[[nodiscard]] inline ReplayCaptureAdmission planReplayCaptureAdmission(
    FrameCaptureSpec const&                 spec,
    std::optional<OfflineRenderSpec> const& activeOffline,
    ReplayCaptureQueueFacts const&          facts
) noexcept {
    bool isBusy = facts.ending;
    if (!spec.isExport) {
        isBusy = isBusy || facts.thumbnailPending || facts.exportCount > 0 || facts.exportOpen;
    } else {
        std::size_t const capacity = activeOffline ? activeOffline->capacity : 0u;
        isBusy = isBusy || facts.thumbnailPending || facts.exportCount >= capacity || facts.duplicateExportFrame;
    }
    if (isBusy) return {.busy = true};
    std::uint32_t width  = spec.targetWidth;
    std::uint32_t height = spec.targetHeight;
    if (spec.isExport && activeOffline && activeOffline->width && activeOffline->height) {
        width  = activeOffline->width;
        height = activeOffline->height;
    }
    return {.busy = false, .lockKey = spec.isExport && !facts.exportOpen, .width = width, .height = height};
}

struct ReplayCaptureKey {
    bool                         locked{};
    std::optional<std::uint32_t> value;
};

inline void commitReplayCaptureKey(ReplayCaptureKey& key, FrameCaptureSpec const& spec) noexcept {
    if (!spec.isExport || key.locked) return;
    key.value  = spec.alphaKey;
    key.locked = true;
}

[[nodiscard]] inline bool canUseDirectThumbnailScale(
    bool                         isThumbnail,
    std::optional<std::uint32_t> alphaKey,
    std::uint32_t                targetW,
    std::uint32_t                targetH
) noexcept {
    return isThumbnail && !alphaKey && targetW && targetH;
}

[[nodiscard]] constexpr bool isRenderUiStable(RenderUiStabilityInputs const& in) noexcept {
    return in.clockApplied && in.inWorldNoMenu && in.noLoadingScreen && in.noProgressScreen && in.noWorldProgressScreen
        && in.noPendingAck;
}

inline void applyChromaKeyRgba(std::span<std::byte> rgba, std::uint32_t rgbKey) noexcept {
    while (rgba.size() >= 4) {
        auto const rgb = (std::uint32_t(rgba[0]) << 16) | (std::uint32_t(rgba[1]) << 8) | std::uint32_t(rgba[2]);
        if (rgb == rgbKey) rgba[3] = std::byte{};
        rgba = rgba.subspan(4);
    }
}

[[nodiscard]] inline bool boxDownsampleRgba(
    std::span<std::byte const> src,
    std::uint32_t              srcW,
    std::uint32_t              srcH,
    std::uint32_t              dstW,
    std::uint32_t              dstH,
    std::vector<std::byte>&    dst
) noexcept {
    if (!dstW || !dstH || dstW > srcW || dstH > srcH || srcW > kMaxRenderFrameDimension
        || srcH > kMaxRenderFrameDimension || src.size() != std::uint64_t(srcW) * srcH * 4)
        return false;

    // Keep the source live when the caller downsamples into the same vector.
    std::vector<std::byte> pixels;
    try {
        pixels.resize(std::size_t(dstW) * dstH * 4);
    } catch (...) {
        return false;
    }
    // The dimension limit bounds all box coordinates and pixel counts to 32 bits.
    for (std::uint32_t y = 0; y < dstH; ++y) {
        auto const top    = y * srcH / dstH;
        auto const bottom = (y + 1) * srcH / dstH;
        for (std::uint32_t x = 0; x < dstW; ++x) {
            auto const left  = x * srcW / dstW;
            auto const right = (x + 1) * srcW / dstW;
            auto const count = (bottom - top) * (right - left);
            std::uint64_t sum[4]{};
            for (auto j = top; j < bottom; ++j) {
                for (auto i = left; i < right; ++i) {
                    auto const* pixel = src.data() + (std::size_t(j) * srcW + i) * 4;
                    for (unsigned k = 0; k < 4; ++k) sum[k] += std::uint8_t(pixel[k]);
                }
            }
            auto* out = pixels.data() + (std::size_t(y) * dstW + x) * 4;
            for (unsigned k = 0; k < 4; ++k) out[k] = std::byte(sum[k] / count);
        }
    }
    dst.swap(pixels);
    return true;
}

[[nodiscard]] inline bool copyCapturedRowsToRgba(
    std::span<std::byte const> src,
    std::uint32_t              width,
    std::uint32_t              height,
    std::size_t                rowPitch,
    CapturePixelFormat         format,
    std::vector<std::byte>&    dst
) noexcept {
    if (!width || !height || width > kMaxRenderFrameDimension || height > kMaxRenderFrameDimension
        || (format != CapturePixelFormat::Rgba8 && format != CapturePixelFormat::Bgra8))
        return false;
    auto const rowBytes = std::size_t(width) * 4;
    if (rowPitch < rowBytes || rowPitch > src.size() / height) return false;

    std::vector<std::byte> pixels;
    try {
        pixels.resize(rowBytes * height);
    } catch (...) {
        return false;
    }
    for (std::size_t y = 0; y < height; ++y) {
        auto* row = pixels.data() + y * rowBytes;
        std::copy_n(src.data() + y * rowPitch, rowBytes, row);
        if (format == CapturePixelFormat::Bgra8) {
            for (std::size_t x = 0; x < rowBytes; x += 4) std::swap(row[x], row[x + 2]);
        }
    }
    dst.swap(pixels);
    return true;
}

} // namespace playback::core::replay
