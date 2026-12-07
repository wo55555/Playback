#pragma once

#include "playback/core/ui/AdaptiveLayoutSolver.h"
#include "playback/core/ui/ThemeSpec.h"

#include <imgui.h>

#include <string_view>

namespace playback::ui {

struct CardProps {
    std::string_view      title{};
    char const*           icon{nullptr};
    core::ui::SurfaceRole surface{core::ui::SurfaceRole::Low};
    bool                  collapsible{false};
    bool                  defaultOpen{true};
    bool*                 openState{nullptr};
    float                 headerTrailingReservePx{0.0f};
};

struct CapsuleProps {
    core::ui::SurfaceRole surface{core::ui::SurfaceRole::GlassElevated};
    float                 paddingDp{6.0f};
    float                 innerItemHeightPx{0.0f};
};

bool beginCard(char const* id, CardProps const& props, core::ui::RectF* outHeaderTrailingRect = nullptr);
void endCard();

bool beginFrostedCapsule(
    char const*         id,
    ImVec2              pos,
    ImVec2              pivot,
    CapsuleProps const& props,
    float*              outInnerRadiusPx = nullptr
);
void endFrostedCapsule();

bool drawModalScrim(char const* id, core::ui::RectF viewportRect, bool dismissOnClick = true);

bool beginSheet(
    char const*                   id,
    core::ui::RectF               rect,
    core::ui::SurfacePresentation presentation,
    std::string_view              title,
    bool*                         outCloseClicked = nullptr
);
void endSheet();

template <typename HeaderTrailingSlot, typename BodySlot>
void card(
    char const*          id,
    CardProps const&     props,
    HeaderTrailingSlot&& trailingSlot,
    BodySlot&&           bodySlot
) {
    core::ui::RectF trailingRect{};
    bool const      bodyOpen = beginCard(id, props, &trailingRect);
    if (!trailingRect.empty()) {
        trailingSlot(trailingRect);
    }
    if (bodyOpen) {
        bodySlot();
    }
    endCard();
}

} // namespace playback::ui
