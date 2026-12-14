#pragma once

#include "playback/editor/ui/EditorFrameContext.h"
#include "playback/editor/ui/panels/ExportPageLayout.h"

#include "imgui.h"

namespace playback::editor::ui {

class DetailsPanel;
class ExportPage;

class EditorModalHost {
public:
    void draw(
        EditorFrameContext const& ctx,
        ExportPage&               exportPage,
        DetailsPanel&             detailsPanel,
        ImTextureID               previewTex,
        bool                      isCompact,
        bool*                     escapeConsumed = nullptr
    );

private:
    void drawHeaderBar(
        char const* title,
        char const* icon,
        ImU32       iconColor,
        bool        isCompact,
        float       scale,
        bool&       closeRequested
    );
    void drawExportReceiptBody(EditorFrameContext const& ctx, bool isCompact, float scale, bool& closeRequested);
    void drawSettingsBodyHost(
        EditorFrameContext const& ctx,
        DetailsPanel&             detailsPanel,
        bool                      isCompact,
        float                     scale,
        bool&                     closeRequested
    );

    export_layout::DragScroll mSettingsDragScroll;
    bool                      mSettingsPressOnItem{};
    double                    mCopiedFeedbackUntil{0.0};
};

} // namespace playback::editor::ui
