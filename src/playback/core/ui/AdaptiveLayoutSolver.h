#pragma once

#include "playback/core/ui/DisplayMetrics.h"
#include "playback/core/ui/UiMetrics.h"

#include <cstdint>
#include <optional>

namespace playback::core::ui {

struct RectF {
    float x{0.0f};
    float y{0.0f};
    float w{0.0f};
    float h{0.0f};

    [[nodiscard]] constexpr float right() const noexcept { return x + w; }
    [[nodiscard]] constexpr float bottom() const noexcept { return y + h; }
    [[nodiscard]] constexpr bool  empty() const noexcept { return w <= 0.0f || h <= 0.0f; }

    [[nodiscard]] constexpr bool contains(float px, float py) const noexcept {
        return !empty() && px >= x && px <= right() && py >= y && py <= bottom();
    }
};

enum class SurfacePresentation : uint8_t {
    Hidden,
    DockedPane,
    OverlayDrawer,
    SideSheet,
    BottomSheet,
    FloatingPill,
    ModalDialog,
};

struct ListLayoutInput {
    DisplayMetrics             displayMetrics{};
    UiMetrics                  uiMetrics{};
    std::optional<LayoutClass> previousClass{};
    bool                       detailOpen{false};
    float                      hysteresisDp{20.0f};
};

struct ListLayoutSolution {
    LayoutClass         layoutClass{LayoutClass::Expanded};
    RectF               safeRect{};
    RectF               topBarRect{};
    RectF               gridRect{};
    RectF               detailRect{};
    SurfacePresentation detailPresentation{SurfacePresentation::Hidden};
    int                 gridColumns{3};
    float               cardGapPx{12.0f};
    float               horizontalMarginPx{16.0f};
    bool                compactTopBar{false};
    bool                fullBleed{false};
    bool                showExplicitCardOverflow{false};
};

struct EditorLayoutInput {
    DisplayMetrics             displayMetrics{};
    UiMetrics                  uiMetrics{};
    std::optional<LayoutClass> previousClass{};
    bool                       inspectorOpen{true};
    bool                       multiTrackOpen{false};
    bool                       jogWheelOpen{false};
    bool                       focusCleanMode{false};
    bool                       modalOpen{false};
    bool                       tickInputOpen{false};
    float                      inspectorWidthRatio{0.215f};
    float                      timelineHeightRatio{0.281f};
    float                      targetAspectRatio{16.0f / 9.0f};
    float                      hysteresisDp{20.0f};
};

struct EditorLayoutSolution {
    LayoutClass         layoutClass{LayoutClass::Expanded};
    RectF               safeRect{};
    RectF               topChromeRect{};
    RectF               viewportRect{};
    RectF               transportBarRect{};
    RectF               framing16x9Rect{};
    RectF               inspectorRailRect{};
    RectF               inspectorRect{};
    RectF               timelineRect{};
    RectF               contextStripRect{};
    RectF               statusBarRect{};
    RectF               jogWheelRect{};
    RectF               nativeTopExclusionRect{};
    SurfacePresentation inspectorPresentation{SurfacePresentation::Hidden};
    SurfacePresentation timelinePresentation{SurfacePresentation::Hidden};
    bool                showMenuBar{true};
    bool                showStatusBar{false};
    bool                showInspectorRail{false};
    bool                showOverviewMinimap{true};
    bool                useFixedCenterPlayhead{false};
    bool                showVirtualCameraRig{false};
    bool                hideNativeMovementControls{false};
    int                 timelineTrackLimit{0};
};

[[nodiscard]] LayoutClass resolveLayoutClassWithHysteresis(
    DisplayMetrics const&      dm,
    std::optional<LayoutClass> previous,
    float                      hysteresisDp = 20.0f
) noexcept;

[[nodiscard]] RectF computeSafeRect(DisplayMetrics const& dm) noexcept;

[[nodiscard]] RectF computeCenteredAspectRect(RectF bounds, float aspectRatio) noexcept;

[[nodiscard]] ListLayoutSolution solveListLayout(ListLayoutInput const& input) noexcept;

[[nodiscard]] EditorLayoutSolution solveEditorLayout(EditorLayoutInput const& input) noexcept;

} // namespace playback::core::ui
