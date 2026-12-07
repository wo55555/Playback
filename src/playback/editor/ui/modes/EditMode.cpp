#include "EditMode.h"

#include "playback/editor/ui/ReplayEditor.h"

namespace playback::editor::ui {

void EditMode::draw(PanelContext const& ctx) {
    auto& editor = ReplayEditor::getInstance();
    // The status bar shows the export readiness on every page, so it is kept current here.
    if (!exporting::isExportActive(ctx.state.exportStatus.state))
        editor.mDetailsPanel.exportPage().updateReadiness(ctx);
    if (ctx.uiMetrics.layoutProfile == core::ui::LayoutProfile::CompactTouch) {
        mCompactTouchShell.draw(editor, ctx);
    } else {
        mDesktopShell.draw(editor, ctx);
    }
}

} // namespace playback::editor::ui
