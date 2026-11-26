#pragma once

#include "playback/editor/ui/PanelContext.h"
#include "playback/editor/ui/shells/CompactTouchShell.h"
#include "playback/editor/ui/shells/DesktopWorkspaceShell.h"

namespace playback::editor::ui {

class EditMode {
public:
    void draw(PanelContext const& ctx);

private:
    DesktopWorkspaceShell mDesktopShell;
    CompactTouchShell     mCompactTouchShell;
};

} // namespace playback::editor::ui