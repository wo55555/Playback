#pragma once

#include "playback/editor/ui/EditorFrameContext.h"

namespace playback::editor::ui {

class EditorMenuBar {
public:
    void draw(EditorFrameContext const& ctx);

private:
    void drawMenus(EditorFrameContext const& ctx);
    void drawSaveIndicator(EditorFrameContext const& ctx);
    void drawShortcutDialog();

    bool mShortcutDialogOpen{false};
};

} // namespace playback::editor::ui
