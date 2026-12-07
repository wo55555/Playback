#pragma once

#include "playback/core/ui/AdaptiveLayoutSolver.h"
#include "playback/core/ui/ThemeSpec.h"

#include <imgui.h>

namespace playback::ui {

void paintSurface(
    ImDrawList*     dl,
    core::ui::RectF rect,
    core::ui::Rgba8 fill,
    float           roundingPx  = 0.0f,
    core::ui::Rgba8 border      = core::ui::Rgba8{0, 0, 0, 0},
    float           borderWidth = 1.0f,
    ImDrawFlags     flags       = 0
);

void paintSurface(
    ImDrawList*           dl,
    core::ui::RectF       rect,
    core::ui::SurfaceRole role,
    float                 roundingPx = 0.0f,
    bool                  withBorder = false
);

void paintFrostedGlass(
    ImDrawList*     dl,
    core::ui::RectF rect,
    float           roundingPx = 0.0f,
    bool            elevated   = false
);

void paintStateOverlay(
    ImDrawList*                dl,
    core::ui::RectF            rect,
    core::ui::InteractionState state,
    core::ui::Rgba8            tint,
    float                      roundingPx = 0.0f
);

void paintStatusDot(
    ImDrawList*     dl,
    ImVec2          center,
    float           radiusPx,
    core::ui::Rgba8 color,
    bool            glow = false
);

void paintCenteredIconAndLabel(
    ImDrawList*     dl,
    core::ui::RectF rect,
    char const*     icon,
    char const*     label,
    core::ui::Rgba8 color,
    float           gapPx        = 6.0f,
    char const*     trailingIcon = nullptr
);

} // namespace playback::ui
