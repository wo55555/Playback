#pragma once

#include "playback/core/ui/AdaptiveLayoutSolver.h"
#include "playback/core/ui/CompactPreviewModels.h"
#include "playback/editor/ui/EditorFrameContext.h"
#include "playback/editor/ui/shells/CompactMenuModal.h"
#include "playback/editor/ui/shells/CompactTickInputBar.h"
#include "playback/editor/ui/shells/EditorShellPanels.h"

#include <cstdint>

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

    CompactMenuModal                   mMenuModal{};
    CompactTickInputBar                mTickInputBar{};
    core::ui::CompactTimelineZoomModel mPreviewZoom{};
    std::uint64_t                      mLastZoomIntentSeq{0};
    int                                mLastObservedTick{-1};
    float                              mSoftKeyboardHeightPx{0.0f};
    bool                               mMultiTrackOpen{false};
    bool                               mPreviewTakeoverNoInputs{false};
    bool                               mTouchSeqInitialized{false};
    uint64_t                           mLastGameTouchDownSeq{0};
    bool                               mPrevTimelineExpanded{false};
    bool                               mDraggingMultiTrackHandle{false};
    float                              mMultiTrackHandleStartY{0.0f};
    bool                               mScrubbingSlider{false};
    bool                               mPanningPreviewScrollbar{false};
    float                              mScrollbarDragOffsetNorm{0.0f};
    bool                               mPreviewDockInteracting{false};
    bool                               mScrubbingOverview{false};
    float                              mOverviewDragStartX{0.0f};
    bool                               mOverviewDragged{false};
    int                                mOverviewZoomTier{1};
    StepRepeatState                    mStepRepeat{};

    // A preview pause can still be queued after the initiating touch has ended.
    playback::state::editor::EditorViewModel const* mPendingPreviewPause{nullptr};
};

} // namespace playback::editor::ui
