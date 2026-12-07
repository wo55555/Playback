#include "playback/ui/component/Button.h"

#include "imgui.h"
#include "playback/ui/component/Overlay.h"
#include "playback/ui/foundation/Context.h"
#include "playback/ui/foundation/Interaction.h"
#include "playback/ui/foundation/Painter.h"
#include "playback/ui/theme/Theme.h"

#include <algorithm>

namespace playback::ui {
namespace {

struct ButtonColorSet {
    core::ui::Rgba8 fill{};
    core::ui::Rgba8 border{};
    core::ui::Rgba8 fg{};
    bool            hasFill{false};
    bool            hasBorder{false};
};

[[nodiscard]] ImVec2 measureTextView(std::string_view text) {
    if (text.empty()) {
        return ImVec2{0.0f, 0.0f};
    }
    return ImGui::CalcTextSize(text.data(), text.data() + text.size());
}

[[nodiscard]] ImVec2 measureCStr(char const* text) {
    if (text == nullptr || text[0] == '\0') {
        return ImVec2{0.0f, 0.0f};
    }
    return ImGui::CalcTextSize(text);
}

[[nodiscard]] float buttonPadX(core::ui::ThemeSpec const& theme, core::ui::ButtonSize size) noexcept {
    float const u = theme.unit();
    switch (size) {
    case core::ui::ButtonSize::Xs:
        return theme.dimens.spaceSm;
    case core::ui::ButtonSize::Sm:
        return 10.0f * u;
    case core::ui::ButtonSize::Lg:
        return theme.dimens.spaceLg;
    case core::ui::ButtonSize::Md:
    default:
        return theme.dimens.spaceMd;
    }
}

[[nodiscard]] float buttonGap(core::ui::ThemeSpec const& theme, core::ui::ButtonSize size) noexcept {
    float const u = theme.unit();
    switch (size) {
    case core::ui::ButtonSize::Xs:
        return theme.dimens.spaceXs;
    case core::ui::ButtonSize::Lg:
        return theme.dimens.spaceSm;
    case core::ui::ButtonSize::Sm:
    case core::ui::ButtonSize::Md:
    default:
        return 6.0f * u;
    }
}

[[nodiscard]] ButtonColorSet resolveButtonColors(
    core::ui::ColorScheme const& colors,
    ButtonVariant                variant,
    bool                         selected,
    bool                         enabled
) noexcept {
    ButtonColorSet out{};
    switch (variant) {
    case ButtonVariant::Primary:
        out.fill    = colors.primary;
        out.fg      = colors.onPrimary;
        out.hasFill = true;
        break;
    case ButtonVariant::Secondary:
        if (selected) {
            out.fill   = colors.primaryContainer;
            out.border = colors.primary;
            out.fg     = colors.onPrimaryContainer;
        } else {
            out.fill   = colors.surfaceContainerHigh;
            out.border = colors.outlineVariant;
            out.fg     = colors.onSurface;
        }
        out.hasFill   = true;
        out.hasBorder = true;
        break;
    case ButtonVariant::Tonal:
        if (selected) {
            out.fill   = colors.primaryContainer;
            out.border = colors.primary.withAlpha(0.45f);
            out.fg     = colors.onPrimaryContainer;
        } else {
            out.fill   = colors.secondaryContainer;
            out.border = colors.outlineVariant;
            out.fg     = colors.onSecondaryContainer;
        }
        out.hasFill   = true;
        out.hasBorder = true;
        break;
    case ButtonVariant::Ghost:
        if (selected) {
            out.fill    = colors.primaryContainer.withAlpha(0.65f);
            out.fg      = colors.onPrimaryContainer;
            out.hasFill = true;
        } else {
            out.fg = colors.onSurfaceVariant;
        }
        break;
    case ButtonVariant::Glass:
        out.fg = selected ? colors.onPrimaryContainer : colors.onSurface;
        break;
    case ButtonVariant::Warning:
        if (selected) {
            out.fill   = colors.warning;
            out.border = colors.warning;
            out.fg     = colors.onWarning;
        } else {
            out.fill   = colors.warningContainer;
            out.border = colors.warning.withAlpha(0.45f);
            out.fg     = colors.onWarningContainer;
        }
        out.hasFill   = true;
        out.hasBorder = true;
        break;
    case ButtonVariant::Danger:
        if (selected) {
            out.fill   = colors.danger;
            out.border = colors.danger;
            out.fg     = colors.onDanger;
        } else {
            out.fill   = colors.dangerContainer;
            out.border = colors.danger.withAlpha(0.45f);
            out.fg     = colors.onDangerContainer;
        }
        out.hasFill   = true;
        out.hasBorder = true;
        break;
    }

    if (!enabled) {
        if (out.hasFill) {
            out.fill = colors.onSurface.withAlpha(core::ui::Palette::kDisabledBgAlpha);
        }
        if (out.hasBorder) {
            out.border = colors.onSurface.withAlpha(core::ui::Palette::kDisabledBgAlpha);
        }
        out.fg = out.fg.withAlpha(core::ui::Palette::kDisabledFgAlpha);
    }
    return out;
}

void drawCenteredContent(
    ImDrawList*           draw,
    core::ui::RectF       rect,
    char const*           icon,
    std::string_view      label,
    char const*           trailingIcon,
    float                 gap,
    core::ui::Rgba8       fgColor
) {
    bool const hasIcon     = icon != nullptr && icon[0] != '\0';
    bool const hasLabel    = !label.empty();
    bool const hasTrailing = trailingIcon != nullptr && trailingIcon[0] != '\0';
    if (!hasIcon && !hasLabel && !hasTrailing) {
        return;
    }

    ImVec2 const iconSz     = measureCStr(icon);
    ImVec2 const labelSz    = measureTextView(label);
    ImVec2 const trailingSz = measureCStr(trailingIcon);

    float totalW = 0.0f;
    int   parts  = 0;
    if (hasIcon) {
        totalW += iconSz.x;
        ++parts;
    }
    if (hasLabel) {
        totalW += labelSz.x;
        ++parts;
    }
    if (hasTrailing) {
        totalW += trailingSz.x;
        ++parts;
    }
    if (parts > 1) {
        totalW += gap * static_cast<float>(parts - 1);
    }

    bool const needsClip = totalW > rect.w;
    if (needsClip) {
        draw->PushClipRect({rect.x, rect.y}, {rect.right(), rect.bottom()}, true);
    }

    ImU32 const col  = toImU32(fgColor);
    float       curX = rect.x + std::max(0.0f, (rect.w - totalW) * 0.5f);

    if (hasIcon) {
        float const y = rect.y + (rect.h - iconSz.y) * 0.5f;
        draw->AddText({curX, y}, col, icon);
        curX += iconSz.x + gap;
    }
    if (hasLabel) {
        float const y = rect.y + (rect.h - labelSz.y) * 0.5f;
        draw->AddText({curX, y}, col, label.data(), label.data() + label.size());
        curX += labelSz.x + gap;
    }
    if (hasTrailing) {
        float const y = rect.y + (rect.h - trailingSz.y) * 0.5f;
        draw->AddText({curX, y}, col, trailingIcon);
    }

    if (needsClip) {
        draw->PopClipRect();
    }
}

} // namespace

bool button(char const* id, ButtonProps const& props) {
    auto const& uiCtx  = ctx();
    auto const& theme  = uiCtx.theme;
    auto const& colors = theme.colors;
    float const u      = theme.unit();

    float const height = props.explicitHeightPx > 0.0f
                           ? props.explicitHeightPx
                           : theme.dimens.buttonHeight(props.size);
    float const padX   = buttonPadX(theme, props.size);
    float const gap    = buttonGap(theme, props.size);

    bool const hasIcon     = props.icon != nullptr && props.icon[0] != '\0';
    bool const hasLabel    = !props.label.empty();
    bool const hasTrailing = props.trailingIcon != nullptr && props.trailingIcon[0] != '\0';

    float width = 0.0f;
    if (props.explicitWidthPx > 0.0f) {
        width = props.explicitWidthPx;
    } else if (props.fillWidth) {
        width = std::max(height, ImGui::GetContentRegionAvail().x);
    } else if (!hasLabel && !hasTrailing) {
        width = height;
    } else {
        float contentW = 0.0f;
        int   parts    = 0;
        if (hasIcon) {
            contentW += measureCStr(props.icon).x;
            ++parts;
        }
        if (hasLabel) {
            contentW += measureTextView(props.label).x;
            ++parts;
        }
        if (hasTrailing) {
            contentW += measureCStr(props.trailingIcon).x;
            ++parts;
        }
        if (parts > 1) {
            contentW += gap * static_cast<float>(parts - 1);
        }
        width = std::max(height, contentW + padX * 2.0f);
    }

    ImVec2 const          cursorPos = ImGui::GetCursorScreenPos();
    core::ui::RectF const visualRect{cursorPos.x, cursorPos.y, width, height};
    float const           rounding = core::ui::resolveShapeRadius(props.shape, height, u);

    InteractionResult const res = interact(
        id,
        visualRect,
        InteractionOptions{
            .enabled       = props.enabled,
            .minHitSizePx  = 0.0f,
            .hitClipBounds = props.hitClipBounds,
            .allowRepeat   = false,
            .advanceCursor = true,
        }
    );

    ButtonColorSet const style = resolveButtonColors(colors, props.variant, props.selected, props.enabled);
    ImDrawList* const    draw  = ImGui::GetWindowDrawList();

    if (props.variant == ButtonVariant::Glass) {
        paintFrostedGlass(draw, visualRect, rounding, props.selected);
    } else {
        if (style.hasFill) {
            draw->AddRectFilled(
                {visualRect.x, visualRect.y},
                {visualRect.right(), visualRect.bottom()},
                toImU32(style.fill),
                rounding
            );
        }
        if (style.hasBorder) {
            draw->AddRect(
                {visualRect.x, visualRect.y},
                {visualRect.right(), visualRect.bottom()},
                toImU32(style.border),
                rounding,
                0,
                1.0f
            );
        }
    }

    if (props.enabled) {
        paintStateOverlay(draw, visualRect, res.state, style.fg, rounding);
    }

    drawCenteredContent(draw, visualRect, props.icon, props.label, props.trailingIcon, gap, style.fg);

    if (props.statusDot != core::ui::ColorRole::None) {
        core::ui::Rgba8 const dotColor  = resolveColorRole(colors, props.statusDot);
        float const           dotRadius = 3.5f * u;
        ImVec2 const          dotCenter{visualRect.right() - 5.0f * u, visualRect.y + 5.0f * u};
        draw->AddCircleFilled(dotCenter, dotRadius, toImU32(dotColor));
    }

    if (res.hovered && props.tooltip != nullptr && props.tooltip[0] != '\0') {
        ui::tooltip(props.tooltip);
    }

    return res.clicked;
}

bool iconButton(char const* id, char const* icon, ButtonProps props) {
    props.icon = icon;
    if (props.label.empty() && props.shape == core::ui::ShapeRole::Md) {
        props.shape = core::ui::ShapeRole::Circle;
    }
    return button(id, props);
}

bool segmentedControl(
    char const*                  id,
    std::span<SegmentItem const> items,
    int&                         selectedIndex,
    core::ui::ButtonSize         size,
    bool                         fillWidth
) {
    if (items.empty()) {
        return false;
    }

    auto const& theme  = ctx().theme;
    auto const& colors = theme.colors;
    float const u      = theme.unit();

    float const height      = theme.dimens.buttonHeight(size);
    float const pad         = 3.0f * u;
    float const innerHeight = std::max(1.0f, height - pad * 2.0f);
    float const segPadX     = buttonPadX(theme, size);
    float const gap         = buttonGap(theme, size);
    float const outerR      = core::ui::resolveShapeRadius(core::ui::ShapeRole::Pill, height, u);
    float const innerR      = core::ui::concentricInnerRadius(outerR, pad);

    float sumNaturalW = 0.0f;
    for (auto const& item : items) {
        bool const  hasIcon  = item.icon != nullptr && item.icon[0] != '\0';
        bool const  hasLabel = !item.label.empty();
        float       contentW = 0.0f;
        if (hasIcon) {
            contentW += measureCStr(item.icon).x;
        }
        if (hasLabel) {
            contentW += measureTextView(item.label).x;
        }
        if (hasIcon && hasLabel) {
            contentW += gap;
        }
        sumNaturalW += std::max(innerHeight, contentW + segPadX * 2.0f);
    }

    float const availW = ImGui::GetContentRegionAvail().x;
    float const totalW = fillWidth ? std::max(availW, sumNaturalW + pad * 2.0f) : (sumNaturalW + pad * 2.0f);

    ImVec2 const          cursorPos = ImGui::GetCursorScreenPos();
    core::ui::RectF const troughRect{cursorPos.x, cursorPos.y, totalW, height};

    ImDrawList* const draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled(
        {troughRect.x, troughRect.y},
        {troughRect.right(), troughRect.bottom()},
        toImU32(colors.surfaceContainerLowest),
        outerR
    );
    draw->AddRect(
        {troughRect.x, troughRect.y},
        {troughRect.right(), troughRect.bottom()},
        toImU32(colors.outlineVariant),
        outerR,
        0,
        1.0f
    );

    bool  changed = false;
    float curX    = troughRect.x + pad;
    float const equalSegW = (totalW - pad * 2.0f) / static_cast<float>(items.size());

    ImGui::PushID(id);
    for (std::size_t i = 0; i < items.size(); ++i) {
        auto const& item     = items[i];
        bool const  hasIcon  = item.icon != nullptr && item.icon[0] != '\0';
        bool const  hasLabel = !item.label.empty();

        float segW = equalSegW;
        if (!fillWidth) {
            float contentW = 0.0f;
            if (hasIcon) {
                contentW += measureCStr(item.icon).x;
            }
            if (hasLabel) {
                contentW += measureTextView(item.label).x;
            }
            if (hasIcon && hasLabel) {
                contentW += gap;
            }
            segW = std::max(innerHeight, contentW + segPadX * 2.0f);
        }

        core::ui::RectF const segRect{curX, troughRect.y + pad, segW, innerHeight};
        bool const            isSelected = static_cast<int>(i) == selectedIndex;

        ImGui::PushID(static_cast<int>(i));
        InteractionResult const res = interact(
            "##seg",
            segRect,
            InteractionOptions{
                .enabled       = item.enabled,
                .minHitSizePx  = 0.0f,
                .hitClipBounds = std::nullopt,
                .allowRepeat   = false,
                .advanceCursor = false,
            }
        );

        core::ui::Rgba8 fgColor = isSelected ? colors.onPrimaryContainer : colors.onSurfaceVariant;
        if (!item.enabled) {
            fgColor = fgColor.withAlpha(core::ui::Palette::kDisabledFgAlpha);
        }

        if (isSelected) {
            core::ui::Rgba8 const pillCol = item.enabled
                                              ? colors.primaryContainer
                                              : colors.onSurface.withAlpha(core::ui::Palette::kDisabledBgAlpha);
            draw->AddRectFilled(
                {segRect.x, segRect.y},
                {segRect.right(), segRect.bottom()},
                toImU32(pillCol),
                innerR
            );
        }

        if (item.enabled) {
            paintStateOverlay(draw, segRect, res.state, fgColor, innerR);
        }

        drawCenteredContent(draw, segRect, item.icon, item.label, nullptr, gap, fgColor);

        if (res.hovered && item.tooltip != nullptr && item.tooltip[0] != '\0') {
            ui::tooltip(item.tooltip);
        }

        if (res.clicked && !isSelected) {
            selectedIndex = static_cast<int>(i);
            changed       = true;
        }

        ImGui::PopID();
        curX += segW;
    }
    ImGui::PopID();

    ImGui::SetCursorScreenPos({troughRect.x, troughRect.y});
    ImGui::Dummy({troughRect.w, troughRect.h});

    return changed;
}

} // namespace playback::ui
