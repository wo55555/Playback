#include "playback/core/ui/FloatingPillModel.h"

#include "playback/core/ui/RecordingHudModel.h"

#include <algorithm>
#include <cmath>

namespace playback::core::ui {

namespace {

[[nodiscard]] float resolveDp(float dpiScale) noexcept { return (dpiScale > 0.25f) ? dpiScale : 1.0f; }

[[nodiscard]] RectF computePillClampBounds(FloatingPillInput const& input, float dp) noexcept {
    float const edgeMargin = 8.0f * dp;
    RectF       bounds{};
    bounds.x = input.safeArea.left + edgeMargin;
    bounds.y = input.safeArea.top + edgeMargin;
    bounds.w = std::max(
        0.0f,
        static_cast<float>(input.surfaceW) - input.safeArea.left - input.safeArea.right - 2.0f * edgeMargin
    );
    bounds.h = std::max(
        0.0f,
        static_cast<float>(input.surfaceH) - input.safeArea.top - input.safeArea.bottom - 2.0f * edgeMargin
    );
    return bounds;
}

} // namespace

bool fallbackPillAllowed(FallbackPillPolicyInput const& input) noexcept {
    return !input.nativeUiAvailable && input.recordControlsEnabled && !input.blocked && !input.browserOpen
        && !input.editorOpen && !input.loadingScreenVisible && !input.dialogVisible && !input.thumbnailPending;
}

FloatingPillLayout solveFloatingPillLayout(FloatingPillInput const& input, FloatingPillState& state) noexcept {
    FloatingPillLayout out{};
    if (input.surfaceW <= 0 || input.surfaceH <= 0) {
        return out;
    }

    float const dp           = resolveDp(input.dpiScale);
    out.visible              = true;
    out.padPx                = 6.0f * dp;
    out.visualButtonHeightPx = 36.0f * dp;
    out.innerCornerRadiusPx  = out.visualButtonHeightPx * 0.5f;
    out.outerCornerRadiusPx  = out.innerCornerRadiusPx + out.padPx;
    out.itemGapPx            = 6.0f * dp;
    out.minTouchHitSizePx    = 48.0f * dp;
    out.dragSlopPx           = 6.0f * dp;
    out.clampBounds          = computePillClampBounds(input, dp);

    out.shouldAutoAnchor = !state.userMoved
                        && (!state.hasAutoAnchor || state.lastInWorld != input.inWorld
                            || state.lastCollapsed != state.collapsed || state.lastRecording != input.recording
                            || state.lastSurfaceW != input.surfaceW || state.lastSurfaceH != input.surfaceH
                            || (input.measuredWidthPx > 0.0f
                                && std::abs(input.measuredWidthPx - state.lastMeasuredWidth) > 0.5f));

    if (input.inWorld) {
        out.anchorX = static_cast<float>(input.surfaceW) - input.safeArea.right - 12.0f * dp;
        out.anchorY = input.safeArea.top + 10.0f * dp;
        out.pivotX  = 1.0f;
        out.pivotY  = 0.0f;
    } else {
        out.anchorX = input.safeArea.left
                    + (static_cast<float>(input.surfaceW) - input.safeArea.left - input.safeArea.right) * 0.5f;
        out.anchorY = input.safeArea.top + 10.0f * dp;
        out.pivotX  = 0.5f;
        out.pivotY  = 0.0f;
    }

    if (!state.userMoved && input.inWorld && input.measuredWidthPx > 0.0f) {
        float const width = input.measuredWidthPx;
        out.anchorX = clampFloatingPillRect(out.anchorX - width, out.anchorY, width, 0.0f, input).x;
        out.pivotX  = 0.0f;
    }

    if (out.shouldAutoAnchor) {
        state.lastMeasuredWidth = input.measuredWidthPx;
        state.hasAutoAnchor = true;
        state.lastInWorld   = input.inWorld;
        state.lastCollapsed = state.collapsed;
        state.lastRecording = input.recording;
        state.lastSurfaceW  = input.surfaceW;
        state.lastSurfaceH  = input.surfaceH;
    }

    return out;
}

RectF clampFloatingPillRect(float x, float y, float w, float h, FloatingPillInput const& input) noexcept {
    float const dp     = resolveDp(input.dpiScale);
    RectF const bounds = computePillClampBounds(input, dp);
    float const maxX   = std::max(bounds.x, bounds.right() - w);
    float const maxY   = std::max(bounds.y, bounds.bottom() - h);
    float const cx     = std::clamp(x, bounds.x, maxX);
    float const cy     = std::clamp(y, bounds.y, maxY);
    return {cx, cy, w, h};
}

void registerFloatingPillPosition(
    FloatingPillState& state,
    float              x,
    float              y,
    bool               userDragging,
    float              dragSlopPx,
    float              measuredWidthPx
) noexcept {
    if (userDragging && state.hasAutoAnchor) {
        float const delta = std::abs(x - state.customPosX) + std::abs(y - state.customPosY);
        if (delta > dragSlopPx) {
            state.userMoved = true;
        }
    }
    state.customPosX = x;
    state.customPosY = y;
    state.renderedWidth = measuredWidthPx;
}

std::string formatFloatingPillDuration(int recordedTicks) { return formatRecordedDuration(recordedTicks); }

} // namespace playback::core::ui
