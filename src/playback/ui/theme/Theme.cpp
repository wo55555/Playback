#include "playback/ui/theme/Theme.h"

#include "playback/ui/foundation/Context.h"

#include <imgui.h>

namespace playback::ui {

void applyTheme(core::ui::ThemeSpec const& spec) {
    ImGuiStyle&                  style  = ImGui::GetStyle();
    core::ui::ColorScheme const& colors = spec.colors;

    style.WindowRounding    = spec.shapes.medium;
    style.ChildRounding     = spec.shapes.small;
    style.FrameRounding     = spec.shapes.small;
    style.PopupRounding     = spec.shapes.medium;
    style.ScrollbarRounding = spec.shapes.small;
    style.GrabRounding      = spec.shapes.extraSmall;
    style.TabRounding       = spec.shapes.small;

    style.WindowBorderSize = 1.0f;
    style.ChildBorderSize  = 1.0f;
    style.PopupBorderSize  = 1.0f;
    style.FrameBorderSize  = 1.0f;
    style.TabBorderSize    = 0.0f;

    style.WindowPadding     = ImVec2{spec.dimens.spaceMd, spec.dimens.spaceMd};
    style.FramePadding      = ImVec2{spec.dimens.spaceSm, spec.dimens.spaceXs};
    style.ItemSpacing       = ImVec2{spec.dimens.spaceSm, spec.dimens.spaceXs};
    style.ItemInnerSpacing  = ImVec2{spec.dimens.spaceXs, spec.dimens.spaceXs};
    style.TouchExtraPadding = spec.touch ? ImVec2{6.0f * spec.dp, 6.0f * spec.dp} : ImVec2{0.0f, 0.0f};
    style.ScrollbarSize     = spec.touch ? (16.0f * spec.dp) : (12.0f * spec.scale);
    style.GrabMinSize       = spec.touch ? (20.0f * spec.dp) : (10.0f * spec.scale);

    ImVec4* c = style.Colors;

    c[ImGuiCol_Text]         = toImVec4(colors.onSurface);
    c[ImGuiCol_TextDisabled] = toImVec4(colors.onSurfaceMuted);

    c[ImGuiCol_WindowBg] = toImVec4(colors.surfaceContainerLow);
    c[ImGuiCol_ChildBg]  = toImVec4(colors.surfaceContainerLowest);
    c[ImGuiCol_PopupBg]  = toImVec4(colors.glassSurfaceElevated);

    c[ImGuiCol_Border]       = toImVec4(colors.outlineVariant);
    c[ImGuiCol_BorderShadow] = ImVec4{0.0f, 0.0f, 0.0f, 0.0f};

    c[ImGuiCol_FrameBg]        = toImVec4(colors.surfaceContainerHigh);
    c[ImGuiCol_FrameBgHovered] = toImVec4(colors.surfaceContainerHighest);
    c[ImGuiCol_FrameBgActive]  = toImVec4(colors.applyInteractionState(
        colors.surfaceContainerHighest, colors.onSurface, core::ui::InteractionState::Pressed
    ));

    c[ImGuiCol_TitleBg]          = toImVec4(colors.surfaceContainerLowest);
    c[ImGuiCol_TitleBgActive]    = toImVec4(colors.surfaceContainer);
    c[ImGuiCol_TitleBgCollapsed] = toImVec4(colors.surfaceContainerLowest);

    c[ImGuiCol_MenuBarBg] = toImVec4(colors.surfaceContainerLow);

    c[ImGuiCol_ScrollbarBg]          = toImVec4(colors.surfaceContainerLowest.withAlpha(0.55f));
    c[ImGuiCol_ScrollbarGrab]        = toImVec4(colors.surfaceContainerHighest);
    c[ImGuiCol_ScrollbarGrabHovered] = toImVec4(colors.onSurfaceMuted);
    c[ImGuiCol_ScrollbarGrabActive]  = toImVec4(colors.onSurfaceVariant);

    c[ImGuiCol_CheckMark]        = toImVec4(colors.primary);
    c[ImGuiCol_SliderGrab]       = toImVec4(colors.primary);
    c[ImGuiCol_SliderGrabActive] = toImVec4(colors.secondary);

    c[ImGuiCol_Button]        = toImVec4(colors.surfaceContainerHigh);
    c[ImGuiCol_ButtonHovered] = toImVec4(colors.surfaceContainerHighest);
    c[ImGuiCol_ButtonActive]  = toImVec4(colors.primaryContainer);

    c[ImGuiCol_Header]        = toImVec4(colors.surfaceContainerHigh);
    c[ImGuiCol_HeaderHovered] = toImVec4(colors.surfaceContainerHighest);
    c[ImGuiCol_HeaderActive]  = toImVec4(colors.primaryContainer);

    c[ImGuiCol_Separator]        = toImVec4(colors.borderHairline);
    c[ImGuiCol_SeparatorHovered] = toImVec4(colors.outline);
    c[ImGuiCol_SeparatorActive]  = toImVec4(colors.primary);

    c[ImGuiCol_ResizeGrip]        = toImVec4(colors.outlineVariant);
    c[ImGuiCol_ResizeGripHovered] = toImVec4(colors.primary);
    c[ImGuiCol_ResizeGripActive]  = toImVec4(colors.secondary);

    c[ImGuiCol_Tab]               = toImVec4(colors.surfaceContainer);
    c[ImGuiCol_TabHovered]        = toImVec4(colors.surfaceContainerHighest);
    c[ImGuiCol_TabSelected]       = toImVec4(colors.primaryContainer);
    c[ImGuiCol_TabDimmed]         = toImVec4(colors.surfaceContainerLow);
    c[ImGuiCol_TabDimmedSelected] = toImVec4(colors.surfaceContainerHigh);

    c[ImGuiCol_PlotLines]            = toImVec4(colors.primary);
    c[ImGuiCol_PlotLinesHovered]     = toImVec4(colors.secondary);
    c[ImGuiCol_PlotHistogram]        = toImVec4(colors.warning);
    c[ImGuiCol_PlotHistogramHovered] = toImVec4(colors.onWarningContainer);

    c[ImGuiCol_TableHeaderBg]     = toImVec4(colors.surfaceContainer);
    c[ImGuiCol_TableBorderStrong] = toImVec4(colors.outline);
    c[ImGuiCol_TableBorderLight]  = toImVec4(colors.borderHairline);
    c[ImGuiCol_TableRowBg]        = ImVec4{0.0f, 0.0f, 0.0f, 0.0f};
    c[ImGuiCol_TableRowBgAlt]     = toImVec4(colors.surfaceContainerLowest.withAlpha(0.35f));

    c[ImGuiCol_TextSelectedBg]        = toImVec4(colors.primaryContainer);
    c[ImGuiCol_DragDropTarget]        = toImVec4(colors.primary);
    c[ImGuiCol_NavCursor]             = toImVec4(colors.primary);
    c[ImGuiCol_NavWindowingHighlight] = toImVec4(colors.onSurface.withAlpha(0.70f));
    c[ImGuiCol_NavWindowingDimBg]     = toImVec4(colors.scrim);
    c[ImGuiCol_ModalWindowDimBg]      = toImVec4(colors.scrim);
}

core::ui::Rgba8 resolveColorRole(
    core::ui::ColorScheme const& colors,
    core::ui::ColorRole          role
) noexcept {
    switch (role) {
    case core::ui::ColorRole::Primary:
        return colors.primary;
    case core::ui::ColorRole::Secondary:
        return colors.secondary;
    case core::ui::ColorRole::Tonal:
        return colors.primaryContainer;
    case core::ui::ColorRole::Success:
        return colors.success;
    case core::ui::ColorRole::Warning:
        return colors.warning;
    case core::ui::ColorRole::Danger:
        return colors.danger;
    case core::ui::ColorRole::OnSurface:
        return colors.onSurface;
    case core::ui::ColorRole::OnSurfaceVariant:
        return colors.onSurfaceVariant;
    case core::ui::ColorRole::None:
    default:
        return colors.surfaceContainerHigh;
    }
}

core::ui::Rgba8 resolveOnColorRole(
    core::ui::ColorScheme const& colors,
    core::ui::ColorRole          role
) noexcept {
    switch (role) {
    case core::ui::ColorRole::Primary:
        return colors.onPrimary;
    case core::ui::ColorRole::Secondary:
        return colors.onSecondary;
    case core::ui::ColorRole::Tonal:
        return colors.onPrimaryContainer;
    case core::ui::ColorRole::Success:
        return colors.onSuccess;
    case core::ui::ColorRole::Warning:
        return colors.onWarning;
    case core::ui::ColorRole::Danger:
        return colors.onDanger;
    case core::ui::ColorRole::OnSurface:
    case core::ui::ColorRole::OnSurfaceVariant:
        return colors.surfaceContainer;
    case core::ui::ColorRole::None:
    default:
        return colors.onSurface;
    }
}

core::ui::Rgba8 resolveColorRole(core::ui::ColorRole role) noexcept {
    return resolveColorRole(ctx().theme.colors, role);
}

core::ui::Rgba8 resolveOnColorRole(core::ui::ColorRole role) noexcept {
    return resolveOnColorRole(ctx().theme.colors, role);
}

} // namespace playback::ui
