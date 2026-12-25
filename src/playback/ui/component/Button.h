#pragma once

#include "playback/core/ui/AdaptiveLayoutSolver.h"
#include "playback/core/ui/ThemeSpec.h"

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace playback::ui {

enum class ButtonVariant : uint8_t {
    Primary,
    Secondary,
    Tonal,
    Ghost,
    Glass,
    Warning,
    Danger,
};

struct ButtonProps {
    std::string_view               label{};
    char const*                    icon{nullptr};
    char const*                    trailingIcon{nullptr};
    ButtonVariant                  variant{ButtonVariant::Secondary};
    core::ui::ButtonSize           size{core::ui::ButtonSize::Sm};
    core::ui::ShapeRole            shape{core::ui::ShapeRole::Md};
    bool                           selected{false};
    bool                           enabled{true};
    bool                           fillWidth{false};
    float                          explicitWidthPx{0.0f};
    float                          explicitHeightPx{0.0f};
    core::ui::ColorRole            statusDot{core::ui::ColorRole::None};
    char const*                    tooltip{nullptr};
    std::optional<core::ui::RectF> hitClipBounds{};
};

struct SegmentItem {
    std::string_view label{};
    char const*      icon{nullptr};
    char const*      tooltip{nullptr};
    bool             enabled{true};
};

bool button(char const* id, ButtonProps const& props);
bool iconButton(char const* id, char const* icon, ButtonProps props = {});
bool segmentedControl(
    char const*                  id,
    std::span<SegmentItem const> items,
    int&                         selectedIndex,
    core::ui::ButtonSize         size      = core::ui::ButtonSize::Sm,
    bool                         fillWidth = false
);

} // namespace playback::ui
