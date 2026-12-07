#pragma once

#include "playback/core/ui/AdaptiveLayoutSolver.h"
#include "playback/core/ui/ThemeSpec.h"

#include <imgui.h>

#include <optional>

namespace playback::ui {

struct InteractionOptions {
    bool                           enabled{true};
    float                          minHitSizePx{0.0f}; // 0 => auto: touch uses uiMetrics.minHitSizePx, pointer uses visualRect
    std::optional<core::ui::RectF> hitClipBounds{};
    bool                           allowRepeat{false};
    bool                           advanceCursor{true};
};

struct InteractionResult {
    bool                       clicked{false};
    bool                       doubleClicked{false};
    bool                       rightClicked{false};
    bool                       hovered{false};
    bool                       held{false};
    bool                       focused{false};
    core::ui::InteractionState state{core::ui::InteractionState::None};
    core::ui::RectF            visualRect{};
    core::ui::RectF            hitRect{};
    ImGuiID                    imguiId{0};
};

[[nodiscard]] InteractionResult interact(
    char const*               id,
    core::ui::RectF           visualRect,
    InteractionOptions const& opts = {}
);

[[nodiscard]] float animateFloat(ImGuiID id, float target, float durationSec = 0.16f) noexcept;

} // namespace playback::ui
