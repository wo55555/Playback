#pragma once

#include "playback/core/ui/CompactLayoutModel.h"
#include "playback/editor/ui/PanelContext.h"

namespace playback::editor::ui {

class ReplayEditor;

class CompactTouchShell {
public:
    void draw(ReplayEditor& editor, PanelContext const& ctx);

private:
    core::ui::TimelineSheetDetent mSheetDetent{core::ui::TimelineSheetDetent::Collapsed};
    bool                          mDraggingSheet{false};
    float                         mDragSheetRatio{-1.0f};
    int                           mFlySpeedTier{1}; // 0: 0.5x, 1: 1.0x, 2: 2.0x
    bool                          mScrubbingMiniBar{false};
};

} // namespace playback::editor::ui
