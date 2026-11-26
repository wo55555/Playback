#include "EditMode.h"

#include "playback/editor/ui/ReplayEditor.h"

namespace playback::editor::ui {

void EditMode::draw(PanelContext const& ctx) {
    auto& editor = ReplayEditor::getInstance();
    if (ctx.tokens.layoutProfile == core::ui::LayoutProfile::CompactTouch) {
        mCompactTouchShell.draw(editor, ctx);
    } else {
        mDesktopShell.draw(editor, ctx);
    }
}

} // namespace playback::editor::ui
