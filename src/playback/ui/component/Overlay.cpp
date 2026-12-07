#include "playback/ui/component/Overlay.h"

#include "playback/ui/foundation/Context.h"
#include "playback/ui/foundation/Interaction.h"

#include <imgui.h>

#include <algorithm>
#include <cfloat>
#include <unordered_map>

namespace playback::ui {

namespace {

std::unordered_map<ImGuiID, core::ui::RectF>& anchorMap() {
    static thread_local std::unordered_map<ImGuiID, core::ui::RectF> anchors;
    return anchors;
}

} // namespace

void openAnchoredPopup(char const* id, core::ui::RectF anchorRect) {
    ImGuiID const popupId = ImGui::GetID(id);
    anchorMap()[popupId]  = anchorRect;
    ImGui::OpenPopup(id);
}

bool beginAnchoredPopup(char const* id, float minWidthPx) {
    auto const& theme = ctx().theme;
    float const u     = theme.unit();

    ImGuiID const popupId = ImGui::GetID(id);
    auto const&   anchors = anchorMap();
    if (auto const it = anchors.find(popupId); it != anchors.end()) {
        core::ui::RectF const& anchor   = it->second;
        ImVec2 const           display  = ImGui::GetIO().DisplaySize;
        float const            gap      = 4.0f * u;
        bool const             placeUp  = (display.y > 0.0f) && (anchor.bottom() + 180.0f * u > display.y) &&
                                          (anchor.y > display.y * 0.5f);
        ImVec2 const           pos      = placeUp
                                              ? ImVec2(anchor.x, anchor.y - gap)
                                              : ImVec2(anchor.x, anchor.bottom() + gap);
        ImVec2 const           pivot    = placeUp ? ImVec2(0.0f, 1.0f) : ImVec2(0.0f, 0.0f);
        ImGui::SetNextWindowPos(pos, ImGuiCond_Appearing, pivot);
    }

    if (minWidthPx > 0.0f) {
        ImGui::SetNextWindowSizeConstraints(
            ImVec2(minWidthPx, 0.0f),
            ImVec2(FLT_MAX, FLT_MAX)
        );
    }

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(theme.dimens.spaceXs, theme.dimens.spaceXs));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, theme.shapes.medium);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, toImVec4(theme.colors.surfaceContainerHigh));
    ImGui::PushStyleColor(ImGuiCol_Border, toImVec4(theme.colors.outlineVariant));

    ImGuiWindowFlags const flags =
        ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings;
    if (!ImGui::BeginPopup(id, flags)) {
        ImGui::PopStyleColor(2);
        ImGui::PopStyleVar(3);
        return false;
    }

    ImVec2 const winPos  = ImGui::GetWindowPos();
    ImVec2 const winSize = ImGui::GetWindowSize();
    float const  shadow  = 10.0f * u;
    ImGui::GetBackgroundDrawList()->AddRectFilled(
        ImVec2(winPos.x - shadow * 0.25f, winPos.y + shadow * 0.35f),
        ImVec2(winPos.x + winSize.x + shadow * 0.25f, winPos.y + winSize.y + shadow * 0.75f),
        toImU32(core::ui::Rgba8{0, 0, 0, 80}),
        theme.shapes.medium + shadow * 0.25f
    );

    return true;
}

void endAnchoredPopup() {
    ImGui::EndPopup();
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);
}

bool menuItem(
    char const*      id,
    std::string_view label,
    char const*      icon,
    bool             enabled,
    bool             danger,
    char const*      shortcut
) {
    auto const& theme  = ctx().theme;
    float const u      = theme.unit();
    float const rowH   = theme.dimens.listItemHeight;
    float const rowW   = std::max(ImGui::GetContentRegionAvail().x, 120.0f * u);
    ImVec2 const pos   = ImGui::GetCursorScreenPos();

    core::ui::RectF const rowRect{pos.x, pos.y, rowW, rowH};
    InteractionOptions    opts{};
    opts.enabled       = enabled;
    opts.advanceCursor = true;
    auto const res     = interact(id, rowRect, opts);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (enabled && res.state != core::ui::InteractionState::None) {
        auto const hoverCol = theme.colors.applyInteractionState(
            core::ui::Rgba8{0, 0, 0, 0},
            danger ? theme.colors.danger : theme.colors.onSurface,
            res.state
        );
        dl->AddRectFilled(
            ImVec2(rowRect.x, rowRect.y),
            ImVec2(rowRect.right(), rowRect.bottom()),
            toImU32(hoverCol),
            theme.shapes.extraSmall
        );
    }

    core::ui::Rgba8 fg = danger ? theme.colors.danger : theme.colors.onSurface;
    core::ui::Rgba8 sc = theme.colors.onSurfaceMuted;
    if (!enabled) {
        fg = fg.withAlpha(core::ui::Palette::kDisabledFgAlpha);
        sc = sc.withAlpha(core::ui::Palette::kDisabledFgAlpha);
    }

    float const padX = theme.dimens.spaceSm;
    float       cx   = rowRect.x + padX;
    if (icon != nullptr && icon[0] != '\0') {
        ImVec2 const iconSz = ImGui::CalcTextSize(icon);
        dl->AddText(
            ImVec2(cx, rowRect.y + (rowH - iconSz.y) * 0.5f),
            toImU32(fg),
            icon
        );
        cx += iconSz.x + theme.dimens.spaceSm;
    }

    float rightLimit = rowRect.right() - padX;
    if (shortcut != nullptr && shortcut[0] != '\0') {
        ImVec2 const scSz = ImGui::CalcTextSize(shortcut);
        float const  scX  = rowRect.right() - padX - scSz.x;
        dl->AddText(
            ImVec2(scX, rowRect.y + (rowH - scSz.y) * 0.5f),
            toImU32(sc),
            shortcut
        );
        rightLimit = std::max(cx, scX - theme.dimens.spaceMd);
    }

    if (!label.empty()) {
        ImVec4 const clipRect(cx, rowRect.y, rightLimit, rowRect.bottom());
        dl->AddText(
            ImGui::GetFont(),
            ImGui::GetFontSize(),
            ImVec2(cx, rowRect.y + (rowH - ImGui::GetTextLineHeight()) * 0.5f),
            toImU32(fg),
            label.data(),
            label.data() + label.size(),
            0.0f,
            &clipRect
        );
    }

    if (res.clicked && enabled) {
        ImGui::CloseCurrentPopup();
        return true;
    }
    return false;
}

void tooltip(char const* text) {
    auto const& c = ctx();
    if (!c.uiMetrics.enableHoverTooltips || text == nullptr || text[0] == '\0') {
        return;
    }

    ImVec2 const mousePos = ImGui::GetIO().MousePos;
    ImVec2 const display  = ImGui::GetIO().DisplaySize;
    if (!ImGui::IsMousePosValid(&mousePos) || mousePos.x < 0.0f || mousePos.y < 0.0f || mousePos.x > display.x
        || mousePos.y > display.y) {
        return;
    }

    auto const&  theme   = c.theme;
    float const  u       = theme.unit();
    float const  padX    = theme.dimens.spaceSm;
    float const  padY    = theme.dimens.spaceXs;
    ImVec2 const textSz  = ImGui::CalcTextSize(text);
    float const  boxW    = textSz.x + padX * 2.0f;
    float const  boxH    = textSz.y + padY * 2.0f;
    float const  margin  = 8.0f * u;

    ImVec2 pos(mousePos.x + 12.0f * u, mousePos.y + 16.0f * u);
    if (display.x > boxW + margin * 2.0f) {
        pos.x = std::clamp(pos.x, margin, display.x - boxW - margin);
    }
    if (display.y > boxH + margin * 2.0f) {
        pos.y = std::clamp(pos.y, margin, display.y - boxH - margin);
    }

    ImDrawList* dl = ImGui::GetForegroundDrawList();
    dl->AddRectFilled(
        pos,
        ImVec2(pos.x + boxW, pos.y + boxH),
        toImU32(theme.colors.surfaceContainerHighest),
        theme.shapes.small
    );
    dl->AddRect(
        pos,
        ImVec2(pos.x + boxW, pos.y + boxH),
        toImU32(theme.colors.outlineVariant),
        theme.shapes.small,
        0,
        1.0f
    );
    dl->AddText(
        ImVec2(pos.x + padX, pos.y + padY),
        toImU32(theme.colors.onSurface),
        text
    );
}

void drawToast(std::string_view text, core::ui::RectF viewportRect, float alpha01) {
    if (text.empty() || alpha01 <= 0.01f || viewportRect.empty()) {
        return;
    }

    auto const&  theme  = ctx().theme;
    float const  u      = theme.unit();
    float const  alpha  = std::clamp(alpha01, 0.0f, 1.0f);
    ImVec2 const textSz = ImGui::CalcTextSize(text.data(), text.data() + text.size());
    float const  pillH  = std::max(textSz.y + theme.dimens.spaceSm * 2.0f, 32.0f * u);
    float const  pillW  = textSz.x + theme.dimens.spaceLg * 2.0f;
    float const  x      = viewportRect.x + (viewportRect.w - pillW) * 0.5f;
    float const  y      = viewportRect.bottom() - 48.0f * u - pillH;

    ImDrawList* dl = ImGui::GetForegroundDrawList();
    dl->AddRectFilled(
        ImVec2(x, y),
        ImVec2(x + pillW, y + pillH),
        toImU32(theme.colors.glassSurfaceElevated.withAlpha(alpha * 0.92f)),
        pillH * 0.5f
    );
    dl->AddRect(
        ImVec2(x, y),
        ImVec2(x + pillW, y + pillH),
        toImU32(theme.colors.outlineVariant.withAlpha(alpha)),
        pillH * 0.5f,
        0,
        1.0f
    );
    dl->AddText(
        ImVec2(x + (pillW - textSz.x) * 0.5f, y + (pillH - textSz.y) * 0.5f),
        toImU32(theme.colors.onSurface.withAlpha(alpha)),
        text.data(),
        text.data() + text.size()
    );
}

} // namespace playback::ui
