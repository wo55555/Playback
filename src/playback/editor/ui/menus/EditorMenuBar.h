#pragma once

#include "playback/editor/ui/PanelContext.h"

namespace playback::editor::ui {

class EditorMenuBar {
public:
    void draw(PanelContext const& ctx);

private:
    void drawMenus(PanelContext const& ctx);
    void drawSaveIndicator(PanelContext const& ctx);
    void drawShortcutDialog();

    bool mShortcutDialogOpen{false};
};

} // namespace playback::editor::ui
