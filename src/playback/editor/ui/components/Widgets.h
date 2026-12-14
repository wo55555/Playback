#pragma once

#include "imgui.h"

#include <array>
#include <cmath>
#include <string>

namespace playback::editor::ui::widgets {

constexpr int kTicksPerSecond = 20;

struct AspectPreset {
    char const* label;
    float       ratio;
};

inline constexpr std::array kAspectPresets{
    AspectPreset{"16:9",   16.0f / 9.0f},
    AspectPreset{"21:9",   21.0f / 9.0f},
    AspectPreset{"4:3",    4.0f / 3.0f },
    AspectPreset{"1:1",    1.0f        },
    AspectPreset{"9:16",   9.0f / 16.0f},
    AspectPreset{"2.39:1", 2.39f       },
};

[[nodiscard]] inline char const* aspectPresetLabel(float ratio) {
    for (auto const& preset : kAspectPresets) {
        if (std::abs(preset.ratio - ratio) < 0.01f) return preset.label;
    }
    return nullptr;
}

// mm:ss.cc, shared by every panel that shows a timeline position.
[[nodiscard]] std::string formatTick(int tick);

// Ruler labels: always m:ss so the unit is unambiguous ("0:05", "1:05").
[[nodiscard]] std::string formatTickCompact(int tick);

[[nodiscard]] float iconButtonSize();

bool iconButton(char const* id, char const* icon, char const* tooltip, bool enabled = true);

// Icon button that stays lit while `active`, for view toggles in toolbars.
bool iconToggle(char const* id, char const* icon, char const* tooltip, bool active, bool enabled = true);

// Paints unified symmetric rail-button chrome (used by both the timeline tool strip and inspector icon rails)
// and returns the foreground icon color.
[[nodiscard]] ImU32 drawRailButtonChrome(
    ImDrawList*   drawList,
    ImVec2 const& minPos,
    float         size,
    bool          active,
    bool          hovered,
    bool          held,
    bool          enabled = true
);

// Icon glyphs are drawn larger than body text so they read as buttons rather than characters.
[[nodiscard]] float iconGlyphSize();

// Centres an icon glyph on its ink box inside a square of `boxSize`.
void drawIconCentred(ImDrawList* drawList, char const* icon, ImVec2 const& origin, float boxSize, ImU32 color);

// Y offset that puts the cap height of body text on a box's centre line.
[[nodiscard]] float textOffsetInBox(float boxHeight);

// Same, but centres the run's real glyph ink: CJK ideographs sit well below the Latin cap height.
[[nodiscard]] float textOffsetInBox(float boxHeight, char const* text);

// Draw Y putting the run's ink centre on `centreY`; prefer it when the box origin is fractional.
[[nodiscard]] float textYForCentre(float centreY, char const* text);

// Optical centre of a run drawn at `drawY`; align icons to this rather than to the row.
[[nodiscard]] float textInkCentre(float drawY, char const* text);

// Icon whose ink centre lands on `centre`, for rows whose height is not a whole number of pixels.
void drawIconAtCentre(ImDrawList* drawList, char const* icon, ImVec2 const& centre, ImU32 color);

// Transport and window glyphs drawn from primitives so they share one weight and exact centring.
enum class VectorIcon {
    SkipStart,
    StepBack,
    Play,
    Pause,
    StepForward,
    SkipEnd,
    Maximize,
    Restore,
    SelectCursor,
    BoxSelect,
    PenTool,
    SnapMagnet,
    MarkIn,
    MarkOut,
    Pin,
    PinFilled,
    MultiTrack
};

void drawVectorIcon(ImDrawList* drawList, ImVec2 const& centre, float boxSize, ImU32 color, VectorIcon icon);

bool vectorIconButton(char const* id, VectorIcon icon, char const* tooltip, bool active = false, bool enabled = true);

// Tooltip for the last item, drawn on the foreground list so panel windows never cover it.
void itemTooltip(char const* text);
// The editor tooltip at a fixed top edge, starting at startX but kept within [left, right].
void hoverTooltipBelow(char const* text, float startX, float top, float left, float right);

// Vertical rule between toolbar groups, centred in the row that starts at rowTop.
void toolbarDivider(ImDrawList* drawList, float x, float rowTop, float rowHeight);

// Same, for hit regions tested manually rather than through an ImGui item.
void hoverTooltip(char const* text);

// Flat combo-looking chip, exactly one icon button tall; returns true when clicked so callers can open a popup.
bool dropdownChip(
    char const* id,
    char const* label,
    char const* tooltip = nullptr,
    bool        enabled = true,
    char const* icon    = nullptr
);

// Width the chip will occupy, for callers that centre a group of controls.
[[nodiscard]] float dropdownChipWidth(char const* label, char const* icon = nullptr);

// Opens `popupId` pinned under the last item instead of at the mouse; call right after the trigger item.
void openAnchoredPopup(char const* popupId);
// Same, pinned under an explicit screen rectangle (a drawn timeline segment rather than an ImGui item).
void openAnchoredPopup(char const* popupId, ImVec2 anchorMin, ImVec2 anchorMax);

// Width of the control the popup was anchored to, or 0 when this window did not open it.
[[nodiscard]] float anchoredPopupTriggerWidth(char const* popupId);

// Begins a popup opened with openAnchoredPopup, padded like a menu; call endAnchoredPopup only when it returns true.
// `minWidth` widens it past the trigger (a list of names under a narrow chip); it never goes off screen.
bool beginAnchoredPopup(char const* popupId, float minWidth = 0.0f);
void endAnchoredPopup();
// Once a frame before the panels draw: Esc closes the topmost open popup or menu, one per press, and the press is
// consumed so nothing else acts on it.
void closeTopPopupOnEscape();
// Marks the current Esc press as handled until the key is released, so later Esc checks this frame, the editor's own
// Esc shortcut and the hold-to-exit all ignore it.
void consumeEscape();

// ImGui::BeginMenu / BeginCombo with the same menu padding; pair with endMenu / endCombo only when they return true.
bool beginMenu(char const* label, bool enabled = true);
void endMenu();
bool beginCombo(char const* id, char const* preview);
void endCombo();

// Draws the shared "no active project" placeholder.
void noActiveProjectPlaceholder();

} // namespace playback::editor::ui::widgets
