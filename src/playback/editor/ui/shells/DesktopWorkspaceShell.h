#pragma once

#include "playback/editor/ui/EditorFrameContext.h"
#include "playback/editor/ui/shells/EditorShellPanels.h"

namespace playback::editor::ui {

class DesktopWorkspaceShell {
public:
    void draw(EditorShellPanels& panels, EditorFrameContext const& ctx);

private:
    bool                        mWasMediumLayout{false};
    state::editor::InspectorPage mLastMediumPage{state::editor::InspectorPage::Selection};
};

} // namespace playback::editor::ui
