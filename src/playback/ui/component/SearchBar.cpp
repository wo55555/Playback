#include "playback/ui/component/SearchBar.h"

#include "imgui.h"
#include "playback/ui/foundation/Context.h"
#include "playback/ui/foundation/Interaction.h"
#include "playback/ui/foundation/Painter.h"
#include "playback/ui/icon/Icons.h"

#include <algorithm>

namespace playback::ui {
namespace {

int inputTextResizeCallback(ImGuiInputTextCallbackData* data) {
    if (data->EventFlag == ImGuiInputTextFlags_CallbackResize) {
        auto* str = static_cast<std::string*>(data->UserData);
        str->resize(static_cast<std::size_t>(data->BufTextLen));
        data->Buf = str->data();
    }
    return 0;
}

} // namespace

bool searchBar(char const* id, std::string& query, SearchBarProps const& props) {
    auto const& theme  = ctx().theme;
    auto const& colors = theme.colors;
    float const u      = theme.unit();

    float const height   = props.heightPx > 0.0f ? props.heightPx : theme.dimens.searchBarHeight;
    float const width    = props.widthPx > 0.0f ? props.widthPx : std::max(height, ImGui::GetContentRegionAvail().x);
    float const rounding = core::ui::resolveShapeRadius(props.shape, height, u);
    float const padX     = theme.dimens.spaceMd;
    float const gap      = theme.dimens.spaceSm;

    ImVec2 const          cursorPos = ImGui::GetCursorScreenPos();
    core::ui::RectF const barRect{cursorPos.x, cursorPos.y, width, height};
    ImDrawList* const     draw = ImGui::GetWindowDrawList();

    draw->AddRectFilled(
        {barRect.x, barRect.y},
        {barRect.right(), barRect.bottom()},
        toImU32(colors.surfaceContainerLowest),
        rounding
    );

    ImVec2 const          searchIconSz = ImGui::CalcTextSize(ICON_SEARCH);
    core::ui::Rgba8 const iconCol      = props.enabled
                                           ? colors.onSurfaceVariant
                                           : colors.onSurfaceVariant.withAlpha(core::ui::Palette::kDisabledFgAlpha);
    draw->AddText(
        {barRect.x + padX, barRect.y + (height - searchIconSz.y) * 0.5f},
        toImU32(iconCol),
        ICON_SEARCH
    );

    bool const  showClear    = props.clearable && !query.empty();
    float const clearBtnSize = std::max(1.0f, height - 6.0f * u);
    float const clearPadR    = 4.0f * u;
    float const clearReserve = showClear ? (clearBtnSize + clearPadR + gap * 0.5f) : padX;

    float const inputX = barRect.x + padX + searchIconSz.x + gap;
    float const inputW = std::max(1.0f, barRect.right() - clearReserve - inputX);

    if (query.capacity() < 32) {
        query.reserve(32);
    }

    std::string const hintStr(props.hint);
    float const       fontHeight = ImGui::GetFontSize();
    float const       framePadY  = std::max(0.0f, (height - fontHeight) * 0.5f);

    bool changed = false;

    ImGui::PushID(id);
    if (!props.enabled) {
        ImGui::BeginDisabled(true);
    }

    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4{0.0f, 0.0f, 0.0f, 0.0f});
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4{0.0f, 0.0f, 0.0f, 0.0f});
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4{0.0f, 0.0f, 0.0f, 0.0f});
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4{0.0f, 0.0f, 0.0f, 0.0f});
    ImGui::PushStyleColor(ImGuiCol_Text, toImVec4(colors.onSurface));
    ImGui::PushStyleColor(ImGuiCol_TextDisabled, toImVec4(colors.onSurfaceMuted));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2{0.0f, framePadY});
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);

    ImGui::SetCursorScreenPos({inputX, barRect.y});
    ImGui::SetNextItemWidth(inputW);

    ImGuiInputTextFlags const flags =
        ImGuiInputTextFlags_CallbackResize | ImGuiInputTextFlags_EscapeClearsAll;

    if (ImGui::InputTextWithHint(
            "##search-input",
            hintStr.c_str(),
            query.data(),
            query.capacity() + 1,
            flags,
            inputTextResizeCallback,
            &query
        )) {
        changed = true;
    }

    bool const focused = ImGui::IsItemActive();

    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(6);

    if (!props.enabled) {
        ImGui::EndDisabled();
    }

    core::ui::Rgba8 const borderCol = focused ? colors.primary : colors.outlineVariant;
    float const           borderW   = focused ? 1.5f : 1.0f;
    draw->AddRect(
        {barRect.x, barRect.y},
        {barRect.right(), barRect.bottom()},
        toImU32(borderCol),
        rounding,
        0,
        borderW
    );

    if (showClear) {
        core::ui::RectF const clearRect{
            barRect.right() - clearPadR - clearBtnSize,
            barRect.y + (height - clearBtnSize) * 0.5f,
            clearBtnSize,
            clearBtnSize
        };
        float const clearR = clearBtnSize * 0.5f;

        InteractionResult const clearRes = interact(
            "##clear",
            clearRect,
            InteractionOptions{
                .enabled       = props.enabled,
                .minHitSizePx  = 0.0f,
                .hitClipBounds = std::nullopt,
                .allowRepeat   = false,
                .advanceCursor = false,
            }
        );

        core::ui::Rgba8 const clearFg = props.enabled
                                          ? colors.onSurfaceVariant
                                          : colors.onSurfaceVariant.withAlpha(core::ui::Palette::kDisabledFgAlpha);
        if (props.enabled) {
            paintStateOverlay(draw, clearRect, clearRes.state, clearFg, clearR);
        }

        ImVec2 const closeSz = ImGui::CalcTextSize(ICON_CLOSE);
        draw->AddText(
            {clearRect.x + (clearRect.w - closeSz.x) * 0.5f,
             clearRect.y + (clearRect.h - closeSz.y) * 0.5f},
            toImU32(clearFg),
            ICON_CLOSE
        );

        if (clearRes.clicked) {
            query.clear();
            changed = true;
        }
    }

    ImGui::PopID();

    ImGui::SetCursorScreenPos({barRect.x, barRect.y});
    ImGui::Dummy({barRect.w, barRect.h});

    return changed;
}

} // namespace playback::ui
