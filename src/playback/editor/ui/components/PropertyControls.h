#pragma once

#include "playback/editor/ui/EditorTheme.h"

#include <functional>
#include <string_view>

namespace playback::editor::ui::property {

enum class ButtonVariant {
    Secondary,
    Primary,
    Warning,
    Danger,
    Subtle,
};

enum class TriState {
    Off,
    On,
    Mixed,
};

struct ActionButtonSpec {
    char const*   label{};
    char const*   icon{};
    ButtonVariant variant{ButtonVariant::Secondary};
    bool          enabled{true};
    char const*   tooltip{};
};

struct InspectorHeaderOptions {
    std::string_view      badgeText{};
    ImU32                 badgeColor{theme::kAccent};
    float                 rightSlotWidth{0.0f};
    std::function<void()> renderRightSlot{};
};

struct CardOptions {
    bool        defaultOpen{true};
    bool        collapsible{true};
    // Dim text after the title, such as a count.
    char const* badgeText{};
    bool*       toggleValue{nullptr};
    bool*       toggleChanged{nullptr};
    bool        toggleDisabled{false};
};

struct CardHeaderLook {
    char const*      title{};
    std::string_view badge{};
    // Shown instead of badge when the full badge does not fit; when neither fits, the badge is left out.
    std::string_view badgeCompact{};
    // Right edge for the title and badge; header controls such as actions sit to the right of it.
    float rightX{};
    bool  collapsible{true};
    bool  open{true};
    bool  hovered{false};
    // The header sits inside the open card's child window instead of standing alone as a collapsed card.
    bool inChild{false};
};

void beginInspector(std::string_view title, std::string_view objectName);
void beginInspector(std::string_view title, std::string_view subtitle, InspectorHeaderOptions const& options);
[[nodiscard]] float inspectorHeaderIconSlotWidth(int buttonCount);
// Draws the shared section header row (metrics::cardHeader() high): hover tint, collapse chevron, bold title, dim
// badge.
void drawCardHeader(ImDrawList* drawList, ImVec2 cardMin, float cardMaxX, CardHeaderLook const& look);
// Begins a clean de-boxed inspector section; pair with endCard() only when this returns true.
bool beginCard(char const* id, char const* title, CardOptions const& options = {});
void endCard();
bool beginSection(char const* label, bool defaultOpen = true);
void endSection();
void statusPill(char const* text, ImU32 accentColor, bool rightAligned = false);
bool triStateCheckbox(char const* label, TriState state, char const* mixedHint = nullptr);
void beginDangerFooter();
void endDangerFooter();
void textRow(char const* label, char const* value);
// Splits a localized "Label: Value" or "标签：值" string into a styled two-column textRow.
void formattedRow(std::string_view text);
void separator();
bool actionButton(
    char const*   label,
    bool          enabled = true,
    ButtonVariant variant = ButtonVariant::Secondary,
    char const*   icon    = nullptr,
    char const*   tooltip = nullptr
);
// Draws two buttons side-by-side in equal halves when both labels fit; stacks vertically in narrow panels.
// Returns 0 if the first button was clicked, 1 if the second was clicked, or -1 otherwise.
int actionButtonPair(ActionButtonSpec const& first, ActionButtonSpec const& second);
bool choiceChip(char const* label, bool active, float width = -1.0f, ImU32 accent = theme::kAccent);
// Recessed pill trough with raised concentric active segment; returns newly selected index or -1 if unchanged.
int segmentedControl(char const* id, char const* const* labels, int count, int activeIndex, float width = -1.0f);
// A label with a switch at the right end of the row, `height` high (the frame height when 0). A disabled switch keeps
// its look at 40% opacity. Returns true when clicked; the caller flips the value.
bool switchRow(char const* id, std::string_view label, bool value, bool enabled = true, float height = 0.0f);

// Cohesive 3-axis numeric strip with internal muted axis indicators (X/Y/Z), drag-to-scrub & tap-to-edit.
bool vec3InputRow(
    char const* id,
    char const* label,
    float       values[3],
    float       speed           = 0.05f,
    float       minVal          = 0.0f,
    float       maxVal          = 0.0f,
    char const* format          = "%.3f",
    bool*       activeEditEnded = nullptr
);

// Cohesive 2-axis numeric strip (e.g. Yaw / Pitch) with internal muted axis tags.
bool vec2InputRow(
    char const* id,
    char const* label,
    char const* axis0Label,
    char const* axis1Label,
    float       values[2],
    float       speed           = 0.1f,
    float       minVal          = 0.0f,
    float       maxVal          = 0.0f,
    char const* format          = "%.2f",
    bool*       activeEditEnded = nullptr
);

// Adaptive numeric slider row: compact 1-line slider for pointer input, or 2-line anti-drift stepper/slider + direct
// numeric edit pill for touch input. Sets *activeEditEnded when an edit commits (release, stepper, reset, or entry).
// When allowExceedMax is true, slider track dragging still maps [minVal, maxVal] while displayed value, direct
// numeric popup input, and touch steppers enforce only >= minVal.
bool numericSliderRow(
    char const* id,
    char const* label,
    float*      value,
    float       minVal,
    float       maxVal,
    float       step,
    char const* format,
    float       defaultValue,
    bool        antiDriftTouch,
    bool*       activeEditEnded = nullptr,
    bool        allowExceedMax  = false
);

} // namespace playback::editor::ui::property
