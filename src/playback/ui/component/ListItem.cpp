#include "playback/ui/component/ListItem.h"

#include "imgui.h"
#include "playback/ui/foundation/Context.h"
#include "playback/ui/foundation/Interaction.h"
#include "playback/ui/foundation/Painter.h"
#include "playback/ui/theme/Theme.h"

#include <algorithm>

namespace playback::ui::detail {
namespace {

[[nodiscard]] ImVec2 measureTextView(std::string_view text) {
    if (text.empty()) {
        return ImVec2{0.0f, 0.0f};
    }
    return ImGui::CalcTextSize(text.data(), text.data() + text.size());
}

} // namespace

ListItemResponse beginListItemFrame(char const* id, ListItemProps const& props) {
    auto const& theme  = ctx().theme;
    auto const& colors = theme.colors;
    float const u      = theme.unit();

    float const height  = std::max(props.minHeightPx, theme.dimens.listItemHeight);
    float const width   = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    float const reserve = std::clamp(props.trailingReservePx, 0.0f, width);

    ImVec2 const          cursorPos = ImGui::GetCursorScreenPos();
    core::ui::RectF const rowRect{cursorPos.x, cursorPos.y, width, height};
    core::ui::RectF const clickRect{rowRect.x, rowRect.y, std::max(0.0f, rowRect.w - reserve), rowRect.h};
    float const           rounding = core::ui::resolveShapeRadius(props.shape, height, u);

    InteractionResult const res = interact(
        id,
        clickRect,
        InteractionOptions{
            .enabled       = props.enabled,
            .minHitSizePx  = 0.0f,
            .hitClipBounds = std::nullopt,
            .allowRepeat   = false,
            .advanceCursor = false,
        }
    );

    ImDrawList* const draw = ImGui::GetWindowDrawList();
    if (props.selected) {
        draw->AddRectFilled(
            {rowRect.x, rowRect.y},
            {rowRect.right(), rowRect.bottom()},
            toImU32(colors.primaryContainer),
            rounding
        );
    } else if (props.active) {
        draw->AddRectFilled(
            {rowRect.x, rowRect.y},
            {rowRect.right(), rowRect.bottom()},
            toImU32(colors.surfaceContainerHigh),
            rounding
        );
    }

    if (props.accentBar) {
        float const barW    = 3.0f * u;
        float const barPadY = 4.0f * u;
        draw->AddRectFilled(
            {rowRect.x, rowRect.y + barPadY},
            {rowRect.x + barW, rowRect.bottom() - barPadY},
            toImU32(colors.primary),
            barW * 0.5f
        );
    }

    if (props.enabled) {
        core::ui::Rgba8 const overlayTint = props.selected ? colors.onPrimaryContainer : colors.onSurface;
        paintStateOverlay(draw, rowRect, res.state, overlayTint, rounding);
    }

    float const padX     = theme.dimens.spaceMd;
    float const indentPx = static_cast<float>(std::max(0, props.indentLevel)) * 16.0f * u;
    float const leftX    = rowRect.x + padX + indentPx;
    float const rightX   = rowRect.right() - padX - reserve;

    ListItemResponse out{};
    out.clicked       = res.clicked;
    out.doubleClicked = res.doubleClicked;
    out.rightClicked  = res.rightClicked;
    out.hovered       = res.hovered;
    out.rowRect       = rowRect;
    out.contentRect   = core::ui::RectF{leftX, rowRect.y, std::max(0.0f, rightX - leftX), rowRect.h};
    out.trailingRect  = core::ui::RectF{rowRect.right() - reserve, rowRect.y, reserve, rowRect.h};
    return out;
}

void paintLabelContent(core::ui::RectF contentRect, LabelContent const& content, bool selected) {
    if (contentRect.empty()) {
        return;
    }

    auto const& theme  = ctx().theme;
    auto const& colors = theme.colors;
    float const u      = theme.unit();

    ImDrawList* const draw = ImGui::GetWindowDrawList();
    draw->PushClipRect({contentRect.x, contentRect.y}, {contentRect.right(), contentRect.bottom()}, true);

    float curX = contentRect.x;
    if (content.leadingIcon != nullptr && content.leadingIcon[0] != '\0') {
        core::ui::Rgba8 const iconCol = selected
                                          ? colors.onPrimaryContainer
                                          : resolveColorRole(colors, content.leadingTint);
        ImVec2 const          iconSz  = ImGui::CalcTextSize(content.leadingIcon);
        draw->AddText(
            {curX, contentRect.y + (contentRect.h - iconSz.y) * 0.5f},
            toImU32(iconCol),
            content.leadingIcon
        );
        curX += iconSz.x + theme.dimens.spaceSm;
    }

    core::ui::Rgba8 const titleCol = selected ? colors.onPrimaryContainer : colors.onSurface;
    core::ui::Rgba8 const subCol   = selected
                                       ? colors.onPrimaryContainer.withAlpha(0.80f)
                                       : colors.onSurfaceVariant;

    ImVec2 const titleSz = measureTextView(content.title);
    if (content.subtitle.empty()) {
        if (!content.title.empty()) {
            draw->AddText(
                {curX, contentRect.y + (contentRect.h - titleSz.y) * 0.5f},
                toImU32(titleCol),
                content.title.data(),
                content.title.data() + content.title.size()
            );
        }
    } else {
        ImVec2 const subSz   = measureTextView(content.subtitle);
        float const  lineGap = 2.0f * u;
        float const  totalH  = titleSz.y + lineGap + subSz.y;
        float const  startY  = contentRect.y + (contentRect.h - totalH) * 0.5f;

        if (!content.title.empty()) {
            draw->AddText(
                {curX, startY},
                toImU32(titleCol),
                content.title.data(),
                content.title.data() + content.title.size()
            );
        }
        draw->AddText(
            {curX, startY + titleSz.y + lineGap},
            toImU32(subCol),
            content.subtitle.data(),
            content.subtitle.data() + content.subtitle.size()
        );
    }

    draw->PopClipRect();
}

void paintPropertyContent(core::ui::RectF contentRect, PropertyContent const& content, bool selected) {
    if (contentRect.empty()) {
        return;
    }

    auto const& theme  = ctx().theme;
    auto const& colors = theme.colors;

    ImDrawList* const draw = ImGui::GetWindowDrawList();
    draw->PushClipRect({contentRect.x, contentRect.y}, {contentRect.right(), contentRect.bottom()}, true);

    core::ui::Rgba8 const labelCol = selected
                                       ? colors.onPrimaryContainer.withAlpha(0.8f)
                                       : colors.onSurfaceVariant;
    core::ui::Rgba8 const valueCol = selected ? colors.onPrimaryContainer : colors.onSurface;

    ImVec2 const labelSz = measureTextView(content.label);
    ImVec2 const valueSz = measureTextView(content.value);

    float const valueX = std::max(
        contentRect.x + labelSz.x + theme.dimens.spaceSm,
        contentRect.right() - valueSz.x
    );

    if (!content.label.empty()) {
        float const maxLabelRight = std::max(contentRect.x, valueX - theme.dimens.spaceSm);
        draw->PushClipRect({contentRect.x, contentRect.y}, {maxLabelRight, contentRect.bottom()}, true);
        draw->AddText(
            {contentRect.x, contentRect.y + (contentRect.h - labelSz.y) * 0.5f},
            toImU32(labelCol),
            content.label.data(),
            content.label.data() + content.label.size()
        );
        draw->PopClipRect();
    }

    if (!content.value.empty()) {
        draw->AddText(
            {valueX, contentRect.y + (contentRect.h - valueSz.y) * 0.5f},
            toImU32(valueCol),
            content.value.data(),
            content.value.data() + content.value.size()
        );
    }

    draw->PopClipRect();
}

void endListItemFrame(ListItemResponse const& res) {
    ImGui::SetCursorScreenPos({res.rowRect.x, res.rowRect.y});
    ImGui::Dummy({res.rowRect.w, res.rowRect.h});
}

} // namespace playback::ui::detail
