#pragma once

#include "playback/editor/ui/PanelContext.h"
#include "playback/editor/ui/panels/DetailsPanel.h"

namespace playback::editor::ui {

class ReplayEditor;
class TouchCameraRig;

class DesktopWorkspaceShell {
public:
    void draw(ReplayEditor& editor, PanelContext const& ctx, TouchCameraRig& touchCameraRig);

private:
    bool          mWasMediumLayout{false};
    InspectorPage mLastMediumPage{InspectorPage::Selection};
};

} // namespace playback::editor::ui
