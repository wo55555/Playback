#pragma once

#include "playback/core/ui/AdaptiveLayoutSolver.h"
#include "playback/editor/ui/PanelContext.h"
#include "playback/editor/ui/components/TouchCameraRig.h"

namespace playback::editor::ui {

class ReplayEditor;

class CompactTouchShell {
public:
    void draw(ReplayEditor& editor, PanelContext const& ctx);

private:
    bool mMultiTrackOpen{false};
    bool mJogWheelOpen{false};
    bool mJogNudgeMode{false};
    bool mFocusCleanMode{false};
    bool mPrevInspectorOpen{false};
    bool mPrevTimelineExpanded{false};
    bool mPrevExternalMaximized{false};
    bool mRestoreAutoPreviewOnExit{false};
    bool mUserToggledPreviewInFocus{false};

    TouchCameraRig mTouchCameraRig;
    float          mFixedStripZoom{1.0f};

    // Fixed-center-playhead strip drag state.
    bool  mScrubbingFixedStrip{false};
    float mFixedStripDragStartX{0.0f};
    int   mFixedStripDragStartTick{0};
    bool  mFixedStripSnapped{false};

    // Slim progress scrubber when SideSheet narrows the bottom dock.
    bool mScrubbingMiniBar{false};

    // Multi-track BottomSheet handle drag-to-close state.
    bool  mDraggingMultiTrackHandle{false};
    float mMultiTrackHandleStartY{0.0f};

    // Right SideSheet left-edge grabber drag-to-close state.
    bool  mDraggingSideSheetHandle{false};
    float mSideSheetHandleStartX{0.0f};

    // Edge Jog Wheel rotary scrub state.
    bool   mDraggingJogWheel{false};
    float  mJogPrevAngle{0.0f};
    float  mJogAngleAccum{0.0f};
    float  mJogVisualAngle{0.0f};
    int    mJogLastStepDelta{0};
    double mJogLastStepTimeSec{-10.0};
};

} // namespace playback::editor::ui
