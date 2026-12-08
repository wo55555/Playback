#include "playback/editor/ui/shells/DesktopWorkspaceShell.h"

#include "playback/core/i18n/I18n.h"
#include "playback/core/ui/AdaptiveLayoutSolver.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/components/Widgets.h"
#include "playback/editor/ui/iconfont.h"
#include "playback/editor/ui/menus/EditorMenuBar.h"
#include "playback/editor/ui/panels/DetailsPanel.h"
#include "playback/editor/ui/panels/StatusPanel.h"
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
    float const kMenuHeight   = fontSize * kMenuFontScale + style.FramePadding.y * 2.0f + style.WindowBorderSize * 2.0f;
    float const kStatusHeight = metrics::statusBar();
    float const kSplitterThickness = metrics::splitter();
    float const kDetailsMinWidth   = std::max(240.0f, fontSize * 14.0f + metrics::rail());
    float const kViewportMinWidth  = std::max(320.0f, fontSize * 22.0f);
    float const kViewportMinHeight = std::max(180.0f, fontSize * 12.0f);
    float const kTimelineMinHeight = metrics::controlRow() + metrics::sceneTabRow() + metrics::ruler()
                                   + metrics::cameraRow() * 1.85f + metrics::rangeBar();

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
    float const statusHeight  = std::min(kStatusHeight, std::max(0.0f, safeRect.h - menuHeight));
    float const workTop       = safeRect.y + menuHeight;
    float const workBottom    = safeRect.bottom() - statusHeight;
    float const contentHeight = std::max(1.0f, workBottom - workTop);

    bool const             popupOpen    = ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId);
    bool const             exportActive = exporting::isExportActive(ctx.state.exportStatus.state);
    ImGuiWindowFlags const inputBlock   = popupOpen ? ImGuiWindowFlags_NoInputs : ImGuiWindowFlags_None;
    // Splitter bands overlap the panel edges, so a clicked panel must not rise above them.
    ImGuiWindowFlags const panelLayer = ImGuiWindowFlags_NoBringToFrontOnFocus;

    auto intersectRect = [](core::ui::RectF a, core::ui::RectF b) noexcept -> core::ui::RectF {
        if (a.empty()) return b;
        if (b.empty()) return a;
        float const x0 = std::max(a.x, b.x);
        float const y0 = std::max(a.y, b.y);
        float const x1 = std::min(a.right(), b.right());
        float const y1 = std::min(a.bottom(), b.bottom());
        if (x1 <= x0 || y1 <= y0) return core::ui::RectF{};
        return core::ui::RectF{x0, y0, x1 - x0, y1 - y0};
    };

    auto drawMenuBar = [&] {
        ImGui::SetNextWindowPos(ImVec2(safeRect.x, safeRect.y));
        ImGui::SetNextWindowSize(ImVec2(safeRect.w, menuHeight));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(std::round(12.0f * scale), style.WindowPadding.y));
        ImGui::Begin(
            "##EditorMenuBar",
            nullptr,
            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoScrollbar
                | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_MenuBar
        );
        // Only the bar itself scales up; the dropdowns it opens inherit the editor's normal size.
        ImGui::SetWindowFontScale(kMenuFontScale);
        panels.menuBar.draw(ctx);
        ImGui::SetWindowFontScale(1.0f);
        ImGui::End();
        ImGui::PopStyleVar();
    };

    auto drawStatusBar = [&] {
        ImGui::SetNextWindowPos(ImVec2(safeRect.x, workBottom));
        ImGui::SetNextWindowSize(ImVec2(safeRect.w, statusHeight));
        ImGui::Begin(
            "##StatusPanel",
            nullptr,
            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoScrollbar
                | ImGuiWindowFlags_NoScrollWithMouse | inputBlock
        );
        panels.status.draw(ctx);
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
        ImGui::Begin(
            "##MaximizedViewport",
            nullptr,
            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoScrollbar
                | ImGuiWindowFlags_NoScrollWithMouse | panelLayer | inputBlock
        );
        panels.viewport.draw(ctx, true);
        ImGui::End();

        drawStatusBar();
        ImGui::PopStyleVar();
        drawMenuBar();
        return;
    }

    if (isMedium) {
        float const dp            = ctx.displayMetrics.effectiveDpi();
        float const fallbackRailW = std::min(std::max(44.0f * dp, 44.0f * scale), safeRect.w * 0.15f);
        float const railW         = !solution.inspectorRailRect.empty()
                                      ? std::min(solution.inspectorRailRect.w, safeRect.w * 0.15f)
                                      : fallbackRailW;
        float const railX         = safeRect.right() - railW;
        float const workspaceX    = safeRect.x;
        float const workspaceW    = std::max(1.0f, safeRect.w - railW);

        // Keep viewport >= 55% of workspace height while preserving room for toolbar, ruler, and tracks.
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
        float const viewportHeight  = std::max(1.0f, contentHeight - timelineHeight - kSplitterThickness);

        float const drawerMarginY  = std::round(6.0f * scale);
        float const drawerGapRight = std::round(4.0f * scale);
        float const minDrawerW     = safeRect.w * 0.30f;
        float const maxDrawerW     = safeRect.w * 0.44f;
        float const baseDrawerW    = !solution.inspectorRect.empty() ? solution.inspectorRect.w
                                                                     : std::clamp(310.0f * scale, minDrawerW, maxDrawerW);
        float const drawerW =
            std::min(std::clamp(baseDrawerW, minDrawerW, maxDrawerW), std::max(1.0f, workspaceW - drawerGapRight));
        float const drawerX = railX - drawerW - drawerGapRight;
        float const drawerY = workTop + drawerMarginY;
        float const drawerH = std::max(120.0f, contentHeight - drawerMarginY * 2.0f);

        ImVec2 const drawerMin{drawerX, drawerY};
        ImVec2 const drawerMax{drawerX + drawerW, drawerY + drawerH};
        bool const   drawerOpen        = ctx.ui.inspectorDrawerOpen;
        bool const   pointerOverDrawer = drawerOpen && ImGui::IsMouseHoveringRect(drawerMin, drawerMax, false);
        ImGuiWindowFlags const underDrawerInputBlock =
            (popupOpen || pointerOverDrawer) ? ImGuiWindowFlags_NoInputs : ImGuiWindowFlags_None;

        {
            ImGui::SetNextWindowPos(ImVec2(workspaceX, workTop));
            ImGui::SetNextWindowSize(ImVec2(workspaceW, viewportHeight));
            ImGui::Begin(
                "##ViewportPanel",
                nullptr,
                ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoScrollbar
                    | ImGuiWindowFlags_NoScrollWithMouse | panelLayer | underDrawerInputBlock
            );
            panels.viewport.draw(ctx, false);
            ImGui::End();
        }

        {
            float const timelineY = workTop + viewportHeight + kSplitterThickness;
            ImGui::SetNextWindowPos(ImVec2(workspaceX, timelineY));
            ImGui::SetNextWindowSize(ImVec2(workspaceW, timelineHeight));
            ImGui::Begin(
                "##TimelinePanel",
                nullptr,
                ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoScrollbar
                    | ImGuiWindowFlags_NoScrollWithMouse | panelLayer | underDrawerInputBlock
            );
            panels.timeline.draw(ctx, !popupOpen && !pointerOverDrawer);
            ImGui::End();
        }

        ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(1.0f, 1.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        {
            Rect const workspaceArea{
                {workspaceX,              workTop   },
                {workspaceX + workspaceW, workBottom}
            };
            float const splitterY = workTop + viewportHeight;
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

        // Permanently docked 44dp vertical icon rail on the far right.
        {
            ImGui::SetNextWindowPos(ImVec2(railX, workTop));
            ImGui::SetNextWindowSize(ImVec2(railW, contentHeight));
            ImGui::Begin(
                "##MediumInspectorRail",
                nullptr,
                ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove
                    | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse
                    | ImGuiWindowFlags_NoSavedSettings | panelLayer | inputBlock
            );
            ImVec2 const railOrigin = ImGui::GetCursorScreenPos();
            auto*        dl         = ImGui::GetWindowDrawList();
            auto const&  uiTheme    = playback::ui::ctx().theme;
            dl->AddRectFilled(
                railOrigin,
                {railOrigin.x + railW, railOrigin.y + contentHeight},
                playback::ui::toImU32(uiTheme.colors.surfaceContainerLow)
            );
            dl->AddLine(
                railOrigin,
                {railOrigin.x, railOrigin.y + contentHeight},
                playback::ui::toImU32(uiTheme.colors.outlineVariant),
                1.0f
            );

            struct RailEntry {
                state::editor::InspectorPage page;
                char const*                  icon;
                std::string                  tooltip;
            };
            std::array const entries{
                RailEntry{
                          state::editor::InspectorPage::Selection,
                          ICON_PANEL_LEFT,
                          "playback.refactorEditor.inspector.selection"_tr()
                },
                RailEntry{state::editor::InspectorPage::World,    ICON_WORLD,    "playback.refactorEditor.inspector.world"_tr()   },
                RailEntry{state::editor::InspectorPage::Export,   ICON_EXPORT,   "playback.refactorEditor.inspector.export"_tr()  },
                RailEntry{state::editor::InspectorPage::Settings, ICON_SETTINGS, "playback.refactorEditor.inspector.settings"_tr()},
            };

            float const btnSize = std::min(std::max(metrics::iconButton(), 32.0f * scale), railW - 6.0f * scale);
            float const gap     = std::round(4.0f * scale);
            float       y       = railOrigin.y + std::round(6.0f * scale);

            for (auto const& entry : entries) {
                bool const   active = ctx.ui.inspectorDrawerOpen && ctx.ui.inspectorPage == entry.page;
                ImVec2 const btnPos{std::round(railOrigin.x + (railW - btnSize) * 0.5f), y};
                ImGui::SetCursorScreenPos(btnPos);
                ImGui::PushID(static_cast<int>(entry.page));
                bool const clicked = ImGui::InvisibleButton("##medium-rail-btn", {btnSize, btnSize});
                bool const hovered = ImGui::IsItemHovered();
                bool const held    = ImGui::IsItemActive();
                widgets::itemTooltip(entry.tooltip.c_str());
                ImGui::PopID();
                if (clicked) {
                    if (active) {
                        ctx.dispatch(state::editor::actions::SetInspectorDrawerOpen{false});
                    } else {
                        panels.details.setActivePage(entry.page);
                        ctx.dispatch(state::editor::actions::SetInspectorPage{entry.page});
                        ctx.dispatch(state::editor::actions::SetInspectorDrawerOpen{true});
                    }
                    mLastMediumPage = entry.page;
                }

                ImU32 const iconCol = widgets::drawRailButtonChrome(dl, btnPos, btnSize, active, hovered, held, true);
                widgets::drawIconAtCentre(
                    dl,
                    entry.icon,
                    {btnPos.x + btnSize * 0.5f, btnPos.y + btnSize * 0.5f},
                    iconCol
                );
                y += btnSize + gap;
            }
            ImGui::End();
        }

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

            if (ctx.ui.inspectorDrawerOpen && !popupOpen && !ImGui::GetIO().WantTextInput && !ImGui::IsAnyItemActive()
                && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
                ctx.dispatch(state::editor::actions::SetInspectorDrawerOpen{false});
                widgets::consumeEscape();
            }
            mLastMediumPage = ctx.ui.inspectorPage;
        }

        drawStatusBar();
        ImGui::PopStyleVar();
        drawMenuBar();
        return;
    }

    // Expanded / Studio docked multi-pane workstation layout, respecting safeRect.
    float const maxDetailsRatio     = std::min(0.50f, 1.0f - kViewportMinWidth / std::max(1.0f, safeRect.w));
    float const minDetailsRatio     = std::min(kDetailsMinWidth / std::max(1.0f, safeRect.w), maxDetailsRatio);
    float const clampedDetailsRatio = std::clamp(ctx.ui.detailsWidthRatio, minDetailsRatio, maxDetailsRatio);
    if (std::abs(clampedDetailsRatio - ctx.ui.detailsWidthRatio) > 1e-5f) {
        ctx.dispatch(state::editor::actions::SetDetailsWidthRatio{clampedDetailsRatio, false});
    }
    float const detailsWidth        = safeRect.w * clampedDetailsRatio;
    float const leftWidth           = safeRect.w - detailsWidth;
    float const maxTimelineRatio    = std::min(0.70f, 1.0f - kViewportMinHeight / contentHeight);
    float const minTimelineRatio    = std::min(kTimelineMinHeight / contentHeight, maxTimelineRatio);
    float const activeTimelineRatio = std::clamp(ctx.ui.timelineHeightRatio, minTimelineRatio, maxTimelineRatio);
    float const timelineHeight      = std::round(contentHeight * activeTimelineRatio);
    float const viewportHeight      = std::max(1.0f, contentHeight - timelineHeight - kSplitterThickness);

    {
        float const detailsX = safeRect.right() - detailsWidth;
        float const detailsY = workTop;
        float const detailsH = contentHeight;

        ImGui::SetNextWindowPos(ImVec2(detailsX, detailsY));
        ImGui::SetNextWindowSize(ImVec2(detailsWidth, detailsH));
        ImGui::Begin(
            "##DetailsPanel",
            nullptr,
            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoScrollbar | panelLayer
                | inputBlock
        );
        Rect const preview =
            (ctx.ui.inspectorDrawerOpen && ctx.layoutSolution.layoutClass == core::ui::LayoutClass::Compact)
                ? Rect{}
                : panels.viewport.videoRect();
        panels.details.exportPage().setPreviewArea(preview.min, preview.max, detailsX);
        panels.details.draw(ctx, DetailsPanel::ChromeMode::VerticalRail);
        ImGui::End();
    }

    float const workspaceWidth = leftWidth;

    {
        ImGui::SetNextWindowPos(ImVec2(safeRect.x, workTop));
        ImGui::SetNextWindowSize(ImVec2(workspaceWidth, viewportHeight));
        ImGui::Begin(
            "##ViewportPanel",
            nullptr,
            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoScrollbar
                | ImGuiWindowFlags_NoScrollWithMouse | panelLayer | inputBlock
        );
        panels.viewport.draw(ctx, false);
        ImGui::End();
    }

    {
        float const timelineY = workTop + viewportHeight + kSplitterThickness;
        ImGui::SetNextWindowPos(ImVec2(safeRect.x, timelineY));
        ImGui::SetNextWindowSize(ImVec2(workspaceWidth, timelineHeight));
        ImGui::Begin(
            "##TimelinePanel",
            nullptr,
            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoScrollbar
                | ImGuiWindowFlags_NoScrollWithMouse | panelLayer | inputBlock
        );
        panels.timeline.draw(ctx, !popupOpen);
        ImGui::End();
    }

    // Splitter windows must keep their band size; the default minimum would spread them over the panels.
    ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(1.0f, 1.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);

    {
        Rect const fullArea{
            {safeRect.x,       workTop   },
            {safeRect.right(), workBottom}
        };
        float const splitterX = safeRect.right() - detailsWidth - kSplitterThickness * 0.5f;
        ImGui::SetNextWindowPos(ImVec2(splitterX, workTop));
        ImGui::SetNextWindowSize(ImVec2(kSplitterThickness, contentHeight));
        ImGui::Begin(
            "##DetailsSplitter",
            nullptr,
            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove
                | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground
                | inputBlock
        );
        float const nextDetailsRatio =
            panels.splitter.drawVerticalSplit(ctx.ui.detailsWidthRatio, fullArea, minDetailsRatio, maxDetailsRatio);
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
        Rect const leftArea{
            {safeRect.x,             workTop   },
            {safeRect.x + leftWidth, workBottom}
        };
        // The band is the gap between the viewport and the timeline.
        float const splitterY = workTop + viewportHeight;
        ImGui::SetNextWindowPos(ImVec2(safeRect.x, splitterY));
        ImGui::SetNextWindowSize(ImVec2(leftWidth, kSplitterThickness));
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
                .drawHorizontalSplit(prevTopShare, leftArea, 1.0f - maxTimelineRatio, 1.0f - minTimelineRatio);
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

    drawStatusBar();
    ImGui::PopStyleVar();
    drawMenuBar();
}

} // namespace playback::editor::ui
