#include "EditorTheme.h"

#include "playback/core/ui/ThemeSpec.h"
#include "playback/ui/foundation/Theme.h"

#include "imgui.h"

namespace playback::editor::ui::metrics {

namespace {
core::ui::UiMetrics gActiveUiMetrics{};
} // namespace

void setActiveUiMetrics(core::ui::UiMetrics const& uiMetrics) noexcept { gActiveUiMetrics = uiMetrics; }

core::ui::UiMetrics const& activeUiMetrics() noexcept { return gActiveUiMetrics; }

} // namespace playback::editor::ui::metrics

namespace playback::editor::ui::theme {

void apply() {
    playback::ui::applyTheme(core::ui::buildThemeSpec(metrics::activeUiMetrics()));

    auto& style = ImGui::GetStyle();

    // Tiled-editor docking geometry overrides that differ from floating surfaces.
    float const scale = metrics::scale();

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
    style.ScrollbarRounding = 999.0f;
    style.WindowBorderSize  = 1.0f;
    style.PopupBorderSize   = 1.0f;
    style.FrameBorderSize   = 1.0f;

    auto* colors                  = style.Colors;
    colors[ImGuiCol_ChildBg]      = ImVec4{0.0f, 0.0f, 0.0f, 0.0f};
    colors[ImGuiCol_BorderShadow] = ImVec4{0.0f, 0.0f, 0.0f, 0.0f};
    colors[ImGuiCol_ResizeGrip]   = ImVec4{0.0f, 0.0f, 0.0f, 0.0f};
}

} // namespace playback::editor::ui::theme
