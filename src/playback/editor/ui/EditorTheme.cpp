#include "EditorTheme.h"

#include "imgui.h"

#include <algorithm>

namespace playback::editor::ui::metrics {

namespace {
core::ui::UiMetrics gActiveUiMetrics{};
} // namespace

void setActiveUiMetrics(core::ui::UiMetrics const& uiMetrics) noexcept { gActiveUiMetrics = uiMetrics; }

core::ui::UiMetrics const& activeUiMetrics() noexcept { return gActiveUiMetrics; }

} // namespace playback::editor::ui::metrics

namespace playback::editor::ui::theme {

void apply() {
    auto& style = ImGui::GetStyle();

    // Spacing follows the font so raising the UI scale grows padding along with glyphs; borders stay 1px.
    float const scale  = metrics::scale();
    auto const& uiMetrics = metrics::activeUiMetrics();
    bool const  touch     = uiMetrics.isTouch();

    style.WindowPadding     = {kPanelPadding * scale, kPanelPadding * scale};
    style.FramePadding      = {9.0f * scale, 5.0f * scale};
    style.ItemSpacing       = {8.0f * scale, 7.0f * scale};
    style.ItemInnerSpacing  = {6.0f * scale, 4.0f * scale};
    style.FrameRounding     = kFrameRounding * scale;
    style.WindowRounding    = 0.0f;
    style.ChildRounding     = 0.0f;
    style.GrabRounding      = 999.0f;
    style.PopupRounding     = 10.0f * scale;
    style.TabRounding       = 6.0f * scale;
    style.ScrollbarSize     = touch ? std::max(10.0f * scale, 14.0f * uiMetrics.dpiScale) : 10.0f * scale;
    style.ScrollbarRounding = 999.0f;
    style.TouchExtraPadding = touch ? ImVec2{uiMetrics.touchExtraPaddingPx, uiMetrics.touchExtraPaddingPx} : ImVec2{0.0f, 0.0f};
    style.WindowBorderSize  = 1.0f;
    style.PopupBorderSize   = 1.0f;
    style.FrameBorderSize   = 1.0f;

    auto* colors                          = style.Colors;
    auto  col                             = [](ImU32 rgba) { return ImGui::ColorConvertU32ToFloat4(rgba); };
    colors[ImGuiCol_WindowBg]             = col(kSurfaceBase);
    colors[ImGuiCol_ChildBg]              = col(IM_COL32(0x00, 0x00, 0x00, 0x00));
    colors[ImGuiCol_PopupBg]              = col(IM_COL32(0x17, 0x1b, 0x23, 0xfa));
    colors[ImGuiCol_MenuBarBg]            = col(kSurfaceRaised);
    colors[ImGuiCol_Border]               = col(kBorder);
    colors[ImGuiCol_BorderShadow]         = col(IM_COL32(0x00, 0x00, 0x00, 0x00));
    colors[ImGuiCol_Text]                 = col(kText);
    colors[ImGuiCol_TextDisabled]         = col(kTextDim);
    colors[ImGuiCol_TextSelectedBg]       = col(withAlpha(kAccent, 0x48));
    colors[ImGuiCol_Button]               = col(kButton);
    colors[ImGuiCol_ButtonHovered]        = col(kButtonHover);
    colors[ImGuiCol_ButtonActive]         = col(kButtonActive);
    colors[ImGuiCol_Header]               = col(IM_COL32(0x94, 0xa3, 0xb8, 0x16));
    colors[ImGuiCol_HeaderHovered]        = col(IM_COL32(0x94, 0xa3, 0xb8, 0x26));
    colors[ImGuiCol_HeaderActive]         = col(withAlpha(kAccent, 0x38));
    colors[ImGuiCol_FrameBg]              = col(kInputBg);
    colors[ImGuiCol_FrameBgHovered]       = col(kInputBgHover);
    colors[ImGuiCol_FrameBgActive]        = col(kInputBgActive);
    colors[ImGuiCol_TitleBg]              = col(kSurfaceRaised);
    colors[ImGuiCol_TitleBgActive]        = col(kSurfaceRaised);
    colors[ImGuiCol_TitleBgCollapsed]     = col(kSurfaceBase);
    colors[ImGuiCol_CheckMark]            = col(kAccent);
    colors[ImGuiCol_SliderGrab]           = col(kText);
    colors[ImGuiCol_SliderGrabActive]     = col(kAccent);
    colors[ImGuiCol_ScrollbarBg]          = col(IM_COL32(0x00, 0x00, 0x00, 0x00));
    colors[ImGuiCol_ScrollbarGrab]        = col(IM_COL32(0xff, 0xff, 0xff, 0x29));
    colors[ImGuiCol_ScrollbarGrabHovered] = col(IM_COL32(0xff, 0xff, 0xff, 0x47));
    colors[ImGuiCol_ScrollbarGrabActive]  = col(IM_COL32(0xff, 0xff, 0xff, 0x66));
    colors[ImGuiCol_Separator]            = col(kBorderSubtle);
    colors[ImGuiCol_SeparatorHovered]     = col(kBorderStrong);
    colors[ImGuiCol_SeparatorActive]      = col(kAccent);
    colors[ImGuiCol_TableBorderLight]     = col(kBorderSubtle);
    colors[ImGuiCol_TableBorderStrong]    = col(kBorder);
    colors[ImGuiCol_ResizeGrip]           = col(IM_COL32(0x00, 0x00, 0x00, 0x00));
    colors[ImGuiCol_ResizeGripHovered]    = col(kBorderStrong);
    colors[ImGuiCol_ResizeGripActive]     = col(kAccent);
    colors[ImGuiCol_ModalWindowDimBg]     = col(kModalDim);
}

} // namespace playback::editor::ui::theme
