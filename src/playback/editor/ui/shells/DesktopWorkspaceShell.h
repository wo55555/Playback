#pragma once

#include "playback/editor/ui/PanelContext.h"

namespace playback::editor::ui {

class ReplayEditor;

class DesktopWorkspaceShell {
public:
    void draw(ReplayEditor& editor, PanelContext const& ctx);
};

} // namespace playback::editor::ui
