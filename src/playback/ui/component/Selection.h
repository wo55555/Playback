#pragma once

#include "playback/core/ui/ThemeSpec.h"

#include <string_view>

namespace playback::ui {

struct ChipProps {
    std::string_view    label{};
    char const*         icon{nullptr};
    bool                selected{false};
    bool                enabled{true};
    core::ui::ColorRole dotColor{core::ui::ColorRole::None};
    char const*         tooltip{nullptr};
};

struct SliderProps {
    std::string_view label{};
    float            minValue{0.0f};
    float            maxValue{1.0f};
    float            step{0.05f};
    char const*      format{"%.2f"};
    bool             enabled{true};
};

bool switchRow(char const* id, std::string_view label, bool& value, bool enabled = true);
bool checkboxRow(char const* id, std::string_view label, bool& value, bool enabled = true);
bool filterChip(char const* id, ChipProps const& props);
void statusBadge(
    std::string_view    text,
    core::ui::ColorRole tone    = core::ui::ColorRole::Tonal,
    char const*         icon    = nullptr,
    bool                showDot = false
);
bool sliderRow(char const* id, float& value, SliderProps const& props);

} // namespace playback::ui
