#include "playback/editor/ui/shells/CompactMenuModal.h"

#include "playback/core/i18n/I18n.h"
#include "playback/core/replay/ReplayTypes.h"
#include "playback/core/ui/AdaptiveLayoutSolver.h"
#include "playback/editor/graphics/ReplayUILayout.h"
#include "playback/editor/ui/EditorFrameContext.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/components/Widgets.h"
#include "playback/editor/ui/iconfont.h"
#include "playback/editor/ui/panels/DetailsPanel.h"
#include "playback/editor/ui/panels/StatusBarText.h"
#include "playback/editor/ui/shells/EditorShellPanels.h"
#include "playback/exporting/ExportTypes.h"

#include "imgui.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <string>
#include <utility>

namespace playback::editor::ui {
namespace {

using namespace playback::i18n::literals;

std::string formatSpeedLabel(float speed) {
    char buf[24]{};
    if (std::abs(speed - std::round(speed)) < 0.001f) {
        std::snprintf(buf, sizeof(buf), "%.0fx", speed);
    } else if (std::abs(speed * 10.0f - std::round(speed * 10.0f)) < 0.001f) {
        std::snprintf(buf, sizeof(buf), "%.1fx", speed);
    } else {
        std::snprintf(buf, sizeof(buf), "%.2fx", speed);
    }
    return buf;
}

bool drawMenuTile(
    char const*        id,
    char const*        icon,
    std::string const& label,
    std::string const& badge,
    ImU32              iconColor,
    float              width,
    float              height,
    float              s,
    bool               enabled,
    bool               highlighted = false
) {
    ImVec2 const pos = ImGui::GetCursorScreenPos();
    ImVec2 const max{pos.x + width, pos.y + height};
    auto*        drawList = ImGui::GetWindowDrawList();

    bool clicked = false;
    bool hovered = false;
    bool held    = false;

    ImGui::BeginDisabled(!enabled);
    ImGui::PushID(id);
    if (ImGui::InvisibleButton("##tile", {width, height})) {
        clicked = true;
    }
    hovered = ImGui::IsItemHovered();
    held    = ImGui::IsItemActive();
    ImGui::PopID();
    ImGui::EndDisabled();

    ImU32 bg      = IM_COL32(255, 255, 255, 10);
    ImU32 border  = theme::kGlassBorder;
    ImU32 textCol = theme::kText;
    ImU32 icCol   = iconColor;

    if (!enabled) {
        bg      = IM_COL32(255, 255, 255, 5);
        border  = IM_COL32(255, 255, 255, 12);
        textCol = theme::kButtonDisabledText;
        icCol   = theme::kButtonDisabledText;
    } else if (highlighted) {
        bg      = held ? theme::kButtonPrimaryActive : (hovered ? theme::kButtonPrimaryHover : theme::kButtonPrimary);
        border  = theme::kButtonPrimaryBorder;
        textCol = theme::kButtonPrimaryText;
        icCol   = theme::kButtonPrimaryText;
    } else if (held) {
        bg     = IM_COL32(255, 255, 255, 32);
        border = theme::kGlassBorderHi;
    } else if (hovered) {
        bg     = IM_COL32(255, 255, 255, 20);
        border = theme::kGlassBorderHi;
    }

    float const rounding = 12.0f * s;
    drawList->AddRectFilled(pos, max, bg, rounding);
    drawList->AddRect(pos, max, border, rounding, 0, 1.0f);
    if (enabled && width > 16.0f * s) {
        float const sheenInset = std::min(rounding * 0.6f, width * 0.25f);
        drawList->AddLine(
            {pos.x + sheenInset, pos.y + 1.0f},
            {max.x - sheenInset, pos.y + 1.0f},
            IM_COL32(255, 255, 255, 18),
            1.0f
        );
    }

    float const padX    = 18.0f * s;
    float const centerY = (pos.y + max.y) * 0.5f;
    float const iconW   = metrics::iconGlyph();
    if (icon != nullptr && icon[0] != '\0') {
        widgets::drawIconAtCentre(drawList, icon, {pos.x + padX + iconW * 0.5f, centerY}, icCol);
    }

    float const textX  = pos.x + padX + (icon != nullptr && icon[0] != '\0' ? iconW + 12.0f * s : 0.0f);
    float       rightX = max.x - padX;
    if (!badge.empty()) {
        ImVec2 const badgeSz  = ImGui::CalcTextSize(badge.c_str());
        float const  pillPadX = 8.0f * s;
        float const  pillH    = std::max(badgeSz.y + 6.0f * s, 24.0f * s);
        float const  pillW    = badgeSz.x + pillPadX * 2.0f;
        ImVec2 const pillMin{rightX - pillW, centerY - pillH * 0.5f};
        ImVec2 const pillMax{rightX, centerY + pillH * 0.5f};
        drawList->AddRectFilled(pillMin, pillMax, IM_COL32(0xff, 0xff, 0xff, enabled ? 0x16 : 0x0a), pillH * 0.5f);
        drawList->AddText(
            {pillMin.x + pillPadX, widgets::textYForCentre(centerY, badge.c_str())},
            enabled ? theme::kTextSecondary : theme::kButtonDisabledText,
            badge.c_str()
        );
        rightX = pillMin.x - 10.0f * s;
    }

    drawList->PushClipRect({textX, pos.y}, {std::max(textX, rightX), max.y}, true);
    drawList->AddText({textX, widgets::textYForCentre(centerY, label.c_str())}, textCol, label.c_str());
    drawList->PopClipRect();

    return clicked && enabled;
}

bool drawIconHeaderButton(char const* id, char const* icon, float size) {
    ImVec2 const pos = ImGui::GetCursorScreenPos();
    ImVec2 const max{pos.x + size, pos.y + size};
    auto*        drawList = ImGui::GetWindowDrawList();

    ImGui::PushID(id);
    bool const clicked = ImGui::InvisibleButton("##hdr-btn", {size, size});
    bool const hovered = ImGui::IsItemHovered();
    bool const held    = ImGui::IsItemActive();
    ImGui::PopID();

    if (hovered || held) {
        ImVec2 const centre{(pos.x + max.x) * 0.5f, (pos.y + max.y) * 0.5f};
        drawList->AddCircleFilled(
            centre,
            size * 0.5f,
            held ? IM_COL32(255, 255, 255, 34) : IM_COL32(255, 255, 255, 20),
            24
        );
    }
    ImU32 const col = (hovered || held) ? theme::kText : theme::kTextSecondary;
    widgets::drawIconAtCentre(drawList, icon, {(pos.x + max.x) * 0.5f, (pos.y + max.y) * 0.5f}, col);
    return clicked;
}

} // namespace

void CompactMenuModal::resetSubpage() noexcept { mSubpage = Subpage::Root; }

void CompactMenuModal::openKeyframeInspector(EditorFrameContext const& ctx) {
    mSubpage = Subpage::KeyframeParams;
    ctx.dispatch(state::editor::actions::OpenCompactMenu{});
}

void CompactMenuModal::draw(EditorShellPanels& panels, EditorFrameContext const& ctx, bool* escapeConsumed) {
    if (ctx.ui.activeModal != state::editor::EditorModal::CompactMenu) {
        mSubpage = Subpage::Root;
        return;
    }

    ImGuiIO const& io          = ImGui::GetIO();
    ImVec2 const   displaySize = io.DisplaySize;
    if (displaySize.x <= 1.0f || displaySize.y <= 1.0f) {
        return;
    }

    bool const keyframeParams = mSubpage == Subpage::KeyframeParams;
    bool       closeMenu      = keyframeParams && status_bar::countSelection(ctx.selection).keyframes == 0;
    bool       backToRoot     = false;

    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        widgets::consumeEscape();
        if (escapeConsumed != nullptr) {
            *escapeConsumed = true;
        }
        if (mSubpage == Subpage::Root || keyframeParams) {
            closeMenu = true;
        } else {
            backToRoot = true;
        }
    }

    // Full-screen dimming scrim; clicks outside the modal dismiss the menu.
    constexpr float kScrimAlpha = 0.62f;
    ImGui::SetNextWindowPos({0.0f, 0.0f}, ImGuiCond_Always);
    ImGui::SetNextWindowSize(displaySize, ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, IM_COL32(0, 0, 0, static_cast<int>(kScrimAlpha * 255.0f)));
    constexpr ImGuiWindowFlags kScrimFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove
                                           | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing
                                           | ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNav;
    if (ImGui::Begin("##CompactMenuScrim", nullptr, kScrimFlags)) {
        if (ImGui::InvisibleButton("##compact-menu-scrim-dismiss", displaySize)) {
            closeMenu = true;
        }
    }
    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(3);

    // Keep the centered modal strictly clear of the native top exclusion rect and safe area bottom.
    core::ui::RectF safeRect = !ctx.layoutSolution.safeRect.empty() ? ctx.layoutSolution.safeRect
                                                                    : core::ui::computeSafeRect(ctx.displayMetrics);
    if (safeRect.empty()) {
        safeRect = {0.0f, 0.0f, displaySize.x, displaySize.y};
    }
    float const s      = editor::ui::resolveCompactShellScale(ctx.uiMetrics.scale, safeRect.w, safeRect.h);
    float const minTop = std::max(safeRect.y, ctx.layoutSolution.nativeTopExclusionRect.bottom() + 6.0f * s);
    float const maxBot = std::max(minTop + 1.0f, safeRect.bottom());

    float const pad     = (mSubpage == Subpage::Root) ? 20.0f * s : 24.0f * s;
    float const targetW = (mSubpage == Subpage::Root) ? 680.0f * s : 656.0f * s;
    float const targetH = (mSubpage == Subpage::Root) ? 456.0f * s : 432.0f * s;
    float const modalW  = std::min(targetW, std::max(1.0f, safeRect.w - 16.0f * s));
    float const modalH  = std::min(targetH, std::max(1.0f, maxBot - minTop));
    float const modalX  = safeRect.x + (safeRect.w - modalW) * 0.5f;
    float const availH  = maxBot - minTop;
    float const modalY  = std::clamp(minTop + (availH - modalH) * 0.5f, minTop, maxBot - modalH);

    ImGui::SetNextWindowPos({modalX, modalY}, ImGuiCond_Always);
    ImGui::SetNextWindowSize({modalW, modalH}, ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {pad, pad});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 16.0f * s);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, theme::kBgPanel);
    ImGui::PushStyleColor(ImGuiCol_Border, theme::kBorder);

    constexpr ImGuiWindowFlags kModalFlags =
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse
        | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;

    bool innerDrawerClose = false;

    if (ImGui::Begin("##CompactMenuModal", nullptr, kModalFlags)) {
        float const  innerW     = ImGui::GetContentRegionAvail().x;
        float const  headerH    = (mSubpage == Subpage::Root) ? 56.0f * s : 72.0f * s;
        float const  btnSz      = std::min(headerH - 12.0f * s, 44.0f * s);
        ImVec2 const hdrStart   = ImGui::GetCursorScreenPos();
        float const  hdrCenterY = hdrStart.y + headerH * 0.5f;

        if (keyframeParams) {
            // The selection drawer supplies its own header and close button.
            if (!closeMenu) {
                panels.details.setActivePage(state::editor::InspectorPage::Selection);
                panels.details.draw(ctx, DetailsPanel::ChromeMode::DrawerHeader, &innerDrawerClose);
            }
        } else if (mSubpage == Subpage::Root) {
            std::string const title = "playback.refactorEditor.compact.menuTitle"_tr();
            ImGui::GetWindowDrawList()->AddText(
                {hdrStart.x, widgets::textYForCentre(hdrCenterY, title.c_str())},
                theme::kText,
                title.c_str()
            );
            ImGui::SetCursorScreenPos({hdrStart.x + innerW - btnSz, hdrCenterY - btnSz * 0.5f});
            if (drawIconHeaderButton("##compact-menu-close", ICON_CLOSE, btnSz)) {
                closeMenu = true;
            }
            ImGui::SetCursorScreenPos({hdrStart.x, hdrStart.y + headerH});

            float const colGap = 12.0f * s;
            float const rowGap = 10.0f * s;
            float const cellW  = std::max(1.0f, (innerW - colGap) * 0.5f);
            float const cellH  = 72.0f * s;

            bool const canExport  = state::editor::canOpenExport(ctx.ui);
            bool const hasReceipt = ctx.ui.exportUi.hasLastCompletedExport;

            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
            if (ImGui::BeginChild(
                    "##CompactMenuGrid",
                    {0.0f, 0.0f},
                    ImGuiChildFlags_None,
                    ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse
                )) {
                float const rowStep = cellH + rowGap;

                // Row 1: Export | Recent Result
                ImGui::SetCursorPos({0.0f, 0.0f});
                if (drawMenuTile(
                        "export",
                        ICON_EXPORT,
                        "playback.refactorEditor.compactShell.export"_tr(),
                        {},
                        theme::kAccent,
                        cellW,
                        cellH,
                        s,
                        canExport
                    )) {
                    ctx.dispatch(state::editor::actions::OpenExportDialog{});
                }
                ImGui::SetCursorPos({cellW + colGap, 0.0f});
                if (drawMenuTile(
                        "recent-result",
                        ICON_FILE_VIDEO,
                        "playback.refactorEditor.export.recentResult"_tr(),
                        {},
                        theme::kTextSecondary,
                        cellW,
                        cellH,
                        s,
                        hasReceipt
                    )) {
                    ctx.dispatch(state::editor::actions::OpenExportReceiptModal{});
                }

                // Row 2: Camera Props | World
                ImGui::SetCursorPos({0.0f, rowStep});
                if (drawMenuTile(
                        "camera-props",
                        ICON_CAMERA,
                        "playback.refactorEditor.compact.cameraProps"_tr(),
                        {},
                        theme::kKeyframeFirstPerson,
                        cellW,
                        cellH,
                        s,
                        true
                    )) {
                    mSubpage = Subpage::CameraProps;
                    panels.details.setActivePage(state::editor::InspectorPage::Selection);
                    ctx.dispatch(state::editor::actions::SetInspectorPage{state::editor::InspectorPage::Selection});
                }
                ImGui::SetCursorPos({cellW + colGap, rowStep});
                if (drawMenuTile(
                        "world",
                        ICON_WORLD,
                        "playback.refactorEditor.compactShell.world"_tr(),
                        {},
                        theme::kTimeOfDayAccent,
                        cellW,
                        cellH,
                        s,
                        true
                    )) {
                    mSubpage = Subpage::World;
                    panels.details.setActivePage(state::editor::InspectorPage::World);
                    ctx.dispatch(state::editor::actions::SetInspectorPage{state::editor::InspectorPage::World});
                }

                // Row 3: Settings | Playback Speed
                ImGui::SetCursorPos({0.0f, rowStep * 2.0f});
                if (drawMenuTile(
                        "settings",
                        ICON_SETTINGS,
                        "playback.refactorEditor.compactShell.settings"_tr(),
                        {},
                        theme::kTextSecondary,
                        cellW,
                        cellH,
                        s,
                        true
                    )) {
                    ctx.dispatch(state::editor::actions::OpenSettingsModal{});
                }
                ImGui::SetCursorPos({cellW + colGap, rowStep * 2.0f});
                if (drawMenuTile(
                        "playback-speed",
                        ICON_CLOCK,
                        "playback.refactorEditor.compact.playbackSpeed"_tr(),
                        formatSpeedLabel(ctx.state.playbackSpeed),
                        theme::kSpeedSlow,
                        cellW,
                        cellH,
                        s,
                        true
                    )) {
                    mSubpage = Subpage::Speed;
                }

                // Row 4: Save | Back to List
                std::string const saveBadge =
                    ctx.state.persistence.dirty ? "playback.refactorEditor.compactShell.unsaved"_tr() : std::string{};
                ImGui::SetCursorPos({0.0f, rowStep * 3.0f});
                if (drawMenuTile(
                        "save",
                        ICON_SAVE,
                        "playback.refactorEditor.compactShell.save"_tr(),
                        saveBadge,
                        ctx.state.persistence.dirty ? theme::kWarning : theme::kSuccess,
                        cellW,
                        cellH,
                        s,
                        true
                    )) {
                    ctx.submitAction({state::EditorActionType::SaveProject});
                    closeMenu = true;
                }
                ImGui::SetCursorPos({cellW + colGap, rowStep * 3.0f});
                if (drawMenuTile(
                        "back-to-list",
                        ICON_BACK,
                        "playback.refactorEditor.compact.backToList"_tr(),
                        {},
                        theme::kError,
                        cellW,
                        cellH,
                        s,
                        true
                    )) {
                    ctx.submitAction({state::EditorActionType::StopReplay});
                    closeMenu = true;
                }
            }
            ImGui::EndChild();
            ImGui::PopStyleVar();
        } else {
            std::string subTitle;
            switch (mSubpage) {
            case Subpage::CameraProps:
                subTitle = "playback.refactorEditor.compact.cameraProps"_tr();
                break;
            case Subpage::World:
                subTitle = "playback.refactorEditor.compactShell.world"_tr();
                break;
            case Subpage::Speed:
                subTitle = "playback.refactorEditor.compact.playbackSpeed"_tr();
                break;
            case Subpage::KeyframeParams:
            case Subpage::Root:
            default:
                break;
            }

            // Fixed subpage header with back arrow on the left and close on the right.
            ImGui::SetCursorScreenPos({hdrStart.x, hdrCenterY - btnSz * 0.5f});
            if (drawIconHeaderButton("##compact-menu-back", ICON_BACK, btnSz)) {
                backToRoot = true;
            }
            float const titleX = hdrStart.x + btnSz + 10.0f * s;
            ImGui::GetWindowDrawList()->AddText(
                {titleX, widgets::textYForCentre(hdrCenterY, subTitle.c_str())},
                theme::kText,
                subTitle.c_str()
            );
            ImGui::SetCursorScreenPos({hdrStart.x + innerW - btnSz, hdrCenterY - btnSz * 0.5f});
            if (drawIconHeaderButton("##compact-menu-close-sub", ICON_CLOSE, btnSz)) {
                closeMenu = true;
            }
            ImGui::SetCursorScreenPos({hdrStart.x, hdrStart.y + headerH});

            if (mSubpage == Subpage::CameraProps) {
                bool const flyActive = !ctx.ui.autoPreviewEnabled;
                if (drawMenuTile(
                        "toggle-fly-cam",
                        ICON_CAMERA,
                        "playback.refactorEditor.compactShell.flyCam"_tr(),
                        flyActive ? "playback.refactorEditor.compactShell.cameraFree"_tr()
                                  : "playback.refactorEditor.compactShell.previewToggle"_tr(),
                        flyActive ? theme::kAccent : theme::kTextSecondary,
                        innerW,
                        52.0f * s,
                        s,
                        true,
                        flyActive
                    )) {
                    ctx.dispatch(state::editor::actions::SetAutoPreviewEnabled{flyActive});
                }
                ImGui::Dummy({0.0f, 8.0f * s});
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
                if (ImGui::BeginChild(
                        "##CompactMenuCameraBody",
                        {0.0f, 0.0f},
                        ImGuiChildFlags_None,
                        ImGuiWindowFlags_NoBackground
                    )) {
                    ImGui::TextUnformatted("playback.refactorEditor.viewport.guides"_tr().c_str());
                    float const gap = 12.0f * s;
                    float const tileW = std::max(1.0f, (ImGui::GetContentRegionAvail().x - 2.0f * gap) / 3.0f);
                    auto next = ctx.ui.compositionGuides;
                    auto guideTile = [&](char const* id, std::string const& label, bool& active) {
                        if (drawMenuTile(id, nullptr, label, {}, theme::kAccent, tileW, 52.0f * s, s, true, active)) {
                            active = !active;
                            ctx.dispatch(state::editor::actions::SetCompositionGuides{next});
                        }
                    };
                    guideTile("guide-thirds", "playback.refactorEditor.viewport.guideThirds"_tr(), next.thirds);
                    ImGui::SameLine(0.0f, gap);
                    guideTile("guide-centre", "playback.refactorEditor.viewport.guideCentre"_tr(), next.centre);
                    ImGui::SameLine(0.0f, gap);
                    guideTile("guide-safe", "playback.refactorEditor.viewport.guideSafe"_tr(), next.safe);
                    ImGui::Dummy({0.0f, 8.0f * s});
                    panels.details.draw(ctx, DetailsPanel::ChromeMode::CompactTabs, &innerDrawerClose);
                }
                ImGui::EndChild();
                ImGui::PopStyleVar();
            } else if (mSubpage == Subpage::World) {
                panels.details.setActivePage(state::editor::InspectorPage::World);
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
                if (ImGui::BeginChild(
                        "##CompactMenuWorldBody",
                        {0.0f, 0.0f},
                        ImGuiChildFlags_None,
                        ImGuiWindowFlags_NoBackground
                    )) {
                    panels.details.draw(ctx, DetailsPanel::ChromeMode::CompactTabs, &innerDrawerClose);
                }
                ImGui::EndChild();
                ImGui::PopStyleVar();
            } else if (mSubpage == Subpage::Speed) {
                static constexpr std::array<float, 5> kSpeeds{0.2f, 0.5f, 1.0f, 2.0f, 5.0f};
                static_assert(std::ranges::includes(core::replay::PlaybackSpeeds, kSpeeds));
                float const                           gap  = 10.0f * s;
                float const                           btnW = std::max(
                    1.0f,
                    (innerW - gap * static_cast<float>(kSpeeds.size() - 1)) / static_cast<float>(kSpeeds.size())
                );
                float const btnH = 72.0f * s;
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
                if (ImGui::BeginChild(
                        "##CompactMenuSpeedBody",
                        {0.0f, 0.0f},
                        ImGuiChildFlags_None,
                        ImGuiWindowFlags_NoBackground
                    )) {
                    ImGui::Dummy({0.0f, 16.0f * s});
                    for (std::size_t i = 0; i < kSpeeds.size(); ++i) {
                        if (i > 0) {
                            ImGui::SameLine(0.0f, gap);
                        }
                        float const spd      = kSpeeds[i];
                        bool const  selected = std::abs(ctx.state.playbackSpeed - spd) < 0.001f;
                        std::string label    = formatSpeedLabel(spd);
                        ImGui::PushID(static_cast<int>(i));
                        if (ImGui::InvisibleButton("##speed-opt", {btnW, btnH})) {
                            state::EditorAction action{state::EditorActionType::SetPlaybackSpeed};
                            action.speed = spd;
                            ctx.submitAction(std::move(action));
                            backToRoot = true;
                        }
                        bool const   hovered = ImGui::IsItemHovered();
                        bool const   held    = ImGui::IsItemActive();
                        ImVec2 const pMin    = ImGui::GetItemRectMin();
                        ImVec2 const pMax    = ImGui::GetItemRectMax();
                        auto*        dl      = ImGui::GetWindowDrawList();
                        ImU32 const  bg      = selected
                                                 ? (held ? theme::kButtonPrimaryActive
                                                         : (hovered ? theme::kButtonPrimaryHover : theme::kButtonPrimary))
                                                 : (held ? theme::kSurfaceActive
                                                         : (hovered ? theme::kSurfaceHover : theme::kSurfaceInteractive));
                        ImU32 const  border  = selected ? theme::kButtonPrimaryBorder : theme::kBorder;
                        ImU32 const  tCol    = selected ? theme::kButtonPrimaryText : theme::kText;
                        dl->AddRectFilled(pMin, pMax, bg, 10.0f * s);
                        dl->AddRect(pMin, pMax, border, 10.0f * s, 0, 1.0f);
                        ImVec2 const ts = ImGui::CalcTextSize(label.c_str());
                        float const  cx = (pMin.x + pMax.x) * 0.5f;
                        float const  cy = (pMin.y + pMax.y) * 0.5f;
                        dl->AddText(
                            {std::round(cx - ts.x * 0.5f), widgets::textYForCentre(cy, label.c_str())},
                            tCol,
                            label.c_str()
                        );
                        ImGui::PopID();
                    }
                }
                ImGui::EndChild();
                ImGui::PopStyleVar();
            }
        }
    }
    ImGui::End();
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);

    if (innerDrawerClose) {
        closeMenu = true;
    }

    if (closeMenu) {
        mSubpage = Subpage::Root;
        ctx.dispatch(state::editor::actions::CloseActiveModal{});
    } else if (backToRoot) {
        mSubpage = Subpage::Root;
    }
}

} // namespace playback::editor::ui
