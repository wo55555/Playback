#pragma once

#include "playback/core/ui/AdaptiveLayoutSolver.h"

#include <string_view>

namespace playback::ui {

void openAnchoredPopup(char const* id, core::ui::RectF anchorRect);
bool beginAnchoredPopup(char const* id, float minWidthPx = 0.0f);
void endAnchoredPopup();

bool menuItem(
    char const*      id,
    std::string_view label,
    char const*      icon     = nullptr,
    bool             enabled  = true,
    bool             danger   = false,
    char const*      shortcut = nullptr
);

void tooltip(char const* text);
void drawToast(std::string_view text, core::ui::RectF viewportRect, float alpha01 = 1.0f);

} // namespace playback::ui
