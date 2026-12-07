#include "playback/ui/foundation/Painter.h"

#include "playback/ui/foundation/Context.h"

#include <algorithm>

namespace playback::ui {

namespace {

ImDrawList* resolveDrawList(ImDrawList* dl) noexcept {
    return (dl != nullptr) ? dl : ImGui::GetWindowDrawList();
}

bool hasText(char const* text) noexcept {
    return text != nullptr && text[0] != '\0';
}

float overlayAlphaForState(core::ui::InteractionState state) noexcept {
    switch (state) {
    case core::ui::InteractionState::Hover:
        return core::ui::Palette::kHoverOverlay;
    case core::ui::InteractionState::Focus:
        return core::ui::Palette::kFocusOverlay;
    case core::ui::InteractionState::Pressed:
        return core::ui::Palette::kPressedOverlay;
    case core::ui::InteractionState::Dragged:
        return core::ui::Palette::kDraggedOverlay;
    case core::ui::InteractionState::None:
    default:
        return 0.0f;
    }
}

} // namespace

void paintSurface(
    ImDrawList*     dl,
    core::ui::RectF rect,
    core::ui::Rgba8 fill,
    float           roundingPx,
    core::ui::Rgba8 border,
    float           borderWidth,
    ImDrawFlags     flags
) {
    ImDrawList* target = resolveDrawList(dl);
    if (target == nullptr || rect.empty()) {
        return;
    }

    ImVec2 const pMin{rect.x, rect.y};
    ImVec2 const pMax{rect.right(), rect.bottom()};
    if (fill.a > 0) {
        target->AddRectFilled(pMin, pMax, toImU32(fill), roundingPx, flags);
    }
    if (border.a > 0 && borderWidth > 0.0f) {
        target->AddRect(pMin, pMax, toImU32(border), roundingPx, flags, borderWidth);
    }
}

void paintSurface(
    ImDrawList*           dl,
    core::ui::RectF       rect,
    core::ui::SurfaceRole role,
    float                 roundingPx,
    bool                  withBorder
) {
    core::ui::ColorScheme const& colors = ctx().theme.colors;
    core::ui::Rgba8 const        fill   = colors.surfaceColor(role);
    core::ui::Rgba8 const        border = withBorder ? colors.outlineVariant : core::ui::Rgba8{0, 0, 0, 0};
    paintSurface(dl, rect, fill, roundingPx, border, 1.0f, 0);
}

void paintFrostedGlass(
    ImDrawList*     dl,
    core::ui::RectF rect,
    float           roundingPx,
    bool            elevated
) {
    ImDrawList* target = resolveDrawList(dl);
    if (target == nullptr || rect.empty()) {
        return;
    }

    core::ui::ColorScheme const& colors = ctx().theme.colors;

    // Soft 2-pass outer shadow
    target->AddRectFilled(
        ImVec2{rect.x - 4.0f, rect.y - 2.0f},
        ImVec2{rect.right() + 4.0f, rect.bottom() + 6.0f},
        IM_COL32(0, 0, 0, elevated ? 56 : 36),
        roundingPx + 4.0f
    );
    target->AddRectFilled(
        ImVec2{rect.x - 1.5f, rect.y - 0.5f},
        ImVec2{rect.right() + 1.5f, rect.bottom() + 2.5f},
        IM_COL32(0, 0, 0, elevated ? 72 : 48),
        roundingPx + 1.5f
    );

    // Layered obsidian translucent fill + crisp outline
    core::ui::Rgba8 const fill = elevated ? colors.glassSurfaceElevated : colors.glassSurface;
    paintSurface(target, rect, fill, roundingPx, colors.outlineVariant, 1.0f, 0);

    // Top inner hairline highlight
    float const inset = std::min(roundingPx * 0.6f, rect.w * 0.25f);
    float const x0    = rect.x + inset;
    float const x1    = rect.right() - inset;
    if (x1 > x0) {
        constexpr core::ui::Rgba8 kHighlight{255, 255, 255, 22};
        target->AddLine(ImVec2{x0, rect.y + 1.0f}, ImVec2{x1, rect.y + 1.0f}, toImU32(kHighlight), 1.0f);
    }
}

void paintStateOverlay(
    ImDrawList*                dl,
    core::ui::RectF            rect,
    core::ui::InteractionState state,
    core::ui::Rgba8            tint,
    float                      roundingPx
) {
    float const alpha = overlayAlphaForState(state);
    if (alpha <= 0.0f) {
        return;
    }
    paintSurface(dl, rect, tint.withAlpha(alpha), roundingPx);
}

void paintStatusDot(
    ImDrawList*     dl,
    ImVec2          center,
    float           radiusPx,
    core::ui::Rgba8 color,
    bool            glow
) {
    ImDrawList* target = resolveDrawList(dl);
    if (target == nullptr || radiusPx <= 0.0f) {
        return;
    }

    if (glow) {
        target->AddCircleFilled(center, radiusPx * 1.8f, toImU32(color.withAlpha(0.24f)));
    }
    target->AddCircleFilled(center, radiusPx, toImU32(color));
}

void paintCenteredIconAndLabel(
    ImDrawList*     dl,
    core::ui::RectF rect,
    char const*     icon,
    char const*     label,
    core::ui::Rgba8 color,
    float           gapPx,
    char const*     trailingIcon
) {
    ImDrawList* target = resolveDrawList(dl);
    if (target == nullptr || rect.empty()) {
        return;
    }

    bool const hasIcon     = hasText(icon);
    bool const hasLabel    = hasText(label);
    bool const hasTrailing = hasText(trailingIcon);
    if (!hasIcon && !hasLabel && !hasTrailing) {
        return;
    }

    ImVec2 const iconSize     = hasIcon ? ImGui::CalcTextSize(icon, nullptr, true) : ImVec2{0.0f, 0.0f};
    ImVec2 const labelSize    = hasLabel ? ImGui::CalcTextSize(label, nullptr, true) : ImVec2{0.0f, 0.0f};
    ImVec2 const trailingSize = hasTrailing ? ImGui::CalcTextSize(trailingIcon, nullptr, true) : ImVec2{0.0f, 0.0f};

    float totalW = iconSize.x + labelSize.x + trailingSize.x;
    if (hasIcon && (hasLabel || hasTrailing)) {
        totalW += gapPx;
    }
    if (hasLabel && hasTrailing) {
        totalW += gapPx;
    }

    float const maxH   = std::max({iconSize.y, labelSize.y, trailingSize.y});
    float       cursor = rect.x + std::max(0.0f, (rect.w - totalW) * 0.5f);
    ImU32 const col32  = toImU32(color);

    target->PushClipRect(ImVec2{rect.x, rect.y}, ImVec2{rect.right(), rect.bottom()}, true);

    if (hasIcon) {
        float const y = rect.y + (rect.h - iconSize.y) * 0.5f;
        target->AddText(ImVec2{cursor, y}, col32, icon);
        cursor += iconSize.x;
        if (hasLabel || hasTrailing) {
            cursor += gapPx;
        }
    }

    if (hasLabel) {
        char const* labelEnd = std::strstr(label, "##");
        float const y        = rect.y + (rect.h - (labelSize.y > 0.0f ? labelSize.y : maxH)) * 0.5f;
        target->AddText(ImVec2{cursor, y}, col32, label, labelEnd);
        cursor += labelSize.x;
        if (hasTrailing) {
            cursor += gapPx;
        }
    }

    if (hasTrailing) {
        float const y = rect.y + (rect.h - trailingSize.y) * 0.5f;
        target->AddText(ImVec2{cursor, y}, col32, trailingIcon);
    }

    target->PopClipRect();
}

} // namespace playback::ui
