#include "playback/editor/ui/shells/CompactTouchShell.h"

#include "playback/core/format/ReplayCompatibility.h"
#include "playback/core/i18n/I18n.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/ReplayEditor.h"
#include "playback/editor/ui/components/Widgets.h"
#include "playback/editor/ui/iconfont.h"
#include "playback/exporting/ExportTypes.h"

#include "imgui.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>

namespace playback::editor::ui {

using namespace playback::i18n::literals;

namespace {

struct SafeAreaRect {
    float minX{0.0f};
    float minY{0.0f};
    float width{1.0f};
    float height{1.0f};
};

[[nodiscard]] SafeAreaRect computeSafeAreaRect(core::ui::SafeAreaInsets const& insets, ImVec2 displaySize) {
    float const maxW   = std::max(1.0f, displaySize.x);
    float const maxH   = std::max(1.0f, displaySize.y);
    float const left   = std::clamp(insets.left, 0.0f, maxW);
    float const top    = std::clamp(insets.top, 0.0f, maxH);
    float const right  = std::clamp(insets.right, 0.0f, std::max(0.0f, maxW - left));
    float const bottom = std::clamp(insets.bottom, 0.0f, std::max(0.0f, maxH - top));
    return SafeAreaRect{
        left,
        top,
        std::max(1.0f, maxW - left - right),
        std::max(1.0f, maxH - top - bottom)
    };
}

[[nodiscard]] float measureChipWidth(char const* label, float minWidth, char const* icon, float scale) {
    float const padX    = 10.0f * scale;
    float const iconW   = icon ? (metrics::iconGlyph() + 6.0f * scale) : 0.0f;
    float const textW   = (label && *label != '\0') ? ImGui::CalcTextSize(label).x : 0.0f;
    return std::max(minWidth, padX * 2.0f + iconW + textW);
}

bool touchActionButton(
    char const* id,
    char const* label,
    ImVec2      size,
    bool        active,
    bool        enabled,
    float       scale,
    char const* icon         = nullptr,
    char const* tooltip      = nullptr,
    bool        allowTooltip = false
) {
    ImVec2 const origin = ImGui::GetCursorScreenPos();
    ImGui::BeginDisabled(!enabled);
    bool const clicked = ImGui::InvisibleButton(id, size);
    bool const hovered = ImGui::IsItemHovered();
    bool const held    = ImGui::IsItemActive();
    ImGui::EndDisabled();

    ImU32 fill   = active ? theme::kAccent : theme::kButton;
    ImU32 border = active ? theme::kButtonPrimaryBorder : theme::kButtonBorder;
    if (!enabled) {
        fill   = theme::withAlpha(theme::kButton, 0x80);
        border = theme::withAlpha(theme::kButtonBorder, 0x60);
    } else if (held) {
        fill   = active ? theme::kButtonPrimaryActive : theme::kButtonActive;
        border = active ? theme::kButtonPrimaryBorder : theme::kButtonBorder;
    } else if (hovered) {
        fill   = active ? theme::kButtonPrimaryHover : theme::kButtonHover;
        border = active ? theme::kButtonPrimaryBorder : theme::kButtonBorder;
    }

    auto*        drawList = ImGui::GetWindowDrawList();
    float const  rounding = theme::kButtonRounding * scale;
    ImVec2 const maxPos{origin.x + size.x, origin.y + size.y};
    drawList->AddRectFilled(origin, maxPos, fill, rounding);
    drawList->AddRect(origin, maxPos, border, rounding, 0, 1.0f);

    ImU32 const textColor = !enabled ? theme::kTextDim : active ? theme::kIconHighlight : theme::kText;
    ImU32 const iconColor = !enabled ? theme::kTextDim : (active || hovered) ? theme::kIconHighlight : theme::kIconInactive;

    bool const  hasLabel  = label && *label != '\0';
    float const textW     = hasLabel ? ImGui::CalcTextSize(label).x : 0.0f;
    float const iconBox   = icon ? metrics::iconGlyph() : 0.0f;
    float const iconGap   = (icon && hasLabel) ? 6.0f * scale : 0.0f;
    float const totalW    = iconBox + iconGap + textW;
    float       cursorX   = origin.x + (size.x - totalW) * 0.5f;
    float const centreY   = origin.y + size.y * 0.5f;
    float const textDrawY = hasLabel ? widgets::textYForCentre(centreY, label) : centreY;

    if (icon) {
        float const iconCentreY = hasLabel ? widgets::textInkCentre(textDrawY, label) : centreY;
        widgets::drawIconAtCentre(drawList, icon, {cursorX + iconBox * 0.5f, iconCentreY}, iconColor);
        cursorX += iconBox + iconGap;
    }
    if (hasLabel) {
        drawList->AddText({cursorX, textDrawY}, textColor, label);
    }
    if (allowTooltip && tooltip) {
        widgets::itemTooltip(tooltip);
    }
    return clicked;
}

bool touchVectorButton(
    char const*         id,
    widgets::VectorIcon icon,
    float               size,
    bool                enabled,
    float               scale,
    char const*         tooltip,
    bool                allowTooltip
) {
    ImVec2 const origin = ImGui::GetCursorScreenPos();
    ImGui::BeginDisabled(!enabled);
    bool const clicked = ImGui::InvisibleButton(id, {size, size});
    bool const hovered = ImGui::IsItemHovered();
    bool const held    = ImGui::IsItemActive();
    ImGui::EndDisabled();

    ImU32 fill   = theme::kButtonSubtle;
    ImU32 border = theme::kButtonSubtleBorder;
    if (!enabled) {
        fill   = theme::withAlpha(theme::kButtonSubtle, 0x60);
        border = theme::withAlpha(theme::kButtonSubtleBorder, 0x50);
    } else if (held) {
        fill   = theme::kButtonActive;
        border = theme::kButtonBorder;
    } else if (hovered) {
        fill   = theme::kButtonHover;
        border = theme::kButtonBorder;
    }

    auto*        drawList = ImGui::GetWindowDrawList();
    float const  rounding = theme::kButtonRounding * scale;
    ImVec2 const maxPos{origin.x + size, origin.y + size};
    drawList->AddRectFilled(origin, maxPos, fill, rounding);
    drawList->AddRect(origin, maxPos, border, rounding, 0, 1.0f);

    ImU32 const glyphColor = !enabled ? theme::kTextDim : (hovered || held) ? theme::kIconHighlight : theme::kIconInactive;
    widgets::drawVectorIcon(drawList, {origin.x + size * 0.5f, origin.y + size * 0.5f}, size, glyphColor, icon);
    if (allowTooltip && tooltip) {
        widgets::itemTooltip(tooltip);
    }
    return clicked;
}

} // namespace

void CompactTouchShell::draw(ReplayEditor& editor, PanelContext const& ctx) {
    ImVec2 const       displaySize = ImGui::GetIO().DisplaySize;
    SafeAreaRect const safe        = computeSafeAreaRect(ctx.displayMetrics.safeArea, displaySize);

    float const scale            = metrics::scale();
    float const minHit           = std::max(metrics::iconButton(), ctx.tokens.minHitSizePx);
    float const topBarHeight     = std::max(metrics::toolbarRow(), ctx.tokens.minHitSizePx);
    float const transportHeight  = std::max(metrics::toolbarRow(), ctx.tokens.minHitSizePx);
    bool const  timelineExpanded = ctx.commands.isCompactTimelineExpanded();
    bool const  drawerOpen       = ctx.commands.isInspectorDrawerOpen();
    bool const  popupOpen        = ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId);
    bool const  allowTooltips    = ctx.tokens.enableHoverTooltips;

    float const maxTimelineH = std::max(1.0f, safe.height * 0.55f);
    float const rawMinTimelineH =
        metrics::toolbarRow() + metrics::sceneTabRow() + metrics::ruler() + metrics::cameraRow() * 1.5f
        + metrics::rangeBar();
    float const minTimelineH = std::min(rawMinTimelineH, maxTimelineH);
    float const timelineHeight =
        timelineExpanded ? std::clamp(safe.height * ctx.tokens.compactTimelineRatio, minTimelineH, maxTimelineH)
                         : 0.0f;
    float const viewportHeight = std::max(1.0f, safe.height - topBarHeight - transportHeight - timelineHeight);

    ImGuiWindowFlags const panelLayer = ImGuiWindowFlags_NoBringToFrontOnFocus;
    ImGuiWindowFlags const baseFlags  = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize
                                      | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | panelLayer;
    ImGuiWindowFlags const inputBlock     = popupOpen ? ImGuiWindowFlags_NoInputs : ImGuiWindowFlags_None;
    ImGuiWindowFlags const bgOverlayBlock = (popupOpen || drawerOpen) ? ImGuiWindowFlags_NoInputs : ImGuiWindowFlags_None;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));

    // 1. Full-width viewport
    {
        ImGui::SetNextWindowPos({safe.minX, safe.minY + topBarHeight});
        ImGui::SetNextWindowSize({safe.width, viewportHeight});
        ImGui::Begin(
            "##CompactViewportPanel",
            nullptr,
            baseFlags | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | bgOverlayBlock
        );
        editor.mViewportPanel.draw(ctx, false);
        ImGui::End();
    }

    // 2. Transport & timeline handle strip
    {
        float const transportY = safe.minY + topBarHeight + viewportHeight;
        ImGui::SetNextWindowPos({safe.minX, transportY});
        ImGui::SetNextWindowSize({safe.width, transportHeight});
        ImGui::Begin(
            "##CompactTransportStrip",
            nullptr,
            baseFlags | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | bgOverlayBlock
        );
        ImVec2 const origin   = ImGui::GetWindowPos();
        ImDrawList*  drawList = ImGui::GetWindowDrawList();
        drawList->AddRectFilled(origin, {origin.x + safe.width, origin.y + transportHeight}, theme::kBgHeader);
        drawList->AddLine({origin.x, origin.y}, {origin.x + safe.width, origin.y}, theme::kBorder);
        drawList->AddLine(
            {origin.x, origin.y + transportHeight - 1.0f},
            {origin.x + safe.width, origin.y + transportHeight - 1.0f},
            theme::kBorder
        );

        int const  total          = std::max(0, ctx.state.totalTicks);
        int const  currentTick    = std::clamp(ctx.state.currentTick, 0, total);
        bool const canStepBack    = total > 0 && currentTick > 0;
        bool const canStepForward = total > 0 && currentTick < total;

        float const padX    = metrics::gutter();
        float const gap     = 4.0f * scale;
        float const btnSize = std::min(transportHeight, minHit);
        float const btnY    = std::max(0.0f, (transportHeight - btnSize) * 0.5f);

        std::string const timelineLabel = timelineExpanded
                                            ? "playback.refactorEditor.compactShell.hideTimeline"_tr()
                                            : "playback.refactorEditor.compactShell.showTimeline"_tr();
        char const* const timelineIcon  = timelineExpanded ? ICON_CHEVRON_DOWN : ICON_LIST;
        float const       toggleW       = measureChipWidth(timelineLabel.c_str(), minHit, timelineIcon, scale);
        float const       buttonsW      = btnSize * 5.0f + gap * 4.0f;
        float const       maxButtonsX   = std::max(padX, safe.width - padX - toggleW - gap - buttonsW);
        float const       startX        = std::clamp((safe.width - buttonsW) * 0.5f, padX, maxButtonsX);

        using widgets::VectorIcon;
        ImGui::SetCursorPos({startX, btnY});
        if (touchVectorButton(
                "##compact-skip-start",
                VectorIcon::SkipStart,
                btnSize,
                canStepBack,
                scale,
                "playback.refactorEditor.timeline.skipToStart"_tr().c_str(),
                allowTooltips
            )) {
            editor.mTimelinePanel.seekSmartEdge(ctx, false);
        }
        ImGui::SameLine(0.0f, gap);
        if (touchVectorButton(
                "##compact-step-back",
                VectorIcon::StepBack,
                btnSize,
                canStepBack,
                scale,
                "playback.refactorEditor.timeline.previousTick"_tr().c_str(),
                allowTooltips
            )) {
            ctx.commands.seekRelative(-1);
        }
        ImGui::SameLine(0.0f, gap);
        if (touchVectorButton(
                "##compact-play-pause",
                ctx.state.paused ? VectorIcon::Play : VectorIcon::Pause,
                btnSize,
                total > 0,
                scale,
                (ctx.state.paused ? "playback.refactorEditor.timeline.play"_tr()
                                  : "playback.refactorEditor.timeline.pause"_tr())
                    .c_str(),
                allowTooltips
            )) {
            ctx.submitAction({playback::state::EditorActionType::TogglePause});
        }
        ImGui::SameLine(0.0f, gap);
        if (touchVectorButton(
                "##compact-step-forward",
                VectorIcon::StepForward,
                btnSize,
                canStepForward,
                scale,
                "playback.refactorEditor.timeline.nextTick"_tr().c_str(),
                allowTooltips
            )) {
            ctx.commands.seekRelative(1);
        }
        ImGui::SameLine(0.0f, gap);
        if (touchVectorButton(
                "##compact-skip-end",
                VectorIcon::SkipEnd,
                btnSize,
                canStepForward,
                scale,
                "playback.refactorEditor.timeline.skipToEnd"_tr().c_str(),
                allowTooltips
            )) {
            editor.mTimelinePanel.seekSmartEdge(ctx, true);
        }

        float const toggleX = std::max(startX + buttonsW + gap, safe.width - padX - toggleW);
        ImGui::SetCursorPos({toggleX, btnY});
        if (touchActionButton(
                "##compact-toggle-timeline",
                timelineLabel.c_str(),
                {toggleW, btnSize},
                timelineExpanded,
                true,
                scale,
                timelineIcon
            )) {
            ctx.commands.setCompactTimelineExpanded(!timelineExpanded);
        }
        ImGui::End();
    }

    // 3. Collapsible bottom timeline drawer
    if (timelineExpanded) {
        float const timelineY = safe.minY + topBarHeight + viewportHeight + transportHeight;
        ImGui::SetNextWindowPos({safe.minX, timelineY});
        ImGui::SetNextWindowSize({safe.width, timelineHeight});
        ImGui::Begin(
            "##CompactTimelinePanel",
            nullptr,
            baseFlags | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | bgOverlayBlock
        );
        editor.mTimelinePanel.draw(ctx, !popupOpen && !drawerOpen);
        ImGui::End();
    }

    // 4. Compact top bar (also drives EditorMenuBar dialogs)
    {
        ImGui::SetNextWindowPos({safe.minX, safe.minY});
        ImGui::SetNextWindowSize({safe.width, topBarHeight});
        ImGui::Begin(
            "##CompactTopBar",
            nullptr,
            baseFlags | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | inputBlock
        );
        ImVec2 const origin   = ImGui::GetWindowPos();
        ImDrawList*  drawList = ImGui::GetWindowDrawList();
        drawList->AddRectFilled(origin, {origin.x + safe.width, origin.y + topBarHeight}, theme::kBgHeader);
        drawList->AddLine(
            {origin.x, origin.y + topBarHeight - 1.0f},
            {origin.x + safe.width, origin.y + topBarHeight - 1.0f},
            theme::kBorder
        );

        float const padX = metrics::gutter();
        float const gap  = 6.0f * scale;
        float const btnH = std::min(topBarHeight, minHit);
        float const btnY = std::max(0.0f, (topBarHeight - btnH) * 0.5f);

        std::string const exitLabel     = "playback.refactorEditor.compactShell.exit"_tr();
        std::string const settingsLabel = "playback.refactorEditor.compactShell.settings"_tr();
        std::string const exportLabel   = "playback.refactorEditor.compactShell.export"_tr();
        std::string const propsLabel    = "playback.refactorEditor.compactShell.properties"_tr();

        float const exitW     = measureChipWidth(exitLabel.c_str(), minHit, ICON_BACK, scale);
        float const settingsW = measureChipWidth(settingsLabel.c_str(), minHit, ICON_SETTINGS, scale);
        float const exportW   = measureChipWidth(exportLabel.c_str(), minHit, ICON_EXPORT, scale);
        float const propsW    = measureChipWidth(propsLabel.c_str(), minHit, ICON_PANEL_LEFT, scale);

        ImGui::SetCursorPos({padX, btnY});
        if (touchActionButton("##compact-exit", exitLabel.c_str(), {exitW, btnH}, false, true, scale, ICON_BACK)) {
            ctx.submitAction({playback::state::EditorActionType::StopReplay});
        }
        ImGui::SameLine(0.0f, gap);
        bool const settingsActive = drawerOpen && editor.mDetailsPanel.page() == InspectorPage::Settings;
        if (touchActionButton(
                "##compact-settings",
                settingsLabel.c_str(),
                {settingsW, btnH},
                settingsActive,
                true,
                scale,
                ICON_SETTINGS
            )) {
            editor.mDetailsPanel.setPage(InspectorPage::Settings);
            ctx.commands.setInspectorDrawerOpen(true);
        }

        float const leftEndX   = padX + exitW + gap + settingsW;
        float const rightGroupW = exportW + gap + propsW;
        float const rightStartX = std::max(leftEndX + gap, safe.width - padX - rightGroupW);

        bool const canExport = ctx.state.capabilities.videoExport && ctx.state.totalTicks > 0
                            && !exporting::isExportActive(ctx.state.exportStatus.state);

        bool const exportActiveChip = drawerOpen && editor.mDetailsPanel.page() == InspectorPage::Export;
        ImGui::SetCursorPos({rightStartX, btnY});
        if (touchActionButton(
                "##compact-export",
                exportLabel.c_str(),
                {exportW, btnH},
                exportActiveChip,
                canExport,
                scale,
                ICON_EXPORT
            )) {
            ctx.commands.openExportDialog();
        }
        ImGui::SameLine(0.0f, gap);
        if (touchActionButton(
                "##compact-properties",
                propsLabel.c_str(),
                {propsW, btnH},
                drawerOpen,
                true,
                scale,
                ICON_PANEL_LEFT
            )) {
            ctx.commands.setInspectorDrawerOpen(!drawerOpen);
        }

        std::string const timecode =
            widgets::formatTick(ctx.state.currentTick) + " / " + widgets::formatTick(ctx.state.totalTicks);
        float const timecodeW = ImGui::CalcTextSize(timecode.c_str()).x;
        float const availGap  = rightStartX - leftEndX;

        auto const& compatReport = ctx.state.compatibilityReport;
        bool const  showCompat   = compatReport.mode == core::format::ReplayCompatibilityMode::Upgrade
                              || compatReport.mode == core::format::ReplayCompatibilityMode::Downgrade;
        bool const        isUpgrade = compatReport.mode == core::format::ReplayCompatibilityMode::Upgrade;
        std::string const compatVer = ctx.state.recordedGameVersion.empty() ? "?" : ctx.state.recordedGameVersion;

        std::string shortCompatTag;
        std::string fullCompatTag;
        float       shortPillW = 0.0f;
        float       fullPillW  = 0.0f;
        float const pillPadX   = 7.0f * scale;
        float const pillH      = std::min(btnH, ImGui::GetFontSize() + 8.0f * scale);
        if (showCompat) {
            shortCompatTag = isUpgrade ? "playback.refactorEditor.compat.upgradeTag"_tr(compatVer)
                                       : "playback.refactorEditor.compat.downgradeTag"_tr(compatVer);
            fullCompatTag  = shortCompatTag;
            if (compatReport.hasDrops()) {
                fullCompatTag += " · ";
                fullCompatTag += "playback.refactorEditor.compat.ignoredCount"_tr(compatReport.totalDropped());
            }
            shortPillW = ImGui::CalcTextSize(shortCompatTag.c_str()).x + pillPadX * 2.0f;
            fullPillW  = ImGui::CalcTextSize(fullCompatTag.c_str()).x + pillPadX * 2.0f;
        }

        std::string const* activePillText = nullptr;
        float              activePillW    = 0.0f;
        if (showCompat) {
            if (availGap >= timecodeW + fullPillW + gap * 3.0f) {
                activePillText = &fullCompatTag;
                activePillW    = fullPillW;
            } else if (availGap >= timecodeW + shortPillW + gap * 3.0f) {
                activePillText = &shortCompatTag;
                activePillW    = shortPillW;
            }
        }

        if (availGap >= timecodeW + gap * 2.0f) {
            float const maxTimecodeX = activePillText
                                         ? (rightStartX - gap * 2.0f - activePillW - timecodeW)
                                         : (rightStartX - gap - timecodeW);
            float const idealX       = (safe.width - timecodeW) * 0.5f;
            float const clampedX     = std::clamp(idealX, leftEndX + gap, std::max(leftEndX + gap, maxTimecodeX));
            float const textDrawY    = widgets::textYForCentre(origin.y + topBarHeight * 0.5f, timecode.c_str());
            drawList->AddText({origin.x + clampedX, textDrawY}, theme::kText, timecode.c_str());

            if (activePillText) {
                float const  pillX     = clampedX + timecodeW + gap;
                float const  pillY     = std::max(0.0f, (topBarHeight - pillH) * 0.5f);
                ImU32 const  baseColor = isUpgrade ? theme::kAccent : theme::kWarning;
                ImU32 const  textCol   = isUpgrade ? IM_COL32(0x8c, 0xc4, 0xff, 0xff) : theme::kButtonWarningText;
                ImVec2 const pillMin{origin.x + pillX, origin.y + pillY};
                ImVec2 const pillMax{pillMin.x + activePillW, pillMin.y + pillH};

                ImGui::SetCursorPos({pillX, pillY});
                ImGui::InvisibleButton("##compact-compat", {activePillW, pillH});
                bool const hovered = ImGui::IsItemHovered() || ImGui::IsItemActive();
                if (ImGui::IsItemClicked()) {
                    widgets::openAnchoredPopup("##compact-compat-popup");
                }

                drawList->AddRectFilled(
                    pillMin,
                    pillMax,
                    theme::withAlpha(baseColor, hovered ? 76 : 48),
                    pillH * 0.5f
                );
                drawList->AddRect(
                    pillMin,
                    pillMax,
                    theme::withAlpha(baseColor, hovered ? 220 : 165),
                    pillH * 0.5f,
                    0,
                    1.0f
                );
                float const pillTextY = widgets::textYForCentre(pillMin.y + pillH * 0.5f, activePillText->c_str());
                drawList->AddText({pillMin.x + pillPadX, pillTextY}, textCol, activePillText->c_str());

                auto renderCompatDetails = [&] {
                    ImVec4 const colorVec = ImGui::ColorConvertU32ToFloat4(baseColor);
                    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 420.0f * scale);
                    ImGui::TextUnformatted("playback.refactorEditor.compat.tooltipHeader"_tr(compatVer).c_str());
                    ImGui::TextColored(
                        colorVec,
                        "%s",
                        (isUpgrade ? "playback.refactorEditor.compat.tooltipUpgrade"_tr()
                                   : "playback.refactorEditor.compat.tooltipDowngrade"_tr())
                            .c_str()
                    );
                    if (compatReport.hasDrops()) {
                        ImGui::Separator();
                        ImGui::TextWrapped(
                            "%s",
                            "playback.refactorEditor.compat.tooltipBreakdown"_tr(
                                compatReport.droppedFrames,
                                compatReport.droppedPackets,
                                compatReport.droppedBlocks,
                                compatReport.droppedEntities,
                                compatReport.droppedItems
                            )
                                .c_str()
                        );
                    } else {
                        ImGui::TextDisabled("%s", "playback.refactorEditor.compat.tooltipNoDrops"_tr().c_str());
                    }
                    ImGui::PopTextWrapPos();
                };

                if (widgets::beginAnchoredPopup("##compact-compat-popup")) {
                    renderCompatDetails();
                    widgets::endAnchoredPopup();
                } else if (hovered) {
                    ImGui::BeginTooltip();
                    renderCompatDetails();
                    ImGui::EndTooltip();
                }
            }
        }

        editor.mMenuBar.draw(ctx);
        ImGui::End();
    }

    // 5. Right floating high-frequency action capsule
    float const maxDrawerW  = std::max(1.0f, safe.width * 0.75f);
    float const minDrawerW  = std::min(260.0f, maxDrawerW);
    float const drawerWidth = std::clamp(safe.width * ctx.tokens.drawerWidthRatio, minDrawerW, maxDrawerW);

    {
        float const margin    = 10.0f * scale;
        float const capPad    = 6.0f * scale;
        float const capGap    = 6.0f * scale;
        float const btnHeight = minHit;

        std::string const addKeyLabel = "playback.refactorEditor.compactShell.addKeyframe"_tr();
        std::string const splitLabel  = "playback.refactorEditor.compactShell.splitClip"_tr();
        std::string const undoLabel   = "playback.refactorEditor.compactShell.undo"_tr();
        std::string const redoLabel   = "playback.refactorEditor.compactShell.redo"_tr();

        float const btnWidth = std::max({
            minHit,
            measureChipWidth(addKeyLabel.c_str(), minHit, ICON_ADD_KEYFRAME, scale),
            measureChipWidth(splitLabel.c_str(), minHit, ICON_SPLIT, scale),
            measureChipWidth(undoLabel.c_str(), minHit, ICON_UNDO, scale),
            measureChipWidth(redoLabel.c_str(), minHit, ICON_REDO, scale),
        });
        float const capsuleW = btnWidth + capPad * 2.0f;
        float const capsuleH = btnHeight * 4.0f + capGap * 3.0f + capPad * 2.0f;

        float const rightBound = drawerOpen ? (safe.minX + safe.width - drawerWidth) : (safe.minX + safe.width);
        float const capsuleX   = std::max(safe.minX + margin, rightBound - margin - capsuleW);
        float const vpTop      = safe.minY + topBarHeight + metrics::toolbarRow();
        float const vpHeight   = std::max(1.0f, viewportHeight - metrics::toolbarRow());
        float const capsuleY   = vpTop + std::max(0.0f, (vpHeight - capsuleH) * 0.5f);

        ImGui::SetNextWindowPos({capsuleX, capsuleY});
        ImGui::SetNextWindowSize({capsuleW, capsuleH});
        editor.mShellOverlayRect = {
            {capsuleX,            capsuleY           },
            {capsuleX + capsuleW, capsuleY + capsuleH}
        };
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 10.0f * scale);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::Begin(
            "##CompactActionCapsule",
            nullptr,
            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove
                | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoSavedSettings
                | ImGuiWindowFlags_NoBackground | panelLayer | bgOverlayBlock
        );
        ImVec2 const capOrigin = ImGui::GetWindowPos();
        ImDrawList*  capDl     = ImGui::GetWindowDrawList();
        capDl->AddRectFilled(
            capOrigin,
            {capOrigin.x + capsuleW, capOrigin.y + capsuleH},
            theme::kOverlayBg,
            10.0f * scale
        );
        capDl->AddRect(
            capOrigin,
            {capOrigin.x + capsuleW, capOrigin.y + capsuleH},
            theme::kBorder,
            10.0f * scale
        );

        ImGui::SetCursorPos({capPad, capPad});
        if (touchActionButton(
                "##capsule-add-key",
                addKeyLabel.c_str(),
                {btnWidth, btnHeight},
                false,
                ctx.state.project != nullptr,
                scale,
                ICON_ADD_KEYFRAME
            )) {
            (void)ctx.commands.addKeyframeAtPlayhead();
        }
        ImGui::SetCursorPos({capPad, capPad + (btnHeight + capGap) * 1.0f});
        if (touchActionButton(
                "##capsule-split",
                splitLabel.c_str(),
                {btnWidth, btnHeight},
                false,
                ctx.commands.canSplitClipAtPlayhead(),
                scale,
                ICON_SPLIT
            )) {
            (void)ctx.commands.splitClipAtPlayhead();
        }
        ImGui::SetCursorPos({capPad, capPad + (btnHeight + capGap) * 2.0f});
        if (touchActionButton(
                "##capsule-undo",
                undoLabel.c_str(),
                {btnWidth, btnHeight},
                false,
                ctx.state.canUndo,
                scale,
                ICON_UNDO
            )) {
            ctx.commands.undo();
        }
        ImGui::SetCursorPos({capPad, capPad + (btnHeight + capGap) * 3.0f});
        if (touchActionButton(
                "##capsule-redo",
                redoLabel.c_str(),
                {btnWidth, btnHeight},
                false,
                ctx.state.canRedo,
                scale,
                ICON_REDO
            )) {
            ctx.commands.redo();
        }
        ImGui::End();
        ImGui::PopStyleVar(2);
    }

    // 6. Touch virtual orbit pad (third-person follow camera)
    if (ctx.tokens.showVirtualJoystick && ctx.state.followingRecordedPlayer && ctx.state.followThirdPerson
        && !drawerOpen) {
        float const margin      = 12.0f * scale;
        float const padDiameter = std::clamp(92.0f * ctx.tokens.dpiScale, 64.0f, std::max(64.0f, viewportHeight * 0.55f));
        std::string const resetLabel = "playback.refactorEditor.compactShell.resetOrbit"_tr();
        std::string const padLabel   = "playback.refactorEditor.compactShell.orbitPad"_tr();
        float const       resetH     = std::max(ImGui::GetFrameHeight(), minHit * 0.75f);
        float const       resetW     = std::max(padDiameter, measureChipWidth(resetLabel.c_str(), minHit, ICON_RESET, scale));
        float const       gap        = 6.0f * scale;
        float const       totalW     = std::max(padDiameter, resetW);
        float const       totalH     = padDiameter + gap + resetH;
        float const       padX       = safe.minX + margin;
        float const       padY       = std::max(
            safe.minY + topBarHeight + metrics::toolbarRow() + margin,
            safe.minY + topBarHeight + viewportHeight - margin - totalH
        );

        ImGui::SetNextWindowPos({padX, padY});
        ImGui::SetNextWindowSize({totalW, totalH});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::Begin(
            "##CompactOrbitPad",
            nullptr,
            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove
                | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoSavedSettings
                | ImGuiWindowFlags_NoBackground | panelLayer | inputBlock
        );
        ImVec2 const winOrigin = ImGui::GetWindowPos();
        float const  circleX   = (totalW - padDiameter) * 0.5f;
        ImGui::SetCursorPos({circleX, 0.0f});
        ImVec2 const circleMin{winOrigin.x + circleX, winOrigin.y};
        ImVec2 const circleCenter{circleMin.x + padDiameter * 0.5f, circleMin.y + padDiameter * 0.5f};
        float const  radius = padDiameter * 0.5f;

        ImGui::InvisibleButton("##orbit-drag-pad", {padDiameter, padDiameter});
        bool const active  = ImGui::IsItemActive();
        bool const hovered = ImGui::IsItemHovered();

        ImVec2 thumbOffset{0.0f, 0.0f};
        if (active && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            ImVec2 const delta = ImGui::GetIO().MouseDelta;
            if (delta.x != 0.0f || delta.y != 0.0f) {
                ctx.commands.adjustThirdPersonOrbit(delta.x * 0.45f, delta.y * 0.45f, 0.0f);
            }
            ImVec2 const mouse = ImGui::GetIO().MousePos;
            ImVec2       diff{mouse.x - circleCenter.x, mouse.y - circleCenter.y};
            float const  lenSq = diff.x * diff.x + diff.y * diff.y;
            float const  maxR  = radius * 0.55f;
            if (lenSq > maxR * maxR && lenSq > 0.0f) {
                float const inv = maxR / std::sqrt(lenSq);
                diff.x *= inv;
                diff.y *= inv;
            }
            thumbOffset = diff;
        }

        ImDrawList* padDl = ImGui::GetWindowDrawList();
        padDl->AddCircleFilled(circleCenter, radius, theme::kOverlayBg, 32);
        padDl->AddCircle(circleCenter, radius, active ? theme::kAccent : hovered ? theme::kButtonBorder : theme::kBorder, 32, 1.5f);
        padDl->AddLine({circleCenter.x - radius * 0.55f, circleCenter.y}, {circleCenter.x + radius * 0.55f, circleCenter.y}, theme::kFineDivider, 1.0f);
        padDl->AddLine({circleCenter.x, circleCenter.y - radius * 0.55f}, {circleCenter.x, circleCenter.y + radius * 0.55f}, theme::kFineDivider, 1.0f);

        ImVec2 const padLabelSize = ImGui::CalcTextSize(padLabel.c_str());
        padDl->AddText(
            {circleCenter.x - padLabelSize.x * 0.5f, circleMin.y + padDiameter - padLabelSize.y - 8.0f * scale},
            theme::kTextDim,
            padLabel.c_str()
        );
        padDl->AddCircleFilled(
            {circleCenter.x + thumbOffset.x, circleCenter.y + thumbOffset.y},
            radius * 0.22f,
            active ? theme::kAccent : theme::withAlpha(theme::kIconActive, 0xc0),
            20
        );

        ImGui::SetCursorPos({(totalW - resetW) * 0.5f, padDiameter + gap});
        if (touchActionButton(
                "##orbit-reset",
                resetLabel.c_str(),
                {resetW, resetH},
                false,
                true,
                scale,
                ICON_RESET
            )) {
            ctx.commands.resetThirdPersonOrbit();
        }
        ImGui::End();
        ImGui::PopStyleVar();
    }

    // 7. Slide-over translucent right inspector drawer + dimmed backdrop
    if (drawerOpen) {
        float const drawerTop = safe.minY + topBarHeight;
        float const drawerH   = std::max(1.0f, safe.height - topBarHeight);
        float const backdropW = std::max(0.0f, safe.width - drawerWidth);
        if (backdropW > 0.0f) {
            ImGui::SetNextWindowPos({safe.minX, drawerTop});
            ImGui::SetNextWindowSize({backdropW, drawerH});
            ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
            ImGui::Begin(
                "##CompactDetailsBackdrop",
                nullptr,
                ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove
                    | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse
                    | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground | inputBlock
            );
            ImGui::GetWindowDrawList()->AddRectFilled(
                {safe.minX, drawerTop},
                {safe.minX + backdropW, drawerTop + drawerH},
                theme::kModalDim
            );
            if (ImGui::InvisibleButton("##compact-drawer-backdrop", {backdropW, drawerH})) {
                ctx.commands.setInspectorDrawerOpen(false);
            }
            ImGui::End();
            ImGui::PopStyleVar();
        }

        ImVec4 drawerBg = ImGui::ColorConvertU32ToFloat4(theme::kBgPanel);
        drawerBg.w      = 0.92f;
        ImGui::PushStyleColor(ImGuiCol_WindowBg, drawerBg);
        float const drawerX = safe.minX + safe.width - drawerWidth;
        ImGui::SetNextWindowPos({drawerX, drawerTop});
        ImGui::SetNextWindowSize({drawerWidth, drawerH});
        ImGui::Begin(
            "##CompactDetailsDrawer",
            nullptr,
            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove
                | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings | inputBlock
        );
        editor.mDetailsPanel.exportPage().setPreviewArea(
            {safe.minX, safe.minY + topBarHeight},
            {safe.minX + safe.width, safe.minY + topBarHeight + viewportHeight},
            drawerX
        );
        editor.mDetailsPanel.draw(ctx);
        ImGui::End();
        ImGui::PopStyleColor();
    }

    ImGui::PopStyleVar();
}

} // namespace playback::editor::ui
