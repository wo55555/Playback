#pragma once

#include "playback/core/ui/AdaptiveLayoutSolver.h"
#include "playback/core/ui/DisplayMetrics.h"

#include <string>

namespace playback::core::ui {

struct FloatingPillState {
    bool  collapsed{false};
    bool  userMoved{false};
    bool  hasAutoAnchor{false};
    bool  lastInWorld{false};
    bool  lastCollapsed{false};
    bool  lastRecording{false};
    int   lastSurfaceW{0};
    int   lastSurfaceH{0};
    float customPosX{0.0f};
    float customPosY{0.0f};
};

struct FloatingPillInput {
    int            surfaceW{0};
    int            surfaceH{0};
    float          dpiScale{1.0f};
    SafeAreaInsets safeArea{};
    bool           inWorld{false};
    bool           recording{false};
    int            recordedTicks{0};
};

struct FloatingPillLayout {
    bool  visible{false};
    bool  shouldAutoAnchor{false};
    float anchorX{0.0f};
    float anchorY{0.0f};
    float pivotX{0.5f};
    float pivotY{0.0f};
    float padPx{6.0f};               // Uniform outer-to-inner padding (concentric on both X & Y)
    float innerCornerRadiusPx{18.0f};
    float outerCornerRadiusPx{24.0f}; // Exact concentric: innerCornerRadiusPx + padPx
    float itemGapPx{6.0f};
    float visualButtonHeightPx{36.0f};
    float minTouchHitSizePx{48.0f};   // Android M3 48dp touch hitbox
    float dragSlopPx{6.0f};
    RectF clampBounds{};
};

[[nodiscard]] FloatingPillLayout solveFloatingPillLayout(
    FloatingPillInput const& input,
    FloatingPillState&       state
) noexcept;

[[nodiscard]] RectF clampFloatingPillRect(
    float                    x,
    float                    y,
    float                    w,
    float                    h,
    FloatingPillInput const& input
) noexcept;

void registerFloatingPillPosition(
    FloatingPillState& state,
    float              x,
    float              y,
    bool               userDragging,
    float              dragSlopPx
) noexcept;

[[nodiscard]] std::string formatFloatingPillDuration(int recordedTicks);

} // namespace playback::core::ui
