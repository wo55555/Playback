#pragma once

#include "playback/core/ui/AdaptiveLayoutSolver.h"
#include "playback/editor/ui/EditorFrameContext.h"
#include "playback/editor/ui/shells/CompactMenuModal.h"
#include "playback/editor/ui/shells/CompactTickInputBar.h"
#include "playback/editor/ui/shells/EditorShellPanels.h"

namespace playback::editor::ui {

class CompactTouchShell {
public:
    void draw(EditorShellPanels& panels, EditorFrameContext const& ctx);
    void setSoftKeyboardHeightPx(float heightPx) noexcept { mSoftKeyboardHeightPx = heightPx; }

private:
    struct StepRepeatState {
        int    delta{0};
        double pressTimeSec{0.0};
        double lastRepeatTimeSec{0.0};
    };

    CompactMenuModal    mMenuModal{};
    CompactTickInputBar mTickInputBar{};
    float               mSoftKeyboardHeightPx{0.0f};
    bool                mMultiTrackOpen{false};
    bool                mPrevTimelineExpanded{false};
    bool                mFocusCleanMode{false};
    bool                mPrevViewportMaximized{false};
    bool                mDraggingMultiTrackHandle{false};
    float               mMultiTrackHandleStartY{0.0f};
    bool                mScrubbingSlider{false};
    bool                mScrubbingOverview{false};
    float               mOverviewDragStartX{0.0f};
    bool                mOverviewDragged{false};
    int                 mOverviewZoomTier{1};
    StepRepeatState     mStepRepeat{};
};

} // namespace playback::editor::ui
