#pragma once

#include "playback/core/ui/AdaptiveLayoutSolver.h"
#include "playback/core/ui/ThemeSpec.h"

#include <string_view>
#include <type_traits>

namespace playback::ui {

struct ListItemProps {
    bool                selected{false};
    bool                active{false};
    bool                accentBar{false}; // 3dp left selection accent bar
    bool                enabled{true};
    int                 indentLevel{0};
    float               minHeightPx{0.0f}; // 0 => theme.dimens.listItemHeight (48dp on touch)
    core::ui::ShapeRole shape{core::ui::ShapeRole::Sm};
    float               trailingReservePx{0.0f};
};

struct ListItemResponse {
    bool            clicked{false};
    bool            doubleClicked{false};
    bool            rightClicked{false};
    bool            hovered{false};
    core::ui::RectF rowRect{};
    core::ui::RectF contentRect{};
    core::ui::RectF trailingRect{};
};

struct LabelContent {
    char const*         leadingIcon{nullptr};
    std::string_view    title{};
    std::string_view    subtitle{};
    core::ui::ColorRole leadingTint{core::ui::ColorRole::OnSurfaceVariant};
};

struct PropertyContent {
    std::string_view label{};
    std::string_view value{};
};

struct NoopSlot {
    void operator()(core::ui::RectF) const noexcept {}
};

namespace detail {
[[nodiscard]] ListItemResponse beginListItemFrame(char const* id, ListItemProps const& props);
void                           paintLabelContent(core::ui::RectF contentRect, LabelContent const& content, bool selected);
void                           paintPropertyContent(core::ui::RectF contentRect, PropertyContent const& content, bool selected);
void                           endListItemFrame(ListItemResponse const& res);
} // namespace detail

template <typename ContentSlot, typename TrailingSlot = NoopSlot>
    requires(!std::is_same_v<std::decay_t<ContentSlot>, LabelContent> && !std::is_same_v<std::decay_t<ContentSlot>, PropertyContent>)
ListItemResponse listItem(
    char const*          id,
    ListItemProps const& props,
    ContentSlot&&        contentSlot,
    TrailingSlot&&       trailingSlot = {}
) {
    ListItemResponse res = detail::beginListItemFrame(id, props);
    contentSlot(res.contentRect);
    if constexpr (!std::is_same_v<std::decay_t<TrailingSlot>, NoopSlot>) {
        trailingSlot(res.trailingRect);
    }
    detail::endListItemFrame(res);
    return res;
}

template <typename TrailingSlot = NoopSlot>
ListItemResponse listItem(
    char const*          id,
    ListItemProps const& props,
    LabelContent const&  content,
    TrailingSlot&&       trailingSlot = {}
) {
    ListItemResponse res = detail::beginListItemFrame(id, props);
    detail::paintLabelContent(res.contentRect, content, props.selected);
    if constexpr (!std::is_same_v<std::decay_t<TrailingSlot>, NoopSlot>) {
        trailingSlot(res.trailingRect);
    }
    detail::endListItemFrame(res);
    return res;
}

template <typename TrailingSlot = NoopSlot>
ListItemResponse listItem(
    char const*            id,
    ListItemProps const&   props,
    PropertyContent const& content,
    TrailingSlot&&         trailingSlot = {}
) {
    ListItemResponse res = detail::beginListItemFrame(id, props);
    detail::paintPropertyContent(res.contentRect, content, props.selected);
    if constexpr (!std::is_same_v<std::decay_t<TrailingSlot>, NoopSlot>) {
        trailingSlot(res.trailingRect);
    }
    detail::endListItemFrame(res);
    return res;
}

} // namespace playback::ui
