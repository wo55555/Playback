#include "EditMode.h"

#include "playback/editor/ui/ReplayEditor.h"

namespace playback::editor::ui {

void EditMode::draw(PanelContext const& ctx) {
    auto& editor = ReplayEditor::getInstance();
    // The status bar shows the export readiness on every page, so it is kept current here.
    if (!exporting::isExportActive(ctx.state.exportStatus.state))
        editor.mDetailsPanel.exportPage().updateReadiness(ctx);
    if (ctx.layoutSolution.layoutClass == core::ui::LayoutClass::Compact) {
        mCompactTouchShell.draw(editor, ctx, editor.mTouchCameraRig);
    } else {
        mDesktopShell.draw(editor, ctx, editor.mTouchCameraRig);
    }
}

} // namespace playback::editor::ui
