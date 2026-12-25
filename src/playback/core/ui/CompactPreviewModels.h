#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace playback::core::ui {

class CompactTimelineZoomModel {
public:
    static constexpr float                kMinZoom   = 1.0f;
    static constexpr float                kMaxZoom   = 16.0f;
    static constexpr std::array<float, 5> kZoomStops = {1.0f, 2.0f, 4.0f, 8.0f, 16.0f};

    struct ViewRange {
        float startTick{0.0f};
        float endTick{0.0f};
    };

    struct ScrollbarThumb {
        float startNorm{0.0f};
        float endNorm{1.0f};
    };

    struct RulerIntervals {
        int64_t majorTicks{10};
        int64_t minorTicks{10};
    };

    struct RulerBounds {
        int64_t firstMinor{};
        int64_t lastTick{-1};
        int64_t step{};
    };

    [[nodiscard]] float zoom() const noexcept { return mZoom; }
    [[nodiscard]] bool  isZoomed() const noexcept { return mZoom > (kMinZoom + 1e-4f); }

    void zoomIn(float anchorTick, float totalTicks) noexcept {
        float target = kMaxZoom;
        for (float const stop : kZoomStops) {
            if (stop > mZoom + 1e-4f) {
                target = stop;
                break;
            }
        }
        setZoomAnchored(target, anchorTick, totalTicks);
    }

    void zoomOut(float anchorTick, float totalTicks) noexcept {
        float target = kMinZoom;
        for (auto it = kZoomStops.rbegin(); it != kZoomStops.rend(); ++it) {
            if (*it < mZoom - 1e-4f) {
                target = *it;
                break;
            }
        }
        setZoomAnchored(target, anchorTick, totalTicks);
    }

    void resetZoom() noexcept {
        mZoom          = kMinZoom;
        mViewStartTick = 0.0f;
    }

    void applyPinch(float scaleDelta, float focalNorm, float totalTicks) noexcept {
        if (!std::isfinite(scaleDelta) || scaleDelta <= 0.0f) {
            return;
        }
        float const clampedFocal = std::isfinite(focalNorm) ? std::clamp(focalNorm, 0.0f, 1.0f) : 0.5f;
        float const total        = safeTotal(totalTicks);
        float const oldSpan      = visibleSpan(total);
        float const focalTick    = mViewStartTick + clampedFocal * oldSpan;
        float const newZoom      = std::clamp(mZoom * scaleDelta, kMinZoom, kMaxZoom);
        mZoom                    = newZoom;
        if (!isZoomed()) {
            resetZoom();
            return;
        }
        float const newSpan = visibleSpan(total);
        mViewStartTick      = clampViewStart(focalTick - clampedFocal * newSpan, total);
    }

    void panByNorm(float deltaNorm, float totalTicks) noexcept {
        if (!std::isfinite(deltaNorm) || totalTicks <= 0.0f || !isZoomed()) {
            return;
        }
        float const span = visibleSpan(totalTicks);
        mViewStartTick   = clampViewStart(mViewStartTick + deltaNorm * span, totalTicks);
    }

    void panToThumbStartNorm(float startNorm, float totalTicks) noexcept {
        if (!std::isfinite(startNorm) || totalTicks <= 0.0f || !isZoomed()) {
            mViewStartTick = 0.0f;
            return;
        }
        float const clamped = std::clamp(startNorm, 0.0f, 1.0f);
        mViewStartTick      = clampViewStart(clamped * totalTicks, totalTicks);
    }

    void ensureTickVisible(float tick, float totalTicks) noexcept {
        if (totalTicks <= 0.0f || !isZoomed() || !std::isfinite(tick)) {
            return;
        }
        float const t         = std::clamp(tick, 0.0f, totalTicks);
        float const span      = visibleSpan(totalTicks);
        float const viewStart = clampViewStart(mViewStartTick, totalTicks);
        float const viewEnd   = viewStart + span;
        if (t < viewStart) {
            mViewStartTick = clampViewStart(t, totalTicks);
        } else if (t > viewEnd) {
            mViewStartTick = clampViewStart(t - span, totalTicks);
        } else {
            mViewStartTick = viewStart;
        }
    }

    [[nodiscard]] ViewRange viewRange(float totalTicks) const noexcept {
        if (totalTicks <= 0.0f) {
            return ViewRange{0.0f, 0.0f};
        }
        if (!isZoomed()) {
            return ViewRange{0.0f, totalTicks};
        }
        float const span  = visibleSpan(totalTicks);
        float const start = clampViewStart(mViewStartTick, totalTicks);
        return ViewRange{start, start + span};
    }

    [[nodiscard]] float tickToNorm(float tick, float totalTicks) const noexcept {
        ViewRange const r    = viewRange(totalTicks);
        float const     span = r.endTick - r.startTick;
        if (span <= 1e-6f || !std::isfinite(tick)) {
            return 0.0f;
        }
        return std::clamp((tick - r.startTick) / span, 0.0f, 1.0f);
    }

    [[nodiscard]] float normToTick(float norm, float totalTicks) const noexcept {
        ViewRange const r    = viewRange(totalTicks);
        float const     span = r.endTick - r.startTick;
        if (span <= 1e-6f) {
            return 0.0f;
        }
        float const n = std::isfinite(norm) ? std::clamp(norm, 0.0f, 1.0f) : 0.0f;
        return r.startTick + n * span;
    }

    [[nodiscard]] ScrollbarThumb scrollbarThumb(float totalTicks) const noexcept {
        if (totalTicks <= 0.0f || !isZoomed()) {
            return ScrollbarThumb{0.0f, 1.0f};
        }
        ViewRange const r         = viewRange(totalTicks);
        float const     startNorm = std::clamp(r.startTick / totalTicks, 0.0f, 1.0f);
        float const     endNorm   = std::clamp(r.endTick / totalTicks, startNorm, 1.0f);
        return ScrollbarThumb{startNorm, endNorm};
    }

    [[nodiscard]] static RulerBounds rulerBounds(ViewRange view, int totalTicks, RulerIntervals intervals) noexcept {
        if (totalTicks < 0 || intervals.minorTicks <= 0 || intervals.majorTicks <= 0 || !std::isfinite(view.startTick)
            || !std::isfinite(view.endTick) || view.endTick < view.startTick) {
            return {};
        }
        // INT_MAX rounds up in float. Clamp against the exact recording length before narrowing.
        auto const bounded = [totalTicks](double tick) {
            return static_cast<int64_t>(std::clamp(tick, 0.0, static_cast<double>(totalTicks)));
        };
        int64_t const start = bounded(std::floor(view.startTick));
        int64_t const end   = bounded(std::ceil(view.endTick));
        int64_t       step  = intervals.minorTicks;
        // Bound draw calls while retaining every fifth mark as a major tick on long recordings.
        while ((end - start) / step > 4096) step *= 8;
        return {(start / step) * step, end, step};
    }

    [[nodiscard]] static RulerIntervals
    chooseRulerIntervals(float visibleTicks, float trackWidthPx, float minMajorPx = 76.0f) noexcept {
        static constexpr std::array<int64_t, 8> kMajorCandidates = {10, 20, 40, 100, 200, 400, 600, 1200};
        if (visibleTicks <= 0.0f || trackWidthPx <= 0.0f || minMajorPx <= 0.0f) {
            return RulerIntervals{10, 10};
        }
        float const pxPerTick = trackWidthPx / visibleTicks;
        int64_t     major     = kMajorCandidates.back();
        for (int64_t const candidate : kMajorCandidates) {
            if (static_cast<float>(candidate) * pxPerTick >= minMajorPx) {
                major = candidate;
                break;
            }
        }

        int64_t minor = major;
        if ((major % 5) == 0 && (major / 5) >= 10) {
            minor = major / 5;
        } else if ((major % 4) == 0 && (major / 4) >= 10) {
            minor = major / 4;
        }
        return RulerIntervals{major, minor};
    }

private:
    [[nodiscard]] static float safeTotal(float totalTicks) noexcept { return totalTicks > 0.0f ? totalTicks : 0.0f; }

    [[nodiscard]] float visibleSpan(float totalTicks) const noexcept {
        float const total = safeTotal(totalTicks);
        if (total <= 0.0f) {
            return 0.0f;
        }
        return total / std::clamp(mZoom, kMinZoom, kMaxZoom);
    }

    [[nodiscard]] float clampViewStart(float startTick, float totalTicks) const noexcept {
        float const total    = safeTotal(totalTicks);
        float const span     = visibleSpan(total);
        float const maxStart = std::max(0.0f, total - span);
        if (!std::isfinite(startTick)) {
            return 0.0f;
        }
        return std::clamp(startTick, 0.0f, maxStart);
    }

    void setZoomAnchored(float newZoom, float anchorTick, float totalTicks) noexcept {
        float const total      = safeTotal(totalTicks);
        float const oldSpan    = visibleSpan(total);
        float const anchorFrac = (oldSpan > 1e-6f && std::isfinite(anchorTick))
                                   ? std::clamp((anchorTick - mViewStartTick) / oldSpan, 0.0f, 1.0f)
                                   : 0.5f;
        mZoom                  = std::clamp(newZoom, kMinZoom, kMaxZoom);
        if (!isZoomed()) {
            resetZoom();
            return;
        }
        float const newSpan = visibleSpan(total);
        float const anchor  = std::isfinite(anchorTick) ? anchorTick : 0.5f * total;
        mViewStartTick      = clampViewStart(anchor - anchorFrac * newSpan, total);
    }

    float mZoom{kMinZoom};
    float mViewStartTick{0.0f};
};

class CompactMovementAutoHide {
public:
    static constexpr double kRestoreDelaySec = 0.60;

    struct Input {
        bool   pinned{false};
        bool   multiTrackOpen{false};
        bool   interactingWithDock{false};
        bool   directionalTouchActive{false};
        bool   freeCameraTranslating{false};
        double nowSec{0.0};
    };

    bool update(Input const& in) noexcept {
        if (in.pinned || in.multiTrackOpen || in.interactingWithDock) {
            mHidden        = false;
            mHasLastMoveTs = false;
            return false;
        }
        if (in.directionalTouchActive || in.freeCameraTranslating) {
            mHidden        = true;
            mLastMoveSec   = in.nowSec;
            mHasLastMoveTs = true;
            return true;
        }
        if (mHidden) {
            if (!mHasLastMoveTs) {
                mLastMoveSec   = in.nowSec;
                mHasLastMoveTs = true;
                return true;
            }
            if ((in.nowSec - mLastMoveSec) >= kRestoreDelaySec) {
                mHidden        = false;
                mHasLastMoveTs = false;
            }
        }
        return mHidden;
    }

    [[nodiscard]] bool isHidden() const noexcept { return mHidden; }

    void reset() noexcept {
        mHidden        = false;
        mHasLastMoveTs = false;
        mLastMoveSec   = 0.0;
    }

private:
    bool   mHidden{false};
    bool   mHasLastMoveTs{false};
    double mLastMoveSec{0.0};
};

class FreeCameraMotionDetector {
public:
    static constexpr float kMinDisplacement    = 0.015f;
    static constexpr float kMaxSingleFrameStep = 2.5f;

    bool update(bool eligible, float x, float y, float z) noexcept {
        if (!eligible || !std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) {
            mHasBaseline = false;
            return false;
        }
        if (!mHasBaseline) {
            mLastX       = x;
            mLastY       = y;
            mLastZ       = z;
            mHasBaseline = true;
            return false;
        }
        float const dx   = x - mLastX;
        float const dy   = y - mLastY;
        float const dz   = z - mLastZ;
        float const dist = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (dist > kMinDisplacement) {
            mLastX = x;
            mLastY = y;
            mLastZ = z;
            // A teleport or camera reset establishes a new baseline without hiding the dock.
            return dist <= kMaxSingleFrameStep;
        }
        return false;
    }

    void reset() noexcept { mHasBaseline = false; }

private:
    bool  mHasBaseline{false};
    float mLastX{0.0f};
    float mLastY{0.0f};
    float mLastZ{0.0f};
};

} // namespace playback::core::ui
