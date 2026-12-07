#include "MessageDialog.h"

#include "playback/core/ui/AdaptiveLayoutSolver.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/components/Widgets.h"
#include "playback/ui/component/Button.h"
#include "playback/ui/foundation/Context.h"

#include <algorithm>
#include <cfloat>
#include <vector>

namespace playback::editor::ui {

namespace {

// Body text lines up with the title rather than the badge.
float gIndent{};
// Measured by the previous frame; fractional heights otherwise raise a scrollbar on an auto-fit window.
bool  gScrolls{};
float gMaxHeight{};
float gPadding{};

playback::ui::ButtonVariant toButtonVariant(DialogButtonKind kind) noexcept {
    switch (kind) {
    case DialogButtonKind::Primary:
        return playback::ui::ButtonVariant::Primary;
    case DialogButtonKind::Danger:
        return playback::ui::ButtonVariant::Danger;
    case DialogButtonKind::Secondary:
    default:
        return playback::ui::ButtonVariant::Secondary;
    }
}

} // namespace

bool beginMessageDialog(char const* id, char const* icon, ImU32 tone, std::string_view title, float fontScale) {
    // The popup's own font size, which the caller's window scale does not affect.
    ImGuiStyle const& style  = ImGui::GetStyle();
    float const       font   = style.FontSizeBase * style.FontScaleMain * style.FontScaleDpi * fontScale;
    auto const&       colors = playback::ui::ctx().theme.colors;
    core::ui::RectF   safeRect = core::ui::computeSafeRect(playback::ui::ctx().displayMetrics);
    if (safeRect.empty()) {
        ImGuiViewport const* viewport = ImGui::GetMainViewport();
        safeRect = {viewport->WorkPos.x, viewport->WorkPos.y, viewport->WorkSize.x, viewport->WorkSize.y};
    }
    float const width = std::max(font * 8.0f, std::min(font * 24.0f, safeRect.w - font * 2.0f));
    // Re-centred every frame, so the dialog follows the window when it is resized while open.
    ImGui::SetNextWindowPos(
        {safeRect.x + safeRect.w * 0.5f, safeRect.y + safeRect.h * 0.5f},
        ImGuiCond_Always,
        {0.5f, 0.5f}
    );
    gMaxHeight = std::max(font * 8.0f, safeRect.h - font * 2.0f);
    gPadding   = font * 1.2f;
    ImGui::SetNextWindowSizeConstraints({width, 0.0f}, {width, gMaxHeight});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {font * 1.4f, font * 1.2f});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, font * 0.6f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, playback::ui::toImU32(colors.surfaceContainerHigh));
    ImGui::PushStyleColor(ImGuiCol_Border, playback::ui::toImU32(colors.outlineVariant));
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize
                           | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove;
    if (!gScrolls) flags |= ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;
    bool const open = ImGui::BeginPopupModal(id, nullptr, flags);
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);
    if (!open) return false;

    ImGui::SetWindowFontScale(fontScale);
    float const lineFont = ImGui::GetFontSize();
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {lineFont * 0.5f, lineFont * 0.5f});
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, lineFont * 0.35f);

    float const  badge  = lineFont * 2.0f;
    float const  gap    = lineFont * 0.8f;
    ImVec2 const origin = ImGui::GetCursorScreenPos();
    ImVec2 const centre{origin.x + badge * 0.5f, origin.y + badge * 0.5f};
    ImDrawList*  draw = ImGui::GetWindowDrawList();
    draw->AddCircleFilled(centre, badge * 0.5f, theme::withAlpha(tone, 0x30));
    ImVec2 const iconSize = ImGui::CalcTextSize(icon);
    draw->AddText({centre.x - iconSize.x * 0.5f, centre.y - iconSize.y * 0.5f}, tone, icon);

    ImGui::SetCursorScreenPos({origin.x + badge + gap, origin.y + (badge - ImGui::GetTextLineHeight()) * 0.5f});
    ImGui::PushStyleColor(ImGuiCol_Text, playback::ui::toImU32(colors.onSurface));
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(title.data(), title.data() + title.size());
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
    ImGui::SetCursorScreenPos({origin.x, std::max(ImGui::GetCursorScreenPos().y, origin.y + badge)});

    gIndent = badge + gap;
    ImGui::Indent(gIndent);
    return true;
}

void dialogText(std::string_view text, bool secondary) {
    auto const& colors = playback::ui::ctx().theme.colors;
    ImGui::PushStyleColor(
        ImGuiCol_Text,
        playback::ui::toImU32(secondary ? colors.onSurfaceVariant : colors.onSurface)
    );
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
}

int dialogButtons(std::initializer_list<DialogButton> buttons) {
    float const font    = ImGui::GetFontSize();
    float const height  = font * 2.1f;
    float const padding = font * 1.2f;
    float const gap     = font * 0.5f;

    std::vector<float> widths;
    widths.reserve(buttons.size());
    float total{};
    int   confirm = -1;
    int   cancel  = -1;
    for (auto const& btn : buttons) {
        auto const index = static_cast<int>(widths.size());
        if (btn.kind == DialogButtonKind::Primary && !btn.disabled && confirm < 0) confirm = index;
        if (btn.kind == DialogButtonKind::Secondary && cancel < 0) cancel = index;
        float const textW =
            btn.label.empty() ? 0.0f : ImGui::CalcTextSize(btn.label.data(), btn.label.data() + btn.label.size()).x;
        widths.push_back(std::max(font * 5.5f, textW + padding * 2.0f));
        total += widths.back() + (index > 0 ? gap : 0.0f);
    }
    if (cancel < 0 && buttons.size() == 1) cancel = 0;

    ImGui::Unindent(gIndent);
    ImGui::Dummy({0.0f, font * 0.3f});
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, ImGui::GetContentRegionAvail().x - total));

    int clicked = -1;
    int index   = 0;
    for (auto const& btn : buttons) {
        if (index > 0) ImGui::SameLine(0.0f, gap);
        ImGui::PushID(index);
        if (playback::ui::button(
                "##dlg-btn",
                playback::ui::ButtonProps{
                    .label            = btn.label,
                    .variant          = toButtonVariant(btn.kind),
                    .enabled          = !btn.disabled,
                    .explicitWidthPx  = widths[static_cast<size_t>(index)],
                    .explicitHeightPx = height,
                }
            )) {
            clicked = index;
        }
        ImGui::PopID();
        ++index;
    }
    ImGui::Indent(gIndent);

    if (clicked < 0 && ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows)) {
        bool const enter =
            ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false);
        if (enter && confirm >= 0) clicked = confirm;
        else if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) && cancel >= 0) {
            clicked = cancel;
            widgets::consumeEscape();
        }
    }
    return clicked;
}

void endMessageDialog() {
    gScrolls = ImGui::GetCursorPosY() + gPadding > gMaxHeight + 1.0f;
    ImGui::Unindent(gIndent);
    ImGui::PopStyleVar(2);
    ImGui::EndPopup();
}

} // namespace playback::editor::ui
