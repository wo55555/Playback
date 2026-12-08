#pragma once

#include "playback/editor/ui/PanelContext.h"
#include "playback/editor/ui/components/TouchCameraRig.h"
#include "playback/editor/ui/panels/DetailsPanel.h"

namespace playback::editor::ui {

class ReplayEditor;

class DesktopWorkspaceShell {
public:
    void draw(ReplayEditor& editor, PanelContext const& ctx);

private:
    bool           mWasMediumLayout{false};
    InspectorPage  mLastMediumPage{InspectorPage::Selection};
    TouchCameraRig mTouchCameraRig;
};

} // namespace playback::editor::ui
