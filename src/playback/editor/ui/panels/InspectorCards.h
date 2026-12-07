#pragma once

#include "imgui.h"

#include <string>

namespace playback::editor::ui {

struct CollapsibleCardSpec {
    char const* id{};
    char const* title{};
    std::string badge;
    // Shown instead of badge when the full badge does not fit; when neither fits, the badge is left out.
    std::string badgeCompact;
    char const* actionLabel{};
    bool        actionEnabled{true};
    // Shown when the disabled action is hovered.
    char const* actionDisabledTooltip{};
    // A switch at the right end of the header, left of the action. Flips the value when clicked.
    bool* switchValue{};
    bool  switchEnabled{true};
};

// Like property::beginCard, plus a right-aligned text action in the header. The open state lives in `open`.
// Pair with endCollapsibleCard() only when this returns true.
bool beginCollapsibleCard(CollapsibleCardSpec const& spec, bool& open, bool* actionClicked = nullptr);
void endCollapsibleCard();

// Cut at whole UTF-8 characters to fit maxWidth in the current font, with "..." at the end or in the middle.
[[nodiscard]] std::string ellipsizeEnd(std::string const& text, float maxWidth);
[[nodiscard]] std::string ellipsizeMiddle(std::string const& text, float maxWidth);

void drawWrappedHint(std::string const& text);
// Disabled text on one line, cut with an ellipsis to the space left of the cursor; tooltip is shown on hover.
void drawFittedHint(std::string const& text, char const* tooltip = nullptr);
void drawNoticeLine(std::string const& text, ImU32 color, char const* icon = nullptr);
// A tooltip drawn left of the anchor (above it when there is no room), for controls at the panel's right edge.
void drawSideTooltip(char const* text, ImVec2 anchorMin, ImVec2 anchorMax);

} // namespace playback::editor::ui
