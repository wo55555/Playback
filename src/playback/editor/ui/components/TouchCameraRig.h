#pragma once

#include "playback/core/ui/AdaptiveLayoutSolver.h"
#include "playback/editor/ui/PanelContext.h"

namespace playback::editor::ui {

struct TouchCameraRigBounds {
    bool                  valid{false};
    core::ui::LayoutClass layoutClass{core::ui::LayoutClass::Expanded};
    core::ui::RectF       safeViewportRect{};
    core::ui::RectF       topChromeRect{};
    core::ui::RectF       timelineRect{};
    core::ui::RectF       contextStripRect{};
    core::ui::RectF       inspectorRect{};
    core::ui::RectF       jogWheelRect{};
    core::ui::RectF       stickRect{};
    core::ui::RectF       stackRect{};
};

class TouchCameraRig {
public:
    void reset() noexcept;

    void draw(
        PanelContext const&                   ctx,
        core::ui::EditorLayoutSolution const& solution,
        core::ui::RectF const&                safeViewportRect,
        bool                                  exportActive
    );

    void                               clearLastDrawnBounds() noexcept { mLastDrawnBounds = {}; }
    [[nodiscard]] TouchCameraRigBounds lastDrawnBounds() const noexcept { return mLastDrawnBounds; }

private:
    TouchCameraRigBounds mLastDrawnBounds{};
    int                  mFlySpeedTier{1}; // 0: 0.5x, 1: 1.0x, 2: 2.0x
};

} // namespace playback::editor::ui
