#pragma once

#include "playback/core/ui/ThemeSpec.h"

#include <string>
#include <string_view>

namespace playback::ui {

struct SearchBarProps {
    std::string_view    hint{};
    float               widthPx{0.0f};  // 0 => fill available width
    float               heightPx{0.0f}; // 0 => theme.dimens.searchBarHeight
    core::ui::ShapeRole shape{core::ui::ShapeRole::Pill};
    bool                clearable{true};
    bool                enabled{true};
};

bool searchBar(char const* id, std::string& query, SearchBarProps const& props = {});

} // namespace playback::ui
