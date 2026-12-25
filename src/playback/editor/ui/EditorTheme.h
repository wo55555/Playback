#pragma once

#include "playback/core/ui/UiMetrics.h"

#include "imgui.h"

#include <algorithm>
#include <cmath>

namespace playback::editor::ui::theme {

// Single source of truth for editor colours; panels reference these instead of local literals.
[[nodiscard]] constexpr ImU32 withAlpha(ImU32 colour, int alpha) {
    return (colour & ~IM_COL32_A_MASK) | (static_cast<ImU32>(alpha) << IM_COL32_A_SHIFT);
}

// Five-step cool-obsidian tonal elevation ladder (< 4% slate saturation).
constexpr ImU32 kSurfaceCanvas      = IM_COL32(0x0d, 0x0f, 0x13, 0xff);
constexpr ImU32 kSurfaceBase        = IM_COL32(0x13, 0x16, 0x1c, 0xff);
constexpr ImU32 kSurfaceRaised      = IM_COL32(0x19, 0x1d, 0x25, 0xff);
constexpr ImU32 kSurfaceInteractive = IM_COL32(0x20, 0x25, 0x2f, 0xff);
constexpr ImU32 kSurfaceHover       = IM_COL32(0x28, 0x2f, 0x3c, 0xff);
constexpr ImU32 kSurfaceActive      = IM_COL32(0x31, 0x39, 0x49, 0xff);
constexpr ImU32 kBorderSubtle       = IM_COL32(0xff, 0xff, 0xff, 0x0e); // ~5.5% hairline
constexpr ImU32 kBorderStrong       = IM_COL32(0xff, 0xff, 0xff, 0x26); // ~15% hover/focus rim
constexpr ImU32 kTopHighlight       = IM_COL32(0xff, 0xff, 0xff, 0x12); // ~7% ambient top sheen

// Translucent obsidian glass palette shared by full-bleed touch overlays and camera rig.
constexpr ImU32 kGlassBg       = IM_COL32(15, 18, 25, 224);   // obsidian glass
constexpr ImU32 kGlassBorder   = IM_COL32(255, 255, 255, 24); // crisp 1px hairline border
constexpr ImU32 kGlassBorderHi = IM_COL32(255, 255, 255, 56); // hover/active hairline
constexpr ImU32 kGlassTopSheen = IM_COL32(255, 255, 255, 26); // clipped 1px top specular sheen

constexpr ImU32 kBgPanel         = kSurfaceBase;
constexpr ImU32 kBgHeader        = kSurfaceRaised;
constexpr ImU32 kBorder          = IM_COL32(0xff, 0xff, 0xff, 0x16); // ~8.5% white translucent hairline
constexpr ImU32 kText            = IM_COL32(0xee, 0xf1, 0xf6, 0xff);
constexpr ImU32 kTextSecondary   = IM_COL32(0xa4, 0xad, 0xbd, 0xff);
constexpr ImU32 kTextDim         = IM_COL32(0x8d, 0x96, 0xa8, 0xff);
constexpr ImU32 kAccent          = IM_COL32(0x3b, 0x82, 0xf6, 0xff);
constexpr ImU32 kAccentHover     = IM_COL32(0x60, 0xa5, 0xfa, 0xff);
constexpr ImU32 kSelected        = IM_COL32(0xff, 0xd2, 0x3c, 0xff);
constexpr ImU32 kHover           = IM_COL32(0x3b, 0x82, 0xf6, 0x38);
constexpr ImU32 kSuccess         = IM_COL32(0x66, 0xc8, 0x7a, 0xff);
constexpr ImU32 kWarning         = IM_COL32(0xf2, 0xa3, 0x3c, 0xff);
constexpr ImU32 kSpeedFast       = IM_COL32(0xf5, 0x9e, 0x0b, 0xff);
constexpr ImU32 kSpeedSlow       = IM_COL32(0x38, 0xbd, 0xf8, 0xff);
constexpr ImU32 kFreezeAccent    = IM_COL32(0x60, 0xc8, 0xff, 0xff);
constexpr ImU32 kTimelapseAccent = IM_COL32(0xb4, 0x7a, 0xff, 0xff);
constexpr ImU32 kTimeOfDayAccent = IM_COL32(0xf6, 0xb8, 0x4c, 0xff);
constexpr ImU32 kAudioAccent     = IM_COL32(0x34, 0xd3, 0x99, 0xff);
constexpr ImU32 kError           = IM_COL32(0xf0, 0x60, 0x5c, 0xff);

// Generic controls.
constexpr ImU32 kInputBg             = IM_COL32(0x0f, 0x12, 0x17, 0xff);
constexpr ImU32 kInputBgHover        = IM_COL32(0x16, 0x1a, 0x22, 0xff);
constexpr ImU32 kInputBgActive       = IM_COL32(0x1c, 0x22, 0x2d, 0xff);
constexpr ImU32 kButton              = kSurfaceInteractive;
constexpr ImU32 kButtonHover         = kSurfaceHover;
constexpr ImU32 kButtonActive        = kSurfaceActive;
constexpr ImU32 kButtonBorder        = IM_COL32(0xff, 0xff, 0xff, 0x18);
constexpr ImU32 kButtonPrimary        = IM_COL32(0x25, 0x63, 0xeb, 0xff);
constexpr ImU32 kButtonPrimaryHover   = IM_COL32(0x3b, 0x82, 0xf6, 0xff);
constexpr ImU32 kButtonPrimaryActive  = IM_COL32(0x1d, 0x4e, 0xd8, 0xff);
constexpr ImU32 kButtonPrimaryBorder = IM_COL32(0x93, 0xc5, 0xfd, 0x45);
constexpr ImU32 kButtonPrimaryText    = IM_COL32(0xf8, 0xfa, 0xfc, 0xff);
constexpr ImU32 kButtonDisabled       = IM_COL32(0x1e, 0x25, 0x32, 0xff);
constexpr ImU32 kButtonDisabledText   = IM_COL32(0x7c, 0x87, 0x9b, 0xff);
constexpr ImU32 kButtonDisabledBorder = IM_COL32(0x2d, 0x36, 0x48, 0xff);
constexpr ImU32 kButtonWarning       = IM_COL32(0xf5, 0x9e, 0x0b, 0x18);
constexpr ImU32 kButtonWarningHover  = IM_COL32(0xf5, 0x9e, 0x0b, 0x2c);
constexpr ImU32 kButtonWarningActive = IM_COL32(0xf5, 0x9e, 0x0b, 0x3c);
constexpr ImU32 kButtonWarningBorder = IM_COL32(0xf5, 0x9e, 0x0b, 0x40);
constexpr ImU32 kButtonWarningText   = IM_COL32(0xf6, 0xc1, 0x67, 0xff);
constexpr ImU32 kButtonDanger        = IM_COL32(0xef, 0x44, 0x44, 0x16);
constexpr ImU32 kButtonDangerHover   = IM_COL32(0xef, 0x44, 0x44, 0x2e);
constexpr ImU32 kButtonDangerActive  = IM_COL32(0xef, 0x44, 0x44, 0x40);
constexpr ImU32 kButtonDangerBorder  = IM_COL32(0xef, 0x44, 0x44, 0x3e);
constexpr ImU32 kButtonDangerText    = IM_COL32(0xf4, 0x7b, 0x7b, 0xff);
constexpr ImU32 kButtonSubtle        = IM_COL32(0x00, 0x00, 0x00, 0x00);
constexpr ImU32 kButtonSubtleHover   = IM_COL32(0xff, 0xff, 0xff, 0x12);
constexpr ImU32 kButtonSubtleActive  = IM_COL32(0xff, 0xff, 0xff, 0x1c);
constexpr ImU32 kButtonSubtleBorder  = IM_COL32(0x00, 0x00, 0x00, 0x00);
constexpr ImU32 kScrollThumb         = IM_COL32(0xff, 0xff, 0xff, 0x2a);
// Timeline zoom bar: a thin slate bar with ring handles, brightening on hover and drag.
constexpr ImU32 kRangeTrack       = IM_COL32(0x1e, 0x23, 0x2c, 0xff);
constexpr ImU32 kRangeThumb       = IM_COL32(0x44, 0x4d, 0x5e, 0xff);
constexpr ImU32 kRangeThumbHover  = IM_COL32(0x56, 0x62, 0x76, 0xff);
constexpr ImU32 kRangeThumbActive = IM_COL32(0x6b, 0x79, 0x91, 0xff);
constexpr ImU32 kRangeHandle      = IM_COL32(0xc4, 0xcc, 0xda, 0xff);

// Shapes past ImGui's own cursors; Windows has no grab hand, so the cursor hook draws these.
constexpr ImGuiMouseCursor kCursorGrab     = ImGuiMouseCursor_COUNT;
constexpr ImGuiMouseCursor kCursorGrabbing = ImGuiMouseCursor_COUNT + 1;

// Timeline surfaces.
constexpr ImU32 kTimelineBg          = IM_COL32(0x0f, 0x12, 0x17, 0xff);
constexpr ImU32 kTimelineSidebar     = IM_COL32(0x15, 0x19, 0x20, 0xff);
constexpr ImU32 kTimelineRuler       = IM_COL32(0x13, 0x16, 0x1d, 0xff);
constexpr ImU32 kTimelineTrackBg     = IM_COL32(0x12, 0x15, 0x1b, 0xff);
constexpr ImU32 kLine                = kBorder;
constexpr ImU32 kRulerMajor          = IM_COL32(0x7c, 0x86, 0x98, 0xff);
constexpr ImU32 kRulerMinor          = IM_COL32(0x3a, 0x42, 0x52, 0xff);
constexpr ImU32 kTrackGrid           = IM_COL32(0xff, 0xff, 0xff, 0x0a);
constexpr ImU32 kRowHighlight        = IM_COL32(0xff, 0xff, 0xff, 0x0c);
constexpr ImU32 kRowSelectedBorder   = IM_COL32(0x5b, 0x8d, 0xd9, 0x88);
constexpr ImU32 kKeyframe            = IM_COL32(0x46, 0xc8, 0xa0, 0xff);
constexpr ImU32 kKeyframeFirstPerson = IM_COL32(0x4f, 0xc3, 0xf7, 0xff);
constexpr ImU32 kKeyframeThirdPerson = IM_COL32(0xb8, 0x86, 0xf8, 0xff);
constexpr ImU32 kKeyframeSelected    = IM_COL32(0xff, 0xd2, 0x3c, 0xff);
constexpr ImU32 kKeyframeDisabled    = IM_COL32(0x6a, 0x6a, 0x6a, 0xff);
constexpr ImU32 kKeyframeOutline     = kSurfaceCanvas;
constexpr ImU32 kPlayhead            = IM_COL32(0xf8, 0xfa, 0xfc, 0xff);
constexpr ImU32 kPlayheadLabel       = IM_COL32(0x0d, 0x0f, 0x13, 0xff);
constexpr ImU32 kExportRange         = withAlpha(kAccent, 0x59);
// In/out markers, drawn in the ruler band.
constexpr ImU32 kExportBracket = IM_COL32(0xff, 0xd2, 0x3c, 0xff);
constexpr ImU32 kExportBand    = IM_COL32(0xff, 0xd2, 0x3c, 0x44);
constexpr ImU32 kGapWarning    = IM_COL32(0xf5, 0x9e, 0x0b, 0xff);
constexpr ImU32 kGapHatch      = IM_COL32(0xf5, 0x9e, 0x0b, 0x66);
constexpr ImU32 kTrackDisabled = IM_COL32(0x32, 0x38, 0x46, 0xff);

// Cameras take a colour from this palette by creation order; the row fill uses it at low alpha.
constexpr ImU32 kTrackPalette[] = {
    IM_COL32(0x4f, 0x8f, 0xe0, 0xff),
    IM_COL32(0x46, 0xc8, 0xa0, 0xff),
    IM_COL32(0xe0, 0xa0, 0x40, 0xff),
    IM_COL32(0xd0, 0x6a, 0x6a, 0xff),
    IM_COL32(0xa0, 0x7f, 0xd8, 0xff),
    IM_COL32(0x58, 0xb4, 0xc8, 0xff),
    IM_COL32(0xc8, 0xc8, 0x58, 0xff),
    IM_COL32(0xd8, 0x88, 0xb8, 0xff),
};
constexpr int kTrackPaletteSize = static_cast<int>(sizeof(kTrackPalette) / sizeof(kTrackPalette[0]));

[[nodiscard]] constexpr ImU32 trackColor(int index) {
    int const wrapped = ((index % kTrackPaletteSize) + kTrackPaletteSize) % kTrackPaletteSize;
    return kTrackPalette[wrapped];
}
constexpr int kTrackFillAlpha         = 0x2e;
constexpr int kTrackFillSelectedAlpha = 0x52;

// Inspector surfaces.
constexpr ImU32 kInspectorHeader     = kSurfaceRaised;
constexpr ImU32 kInspectorCard       = kSurfaceRaised;
constexpr ImU32 kInspectorCardHeader = kSurfaceInteractive;
constexpr ImU32 kInspectorCardBorder = kBorderSubtle;
constexpr ImU32 kSection             = kSurfaceInteractive;
constexpr ImU32 kSectionHover        = kSurfaceHover;
constexpr ImU32 kFineDivider         = kBorderSubtle;
constexpr ImU32 kAxisX               = IM_COL32(0xe0, 0x5a, 0x5a, 0xff); // Muted coral-red
constexpr ImU32 kAxisY               = IM_COL32(0x6b, 0xcb, 0x5c, 0xff); // Muted emerald-lime
constexpr ImU32 kAxisZ               = IM_COL32(0x4d, 0x94, 0xf8, 0xff); // Muted studio blue
constexpr ImU32 kAxisNeutral         = IM_COL32(0x4a, 0x53, 0x64, 0xff);
constexpr ImU32 kRailBg              = IM_COL32(0x10, 0x13, 0x18, 0xff);
constexpr ImU32 kRailActive          = kAccent;

// Viewport and icon surfaces.
constexpr ImU32 kViewportBg    = kSurfaceCanvas;
constexpr ImU32 kIconActive    = IM_COL32(0xee, 0xf1, 0xf6, 0xff);
constexpr ImU32 kIconInactive  = IM_COL32(0xb8, 0xc0, 0xce, 0xff);
constexpr ImU32 kIconHighlight = IM_COL32(0xff, 0xff, 0xff, 0xff);
constexpr ImU32 kOverlayBg     = IM_COL32(0x15, 0x19, 0x21, 0xec);
constexpr ImU32 kOverlayHover  = IM_COL32(0x3b, 0x82, 0xf6, 0x38);
// Tooltips sit over obsidian panels, so they use a raised slate fill, hairline rim and soft drop shadow.
constexpr ImU32 kTooltipBg     = IM_COL32(0x1c, 0x21, 0x2b, 0xfa);
constexpr ImU32 kTooltipBorder = IM_COL32(0xff, 0xff, 0xff, 0x1e);
constexpr ImU32 kTooltipShadow = IM_COL32(0x00, 0x00, 0x00, 0x90);
// Dims the editor behind modal dialogs so the dialog reads as the only live surface.
constexpr ImU32 kModalDim           = IM_COL32(0x05, 0x07, 0x0a, 0xaa);
constexpr ImU32 kCameraPath         = IM_COL32(0xff, 0xff, 0x20, 0xeb);
constexpr ImU32 kCameraPathSelected = IM_COL32(0xff, 0x30, 0x30, 0xff);
constexpr ImU32 kCameraPathPlayhead = IM_COL32(0x20, 0xff, 0x20, 0xff);

constexpr float kPanelPadding      = 8.0f;
constexpr float kInspectorPaddingX = 16.0f;
constexpr float kInspectorPaddingY = 14.0f;
constexpr float kItemSpacing       = 4.0f;
constexpr float kFrameRounding     = 6.0f;
constexpr float kButtonRounding    = 7.0f;
constexpr float kCardRounding      = 10.0f;
constexpr float kFineDividerWidth  = 0.75f;

// Design sizes at UI scale 1; metrics:: multiplies them by the active scale.
constexpr float kControlHeight        = 28.0f;
constexpr float kIconSize             = 16.0f;
constexpr float kIconTextGap          = 6.0f;
constexpr float kToolbarDividerHeight = 20.0f;
constexpr float kCardHeaderHeight     = 34.0f;
constexpr float kInspectorScrollbar   = 7.0f;
constexpr ImU32 kToolbarDivider       = IM_COL32(0xff, 0xff, 0xff, 0x14);

void apply();

} // namespace playback::editor::ui::theme

// Every editor dimension derives from the font size, so raising theme::kEditorFontScale rescales the whole editor.
namespace playback::editor::ui::metrics {

void                                     setActiveUiMetrics(core::ui::UiMetrics const& uiMetrics) noexcept;
[[nodiscard]] core::ui::UiMetrics const& activeUiMetrics() noexcept;

[[nodiscard]] inline float font() { return ImGui::GetFontSize(); }

// Ratio of the live font size to the rasterised base, i.e. the active UI scale.
[[nodiscard]] inline float scale() { return std::max(1.0f, font() / 14.0f); }

[[nodiscard]] inline float iconButton() {
    float const base = std::round(font() + 9.0f * scale());
    return activeUiMetrics().isTouch() ? std::max(base, std::round(activeUiMetrics().minHitSizePx)) : base;
}
// Above body-text size so icons read as controls; Lucide fills its em box, so the margin stays small.
[[nodiscard]] inline float iconGlyph() { return font() * 1.12f; }
[[nodiscard]] inline float toolbarRow() { return iconButton() + 4.0f * scale(); }
[[nodiscard]] inline float sceneTabRow() { return std::max(28.0f, std::round(font() + 10.0f * scale())); }
[[nodiscard]] inline float ruler() { return std::max(22.0f, std::round(font() * 1.32f)); }
[[nodiscard]] inline float statusBar() { return font() + 4.0f * scale(); }
[[nodiscard]] inline float cameraRow() {
    float const base = std::round(font() * 2.28f);
    return activeUiMetrics().isTouch() ? std::max(base, std::round(activeUiMetrics().rowHeightPx)) : base;
}
[[nodiscard]] inline float subRow() {
    float const base = font() * 1.55f;
    return activeUiMetrics().isTouch() ? std::max(base, std::round(activeUiMetrics().rowHeightPx * 0.85f)) : base;
}
[[nodiscard]] inline float propertyRow() {
    float const base = font() + 8.0f * scale();
    return activeUiMetrics().isTouch() ? std::max(base, std::round(activeUiMetrics().minHitSizePx * 0.9f)) : base;
}
[[nodiscard]] inline float rail() { return iconButton() + 6.0f * scale(); }
[[nodiscard]] inline float rangeBar() { return std::max(18.0f, std::round(font() * 1.00f)); }
[[nodiscard]] inline float labelColumn() { return font() * 4.6f; }
[[nodiscard]] inline float splitter() {
    float const base = 4.0f * scale();
    return activeUiMetrics().isTouch() ? std::max(base, 10.0f * activeUiMetrics().dpiScale) : base;
}
[[nodiscard]] inline float trackSwatch() { return std::max(3.0f, 3.0f * scale()); }
[[nodiscard]] inline float keyframeRadius() { return std::max(3.0f, font() * 0.24f); }
[[nodiscard]] inline float gutter() { return 6.0f * scale(); }
[[nodiscard]] inline float control() {
    float const base = std::round(theme::kControlHeight * scale());
    return activeUiMetrics().isTouch() ? std::max(base, std::round(activeUiMetrics().minHitSizePx)) : base;
}
// A toolbar row holding design-height controls, with the same vertical padding as toolbarRow().
[[nodiscard]] inline float controlRow() { return control() + 4.0f * scale(); }
[[nodiscard]] inline float icon() { return std::round(theme::kIconSize * scale()); }
[[nodiscard]] inline float iconTextGap() { return std::round(theme::kIconTextGap * scale()); }
[[nodiscard]] inline float toolbarDivider() { return std::round(theme::kToolbarDividerHeight * scale()); }
[[nodiscard]] inline float cardHeader() {
    float const base = std::round(theme::kCardHeaderHeight * scale());
    return activeUiMetrics().isTouch() ? std::max(base, std::round(activeUiMetrics().rowHeightPx)) : base;
}

} // namespace playback::editor::ui::metrics
