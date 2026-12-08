#pragma once

#include "playback/core/ui/AdaptiveLayoutSolver.h"
#include "playback/editor/ui/PanelContext.h"

#include "imgui.h"

namespace playback::editor::ui {

class TouchCameraRig {
public:
    void reset() noexcept;

    void draw(
        PanelContext const&                   ctx,
        core::ui::EditorLayoutSolution const& solution,
        core::ui::RectF const&                safeViewportRect,
        bool                                  exportActive
    );

private:
    bool   mStickActive{false};
    ImVec2 mStickOrigin{};
    ImVec2 mStickThumb{};
    int    mFlySpeedTier{1}; // 0: 0.5x, 1: 1.0x, 2: 2.0x
};

} // namespace playback::editor::ui
