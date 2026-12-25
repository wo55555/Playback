#include "playback/editor/ui/shells/DesktopWorkspaceShell.h"

#include "playback/core/i18n/I18n.h"
#include "playback/core/ui/AdaptiveLayoutSolver.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/components/Widgets.h"
#include "playback/editor/ui/iconfont.h"
#include "playback/editor/ui/EditorMenuBar.h"
#include "playback/editor/ui/panels/DetailsPanel.h"
#include "playback/editor/ui/panels/TimelinePanel.h"
#include "playback/editor/ui/panels/ViewportPanel.h"
#include "playback/exporting/ExportTypes.h"
#include "playback/ui/component/Button.h"
#include "playback/ui/foundation/Context.h"

#include "imgui.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <string>

namespace playback::editor::ui {
using namespace playback::i18n::literals;

void DesktopWorkspaceShell::draw(EditorShellPanels& panels, EditorFrameContext const& ctx) {
    if (panels.details.activePage() != ctx.ui.inspectorPage) {
        panels.details.setActivePage(ctx.ui.inspectorPage);
    }

    float const fontSize = ImGui::GetFontSize();
    auto const& style    = ImGui::GetStyle();
    float const scale    = metrics::scale();
    // The menu bar is the only always-visible chrome, so it runs a size up from the rest of the editor.
    float const kMenuFontScale = 1.12f;
    float const kMenuHeight =
        std::max(std::round(32.0f * scale), std::ceil(fontSize * kMenuFontScale + style.FramePadding.y * 2.0f));
    float const kSplitterThickness = metrics::splitter();
    float const kDetailsMinWidth   = std::max(240.0f, fontSize * 14.0f);
    float const kViewportMinWidth  = std::max(320.0f, fontSize * 22.0f);
    float const kViewportMinHeight = std::max(180.0f, fontSize * 12.0f);
    float const kTimelineMinHeight =
        metrics::sceneTabRow() + metrics::ruler() + metrics::cameraRow() * 1.85f + metrics::rangeBar();
    float const transportHeight = std::round(40.0f * scale);

    bool const isMedium =
        (ctx.layoutSolution.layoutClass == core::ui::LayoutClass::Medium
         || ctx.layoutSolution.layoutClass == core::ui::LayoutClass::Compact);

    // Open the overlay drawer automatically when an external command switches inspector pages in Medium mode.
    if (isMedium) {
        if (!mWasMediumLayout) {
            mWasMediumLayout = true;
            mLastMediumPage  = ctx.ui.inspectorPage;
        } else if (ctx.ui.inspectorPage != mLastMediumPage) {
            ctx.dispatch(state::editor::actions::SetInspectorDrawerOpen{true});
            mLastMediumPage = ctx.ui.inspectorPage;
        }
    } else {
        mWasMediumLayout = false;
    }

    core::ui::EditorLayoutInput layoutInput{};
    layoutInput.displayMetrics      = ctx.displayMetrics;
    layoutInput.uiMetrics           = ctx.uiMetrics;
    layoutInput.previousClass       = ctx.layoutSolution.layoutClass;
    layoutInput.inspectorOpen       = isMedium ? ctx.ui.inspectorDrawerOpen : true;
    layoutInput.multiTrackOpen      = false;
    layoutInput.jogWheelOpen        = false;
    layoutInput.focusCleanMode      = ctx.ui.viewportMaximized;
    layoutInput.inspectorWidthRatio = ctx.ui.detailsWidthRatio;
    layoutInput.timelineHeightRatio = ctx.ui.timelineHeightRatio;
    layoutInput.targetAspectRatio   = ctx.ui.videoAspectRatio;
    layoutInput.hysteresisDp        = 20.0f;

    core::ui::EditorLayoutSolution const solution = core::ui::solveEditorLayout(layoutInput);

    core::ui::RectF safeRect = !solution.safeRect.empty() ? solution.safeRect : ctx.layoutSolution.safeRect;
    if (safeRect.empty()) {
        safeRect = core::ui::RectF{
            0.0f,
            0.0f,
            std::max(1.0f, ctx.displayMetrics.framebufferWidth),
            std::max(1.0f, ctx.displayMetrics.framebufferHeight)
        };
    }

    float const menuHeight    = std::min(kMenuHeight, safeRect.h);
    float const statusHeight  = 0.0f;
    float const workTop       = safeRect.y + menuHeight;
    float const workBottom    = safeRect.bottom() - statusHeight;
    float const contentHeight = std::max(1.0f, workBottom - workTop);

    bool const             modalOpen    = ctx.ui.activeModal != state::editor::EditorModal::None;
    bool const             popupOpen    = ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId);
    bool const             blockInputs  = modalOpen || popupOpen;
    ImGuiWindowFlags const inputBlock   = blockInputs ? ImGuiWindowFlags_NoInputs : ImGuiWindowFlags_None;
    // Splitter bands overlap the panel edges, so a clicked panel must not rise above them.
    ImGuiWindowFlags const panelLayer = ImGuiWindowFlags_NoBringToFrontOnFocus;

    auto drawMenuBar = [&] {
        ImGui::SetNextWindowPos(ImVec2(safeRect.x, safeRect.y));
        ImGui::SetNextWindowSize(ImVec2(safeRect.w, menuHeight));
        // Begin caches the menu strip height before the window-local font scale takes effect.
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(std::round(12.0f * scale), 0.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(1.0f, 1.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
        ImGui::PushStyleVarY(ImGuiStyleVar_FramePadding, std::max(0.0f, (menuHeight - fontSize) * 0.5f));
        ImGui::PushStyleColor(ImGuiCol_WindowBg, style.Colors[ImGuiCol_MenuBarBg]);
        ImGui::Begin(
            "##EditorMenuBar",
            nullptr,
            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoScrollbar
                | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_MenuBar
                | (modalOpen ? ImGuiWindowFlags_NoInputs : ImGuiWindowFlags_None)
        );
        ImGui::PopStyleColor();
        ImGui::PopStyleVar(6);
        // Only the bar itself scales up; the dropdowns it opens inherit the editor's normal size.
        ImGui::SetWindowFontScale(kMenuFontScale);
        panels.menuBar.draw(ctx);
        ImGui::SetWindowFontScale(1.0f);
        ImGui::End();
    };

    auto persistLayoutPreferences = [&] {
        static float savedDetailsRatio     = ctx.ui.detailsWidthRatio;
        static float savedTimelineRatio    = ctx.ui.timelineHeightRatio;
        static float savedTrackListRatio   = panels.timeline.trackListWidthRatio();
        static float savedZoomScale        = panels.timeline.zoomScale();
        static float savedHorizontalScroll = panels.timeline.horizontalScroll();
        if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            if (savedDetailsRatio != ctx.ui.detailsWidthRatio) {
                ctx.dispatch(state::editor::actions::SetDetailsWidthRatio{ctx.ui.detailsWidthRatio, true});
                savedDetailsRatio = ctx.ui.detailsWidthRatio;
            }
            if (savedTimelineRatio != ctx.ui.timelineHeightRatio) {
                ctx.dispatch(state::editor::actions::SetTimelineHeightRatio{ctx.ui.timelineHeightRatio, true});
                savedTimelineRatio = ctx.ui.timelineHeightRatio;
            }
            if (savedTrackListRatio != panels.timeline.trackListWidthRatio()
                || savedZoomScale != panels.timeline.zoomScale()
                || savedHorizontalScroll != panels.timeline.horizontalScroll()) {
                ctx.dispatch(
                    state::editor::actions::SetTimelineViewMetrics{
                        panels.timeline.trackListWidthRatio(),
                        panels.timeline.zoomScale(),
                        panels.timeline.horizontalScroll(),
                        true
                    }
                );
                savedTrackListRatio   = panels.timeline.trackListWidthRatio();
                savedZoomScale        = panels.timeline.zoomScale();
                savedHorizontalScroll = panels.timeline.horizontalScroll();
            }
        }
    };

    // Panels paint their own toolbars and rails edge to edge, so their windows carry no padding.
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));

    if (ctx.ui.viewportMaximized) {
        ImGui::SetNextWindowPos(ImVec2(safeRect.x, workTop));
        ImGui::SetNextWindowSize(ImVec2(safeRect.w, contentHeight));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::Begin(
            "##MaximizedViewport",
            nullptr,
            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoScrollbar
                | ImGuiWindowFlags_NoScrollWithMouse | panelLayer | inputBlock
        );
        ImGui::PopStyleVar();
        panels.viewport.draw(ctx, true);
        ImGui::End();

        ImGui::PopStyleVar();
        drawMenuBar();
        return;
    }

    if (isMedium) {
        float const workspaceX = safeRect.x;
        float const workspaceW = std::max(1.0f, safeRect.w);

        // Keep viewport >= 55% of workspace height while preserving room for transport, ruler, and tracks.
        float const maxTimelineH     = std::max(1.0f, contentHeight * 0.45f - kSplitterThickness);
        float const desiredMinTlH    = std::max(150.0f * scale, kTimelineMinHeight);
        float const minTimelineH     = std::min(desiredMinTlH, maxTimelineH);
        float const minTimelineRatio = minTimelineH / contentHeight;
        float const maxTimelineRatio = maxTimelineH / contentHeight;
        float const activeTlRatio    = std::clamp(ctx.ui.timelineHeightRatio, minTimelineRatio, maxTimelineRatio);
        float const solverTimelineH =
            !solution.timelineRect.empty() ? solution.timelineRect.h : (contentHeight * activeTlRatio);
        float const targetTimelineH = (std::abs(ctx.ui.timelineHeightRatio - activeTlRatio) < 1e-4f)
                                        ? (contentHeight * activeTlRatio)
                                        : solverTimelineH;
        float const timelineHeight  = std::clamp(std::round(targetTimelineH), minTimelineH, maxTimelineH);
        float const upperHeight     = std::max(1.0f, contentHeight - timelineHeight - kSplitterThickness);
        float const viewportHeight  = std::max(1.0f, upperHeight - transportHeight);
        float const timelineY       = workTop + upperHeight + kSplitterThickness;

        float const drawerMarginY  = std::round(6.0f * scale);
        float const drawerGapRight = std::round(4.0f * scale);
        float const minDrawerW     = safeRect.w * 0.30f;
        float const maxDrawerW     = safeRect.w * 0.44f;
        float const baseDrawerW    = !solution.inspectorRect.empty() ? solution.inspectorRect.w
                                                                     : std::clamp(310.0f * scale, minDrawerW, maxDrawerW);
        float const drawerW        = std::min(
            std::clamp(baseDrawerW, minDrawerW, maxDrawerW),
            std::max(1.0f, workspaceW - drawerGapRight * 2.0f)
        );
        float const drawerX = safeRect.right() - drawerW - drawerGapRight;
        float const drawerY = workTop + drawerMarginY;
        float const drawerH = std::max(120.0f, contentHeight - drawerMarginY * 2.0f);

        ImVec2 const drawerMin{drawerX, drawerY};
        ImVec2 const drawerMax{drawerX + drawerW, drawerY + drawerH};
        bool const   drawerOpen        = ctx.ui.inspectorDrawerOpen;
        bool const   pointerOverDrawer = drawerOpen && ImGui::IsMouseHoveringRect(drawerMin, drawerMax, false);
        ImGuiWindowFlags const underDrawerInputBlock =
            (blockInputs || pointerOverDrawer) ? ImGuiWindowFlags_NoInputs : ImGuiWindowFlags_None;

        {
            ImGui::SetNextWindowPos(ImVec2(workspaceX, workTop));
            ImGui::SetNextWindowSize(ImVec2(workspaceW, viewportHeight));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
            ImGui::Begin(
                "##ViewportPanel",
                nullptr,
                ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoScrollbar
                    | ImGuiWindowFlags_NoScrollWithMouse | panelLayer | underDrawerInputBlock
            );
            ImGui::PopStyleVar();
            panels.viewport.draw(ctx, false);
            ImGui::End();
        }

        // Compact drawer toggle buttons (Properties / World) sit at the right end of the transport row.
        std::string const propLabel  = "playback.refactorEditor.inspector.selection"_tr();
        std::string const worldLabel = "playback.refactorEditor.inspector.world"_tr();
        float const       btnPadX    = std::round(10.0f * scale);
        float const       btnGap     = std::round(4.0f * scale);
        float const       edgePad    = std::round(8.0f * scale);
        float const       iconW      = ImGui::CalcTextSize(ICON_PANEL_LEFT).x;
        float const       gap        = metrics::iconTextGap();
        float const       propBtnW   = btnPadX * 2.0f + iconW + gap + ImGui::CalcTextSize(propLabel.c_str()).x;
        float const       worldBtnW  = btnPadX * 2.0f + iconW + gap + ImGui::CalcTextSize(worldLabel.c_str()).x;
        float const       toggleBarW = std::min(workspaceW * 0.42f, edgePad * 2.0f + propBtnW + btnGap + worldBtnW);
        float const       transportW = std::max(1.0f, workspaceW - toggleBarW);
        float const       transportY = workTop + viewportHeight;

        {
            ImGui::SetNextWindowPos(ImVec2(workspaceX, transportY));
            ImGui::SetNextWindowSize(ImVec2(transportW, transportHeight));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
            ImGui::Begin(
                "##DesktopTransportBar",
                nullptr,
                ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoScrollbar
                    | ImGuiWindowFlags_NoScrollWithMouse | panelLayer | underDrawerInputBlock
            );
            ImGui::PopStyleVar();
            panels.timeline.drawDesktopTransportBar(ctx, !blockInputs && !pointerOverDrawer, 0.0f);
            ImGui::End();
        }

        {
            ImGui::SetNextWindowPos(ImVec2(workspaceX + transportW, transportY));
            ImGui::SetNextWindowSize(ImVec2(toggleBarW, transportHeight));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
            ImGui::Begin(
                "##MediumInspectorToggle",
                nullptr,
                ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoScrollbar
                    | ImGuiWindowFlags_NoScrollWithMouse | panelLayer | underDrawerInputBlock
            );
            ImGui::PopStyleVar();
            auto*       dl      = ImGui::GetWindowDrawList();
            ImVec2      origin  = ImGui::GetCursorScreenPos();
            auto const& uiTheme = playback::ui::ctx().theme;
            dl->AddRectFilled(
                origin,
                {origin.x + toggleBarW, origin.y + transportHeight},
                playback::ui::toImU32(uiTheme.colors.surfaceContainerLow)
            );
            dl->AddLine(
                origin,
                {origin.x + toggleBarW, origin.y},
                playback::ui::toImU32(uiTheme.colors.outlineVariant),
                1.0f
            );

            float const btnH     = std::round(28.0f * scale);
            float const btnY     = origin.y + std::round((transportHeight - btnH) * 0.5f);
            float const rounding = std::round(6.0f * scale);
            auto const  drawToggleBtn =
                [&](state::editor::InspectorPage page, char const* icon, std::string const& label, float x, float w) {
                    bool const active = ctx.ui.inspectorDrawerOpen && ctx.ui.inspectorPage == page;
                    ImGui::SetCursorScreenPos({x, btnY});
                    ImGui::PushID(static_cast<int>(page));
                    bool const clicked = ImGui::InvisibleButton("##medium-drawer-toggle", {w, btnH});
                    bool const hovered = ImGui::IsItemHovered();
                    bool const held    = ImGui::IsItemActive();
                    ImGui::PopID();

                    ImU32 const bgCol     = active ? theme::kAccent
                                                   : (held ? theme::kSurfaceActive
                                                           : (hovered ? theme::kSurfaceHover : theme::kSurfaceInteractive));
                    ImU32 const borderCol = active ? theme::kAccent : theme::kBorderSubtle;
                    dl->AddRectFilled({x, btnY}, {x + w, btnY + btnH}, bgCol, rounding);
                    dl->AddRect({x, btnY}, {x + w, btnY + btnH}, borderCol, rounding);

                    ImU32 const textCol = active ? theme::kButtonPrimaryText : theme::kText;
                    float const ty      = std::round(btnY + (btnH - ImGui::GetTextLineHeight()) * 0.5f);
                    float       tx      = x + btnPadX;
                    dl->AddText({tx, ty}, textCol, icon);
                    tx += iconW + gap;
                    dl->PushClipRect({tx, btnY}, {x + w - btnPadX * 0.5f, btnY + btnH}, true);
                    dl->AddText({tx, ty}, textCol, label.c_str());
                    dl->PopClipRect();

                    if (clicked) {
                        if (active) {
                            ctx.dispatch(state::editor::actions::SetInspectorDrawerOpen{false});
                        } else {
                            panels.details.setActivePage(page);
                            ctx.dispatch(state::editor::actions::SetInspectorPage{page});
                            ctx.dispatch(state::editor::actions::SetInspectorDrawerOpen{true});
                        }
                        mLastMediumPage = page;
                    }
                };

            float const rightEdge = origin.x + toggleBarW - edgePad;
            float const worldX    = std::max(origin.x + edgePad, rightEdge - worldBtnW);
            float const propX     = std::max(origin.x + edgePad, worldX - btnGap - propBtnW);
            drawToggleBtn(state::editor::InspectorPage::Selection, ICON_PANEL_LEFT, propLabel, propX, propBtnW);
            drawToggleBtn(state::editor::InspectorPage::World, ICON_WORLD, worldLabel, worldX, worldBtnW);
            ImGui::End();
        }

        {
            ImGui::SetNextWindowPos(ImVec2(workspaceX, timelineY));
            ImGui::SetNextWindowSize(ImVec2(workspaceW, timelineHeight));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
            ImGui::Begin(
                "##TimelinePanel",
                nullptr,
                ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoScrollbar
                    | ImGuiWindowFlags_NoScrollWithMouse | panelLayer | underDrawerInputBlock
            );
            ImGui::PopStyleVar();
            TimelinePanel::DisplayOptions timelineOptions{};
            timelineOptions.hideTopToolbar = true;
            timelineOptions.hideToolStrip  = true;
            panels.timeline.draw(ctx, !blockInputs && !pointerOverDrawer, timelineOptions);
            ImGui::End();
        }

        ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(1.0f, 1.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        {
            Rect const workspaceArea{
                {workspaceX,              workTop   },
                {workspaceX + workspaceW, workBottom}
            };
            float const splitterY = workTop + upperHeight;
            ImGui::SetNextWindowPos(ImVec2(workspaceX, splitterY));
            ImGui::SetNextWindowSize(ImVec2(workspaceW, kSplitterThickness));
            ImGui::Begin(
                "##TimelineSplitter",
                nullptr,
                ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove
                    | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground
                    | underDrawerInputBlock
            );
            float const prevTopShare = 1.0f - (timelineHeight / contentHeight);
            float const nextTopShare =
                panels.splitter
                    .drawHorizontalSplit(prevTopShare, workspaceArea, 1.0f - maxTimelineRatio, 1.0f - minTimelineRatio);
            if (std::abs(nextTopShare - prevTopShare) > 1e-5f) {
                ctx.dispatch(
                    state::editor::actions::SetTimelineHeightRatio{
                        1.0f - nextTopShare,
                        !ImGui::IsMouseDown(ImGuiMouseButton_Left)
                    }
                );
            }
            persistLayoutPreferences();
            ImGui::End();
        }
        ImGui::PopStyleVar(2);

        // Frosted slide-over overlay inspector drawer immediately to the left of the 44dp icon rail.
        if (ctx.ui.inspectorDrawerOpen) {
            ImGui::SetNextWindowPos(drawerMin);
            ImGui::SetNextWindowSize(ImVec2(drawerW, drawerH));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
            ImGui::Begin(
                "##MediumInspectorDrawer",
                nullptr,
                ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove
                    | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse
                    | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground | inputBlock
            );
            auto*       dl       = ImGui::GetWindowDrawList();
            float const rounding = 10.0f * scale;
            float const shadowW  = 18.0f * scale;

            // Soft drop shadow floating behind the rounded overlay drawer.
            dl->PushClipRect(
                {drawerMin.x - shadowW, drawerMin.y - drawerMarginY},
                {drawerMax.x + drawerGapRight, drawerMax.y + drawerMarginY},
                false
            );
            for (int i = 0; i < 4; ++i) {
                float const expand  = (4.0f + static_cast<float>(i) * 3.5f) * scale;
                float const spreadY = std::min(drawerMarginY, (1.5f + static_cast<float>(i) * 1.25f) * scale);
                float const spreadR = std::min(drawerGapRight, (1.0f + static_cast<float>(i) * 0.75f) * scale);
                int const   alpha   = 34 - i * 8;
                dl->AddRectFilled(
                    {drawerMin.x - expand, drawerMin.y - spreadY * 0.5f},
                    {drawerMax.x + spreadR, drawerMax.y + spreadY},
                    IM_COL32(0x00, 0x00, 0x00, alpha),
                    rounding,
                    ImDrawFlags_RoundCornersAll
                );
            }
            dl->PopClipRect();

            dl->AddRectFilled(
                drawerMin,
                drawerMax,
                IM_COL32(0x18, 0x1a, 0x1f, 0xfa),
                rounding,
                ImDrawFlags_RoundCornersAll
            );

            Rect const preview =
                (ctx.ui.inspectorDrawerOpen && ctx.layoutSolution.layoutClass == core::ui::LayoutClass::Compact)
                    ? Rect{}
                    : panels.viewport.videoRect();
            panels.details.exportPage().setPreviewArea(preview.min, preview.max, drawerX);

            bool closeRequested = false;
            panels.details.draw(ctx, DetailsPanel::ChromeMode::DrawerHeader, &closeRequested);
            if (closeRequested) {
                ctx.dispatch(state::editor::actions::SetInspectorDrawerOpen{false});
            }

            // Paint the crisp 1px outer drawer border on top of the header strip so all corners stay sharp.
            dl->AddRect(
                drawerMin,
                drawerMax,
                playback::ui::toImU32(playback::ui::ctx().theme.colors.outlineVariant),
                rounding,
                ImDrawFlags_RoundCornersAll,
                1.0f
            );
            ImGui::End();
            ImGui::PopStyleVar();

            if (ctx.ui.inspectorDrawerOpen && !blockInputs && !ImGui::GetIO().WantTextInput && !ImGui::IsAnyItemActive()
                && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
                ctx.dispatch(state::editor::actions::SetInspectorDrawerOpen{false});
                widgets::consumeEscape();
            }
            mLastMediumPage = ctx.ui.inspectorPage;
        }

        ImGui::PopStyleVar();
        drawMenuBar();
        return;
    }

    // Expanded / Large / ExtraLarge docked multi-pane workstation layout, respecting safeRect.
    float const maxDetailsRatio     = std::min(0.50f, 1.0f - kViewportMinWidth / std::max(1.0f, safeRect.w));
    float const minDetailsRatio     = std::min(kDetailsMinWidth / std::max(1.0f, safeRect.w), maxDetailsRatio);
    float const clampedDetailsRatio = std::clamp(ctx.ui.detailsWidthRatio, minDetailsRatio, maxDetailsRatio);
    if (std::abs(clampedDetailsRatio - ctx.ui.detailsWidthRatio) > 1e-5f) {
        ctx.dispatch(state::editor::actions::SetDetailsWidthRatio{clampedDetailsRatio, false});
    }
    float const detailsWidth        = safeRect.w * clampedDetailsRatio;
    float const leftWidth           = safeRect.w - detailsWidth;
    float const maxTimelineRatio    = std::min(0.70f, 1.0f - (kViewportMinHeight + transportHeight) / contentHeight);
    float const minTimelineRatio    = std::min(kTimelineMinHeight / contentHeight, maxTimelineRatio);
    float const activeTimelineRatio = std::clamp(ctx.ui.timelineHeightRatio, minTimelineRatio, maxTimelineRatio);
    float const timelineHeight      = std::round(contentHeight * activeTimelineRatio);
    float const upperHeight         = std::max(1.0f, contentHeight - timelineHeight - kSplitterThickness);
    float const viewportHeight      = std::max(1.0f, upperHeight - transportHeight);
    float const timelineSplitterY   = workTop + upperHeight;
    float const timelineY           = timelineSplitterY + kSplitterThickness;

    {
        float const detailsX = safeRect.right() - detailsWidth;
        float const detailsY = workTop;
        float const detailsH = upperHeight;

        ImGui::SetNextWindowPos(ImVec2(detailsX, detailsY));
        ImGui::SetNextWindowSize(ImVec2(detailsWidth, detailsH));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::Begin(
            "##DetailsPanel",
            nullptr,
            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoScrollbar | panelLayer
                | inputBlock
        );
        ImGui::PopStyleVar();
        Rect const preview = panels.viewport.videoRect();
        panels.details.exportPage().setPreviewArea(preview.min, preview.max, detailsX);
        panels.details.draw(ctx, DetailsPanel::ChromeMode::TopTabs);
        ImGui::End();
    }

    float const workspaceWidth = leftWidth;

    {
        ImGui::SetNextWindowPos(ImVec2(safeRect.x, workTop));
        ImGui::SetNextWindowSize(ImVec2(workspaceWidth, viewportHeight));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::Begin(
            "##ViewportPanel",
            nullptr,
            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoScrollbar
                | ImGuiWindowFlags_NoScrollWithMouse | panelLayer | inputBlock
        );
        ImGui::PopStyleVar();
        panels.viewport.draw(ctx, false);
        ImGui::End();
    }

    {
        ImGui::SetNextWindowPos(ImVec2(safeRect.x, workTop + viewportHeight));
        ImGui::SetNextWindowSize(ImVec2(workspaceWidth, transportHeight));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::Begin(
            "##DesktopTransportBar",
            nullptr,
            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoScrollbar
                | ImGuiWindowFlags_NoScrollWithMouse | panelLayer | inputBlock
        );
        ImGui::PopStyleVar();
        panels.timeline.drawDesktopTransportBar(ctx, !blockInputs);
        ImGui::End();
    }

    {
        ImGui::SetNextWindowPos(ImVec2(safeRect.x, timelineY));
        ImGui::SetNextWindowSize(ImVec2(safeRect.w, timelineHeight));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::Begin(
            "##TimelinePanel",
            nullptr,
            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoScrollbar
                | ImGuiWindowFlags_NoScrollWithMouse | panelLayer | inputBlock
        );
        ImGui::PopStyleVar();
        TimelinePanel::DisplayOptions timelineOptions{};
        timelineOptions.hideTopToolbar = true;
        timelineOptions.hideToolStrip  = true;
        panels.timeline.draw(ctx, !blockInputs, timelineOptions);
        ImGui::End();
    }

    // Splitter windows must keep their band size; the default minimum would spread them over the panels.
    ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(1.0f, 1.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);

    {
        Rect const upperArea{
            {safeRect.x,       workTop          },
            {safeRect.right(), timelineSplitterY}
        };
        float const splitterX = safeRect.right() - detailsWidth - kSplitterThickness * 0.5f;
        ImGui::SetNextWindowPos(ImVec2(splitterX, workTop));
        ImGui::SetNextWindowSize(ImVec2(kSplitterThickness, upperHeight));
        ImGui::Begin(
            "##DetailsSplitter",
            nullptr,
            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove
                | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground
                | inputBlock
        );
        float const nextDetailsRatio =
            panels.splitter.drawVerticalSplit(ctx.ui.detailsWidthRatio, upperArea, minDetailsRatio, maxDetailsRatio);
        if (std::abs(nextDetailsRatio - ctx.ui.detailsWidthRatio) > 1e-5f) {
            ctx.dispatch(
                state::editor::actions::SetDetailsWidthRatio{
                    nextDetailsRatio,
                    !ImGui::IsMouseDown(ImGuiMouseButton_Left)
                }
            );
        }
        ImGui::End();
    }

    {
        Rect const fullArea{
            {safeRect.x,       workTop   },
            {safeRect.right(), workBottom}
        };
        // The band spans the full width between the upper workspace and the timeline.
        ImGui::SetNextWindowPos(ImVec2(safeRect.x, timelineSplitterY));
        ImGui::SetNextWindowSize(ImVec2(safeRect.w, kSplitterThickness));
        ImGui::Begin(
            "##TimelineSplitter",
            nullptr,
            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove
                | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground
                | inputBlock
        );
        float const prevTopShare = 1.0f - (timelineHeight / contentHeight);
        float const nextTopShare =
            panels.splitter
                .drawHorizontalSplit(prevTopShare, fullArea, 1.0f - maxTimelineRatio, 1.0f - minTimelineRatio);
        if (std::abs(nextTopShare - prevTopShare) > 1e-5f) {
            ctx.dispatch(
                state::editor::actions::SetTimelineHeightRatio{
                    1.0f - nextTopShare,
                    !ImGui::IsMouseDown(ImGuiMouseButton_Left)
                }
            );
        }
        persistLayoutPreferences();
        ImGui::End();
    }
    ImGui::PopStyleVar(2);

    ImGui::PopStyleVar();
    drawMenuBar();
}

} // namespace playback::editor::ui
