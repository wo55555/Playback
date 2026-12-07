#pragma once

#include "playback/core/ui/DisplayMetrics.h"

#include <cstdint>

namespace playback::core::ui {

enum class Density : uint8_t { Compact, Comfortable, Touch };

struct UiMetrics {
    ports::InputMode      inputMode{ports::InputMode::MouseKeyboard};
    ports::PrimaryPointer primaryPointer{ports::PrimaryPointer::Mouse};
    bool                  hasKeyboard{true};
    bool                  hasGamepad{false};
    LayoutProfile         layoutProfile{LayoutProfile::Desktop};
    LayoutClass           layoutClass{LayoutClass::Expanded};
    Density               density{Density::Compact};
    bool                  showCustomCursor{true};
    bool                  enableHoverTooltips{true};
    bool                  autoSoftKeyboard{false};
    bool                  showVirtualJoystick{false};
    bool                  enableAntiDriftNumeric{false};
    float                 scale{1.0f};
    float                 dpiScale{1.0f};
    float                 fontScale{1.0f};
    float                 minHitSizePx{26.0f};
    float                 rowHeightPx{24.0f};
    float                 controlHeightPx{28.0f};
    float                 touchExtraPaddingPx{0.0f};
    float                 iconRailWidthPx{44.0f};
    float                 keyframeHitRadiusPx{7.0f};
    float                 clipEdgeHandlePx{6.0f};
    float                 entityPickSlackPx{6.0f};
    float                 drawerWidthRatio{0.26f};
    float                 detailRailRatio{0.30f};
    float                 detailDrawerRatio{0.46f};
    float                 sideSheetRatio{0.38f};
    float                 multiTrackSheetRatio{0.42f};
    float                 compactTimelineRatio{0.38f};

    [[nodiscard]] constexpr bool isTouch() const noexcept {
        return primaryPointer == ports::PrimaryPointer::Touch;
    }

    [[nodiscard]] constexpr bool isMouse() const noexcept {
        return primaryPointer == ports::PrimaryPointer::Mouse;
    }

    [[nodiscard]] constexpr bool isCompact() const noexcept {
        return layoutProfile == LayoutProfile::CompactTouch;
    }

    [[nodiscard]] constexpr float sp(float baseSp) const noexcept {
        return baseSp * scale * fontScale;
    }

    [[nodiscard]] constexpr float unit() const noexcept {
        return isTouch() ? dpiScale : scale;
    }
};

[[nodiscard]] constexpr UiMetrics buildUiMetrics(DisplayMetrics const& dm, float uiScale = 1.0f) noexcept {
    LayoutClass const   layoutClass = dm.resolveLayoutClass();
    LayoutProfile const profile     = dm.resolveProfile();
    auto const          caps        = dm.effectiveInputCapabilities();
    bool const          touch       = (caps.primaryPointer == ports::PrimaryPointer::Touch);
    bool const          mouse       = (caps.primaryPointer == ports::PrimaryPointer::Mouse);
    float const         dp          = dm.effectiveDpi();
    float const         scale       = (uiScale > 0.5f ? uiScale : 1.0f);

    UiMetrics metrics{};
    metrics.inputMode     = dm.activeInput;
    metrics.primaryPointer = caps.primaryPointer;
    metrics.hasKeyboard   = caps.hasKeyboard;
    metrics.hasGamepad    = caps.hasGamepad;
    metrics.layoutProfile = profile;
    metrics.layoutClass   = layoutClass;
    metrics.density       = touch
                              ? Density::Touch
                              : ((layoutClass == LayoutClass::Large || layoutClass == LayoutClass::ExtraLarge)
                                     ? Density::Comfortable
                                     : Density::Compact);
    metrics.showCustomCursor       = mouse;
    metrics.enableHoverTooltips    = mouse;
    metrics.autoSoftKeyboard       = touch && !caps.hasKeyboard;
    metrics.showVirtualJoystick    = metrics.isTouch() && !caps.hasGamepad && dm.activeInput != ports::InputMode::Gamepad;
    metrics.enableAntiDriftNumeric = touch;
    metrics.scale                  = scale;
    metrics.dpiScale               = dp;
    metrics.fontScale              = dm.effectiveFontScale();
    metrics.minHitSizePx           = touch ? (48.0f * dp) : (26.0f * scale);
    metrics.rowHeightPx            = touch ? (48.0f * dp) : (24.0f * scale);
    metrics.controlHeightPx        = touch ? (44.0f * dp) : (28.0f * scale);
    metrics.touchExtraPaddingPx    = touch ? (6.0f * dp) : 0.0f;
    metrics.iconRailWidthPx        = touch ? (56.0f * dp) : (44.0f * scale);
    metrics.keyframeHitRadiusPx    = touch ? (22.0f * dp) : (7.0f * scale);
    metrics.clipEdgeHandlePx       = touch ? (18.0f * dp) : (6.0f * scale);
    metrics.entityPickSlackPx      = touch ? (24.0f * dp) : (6.0f * scale);
    metrics.detailRailRatio        = 0.30f;
    metrics.detailDrawerRatio      = 0.46f;
    metrics.sideSheetRatio         = 0.38f;
    metrics.multiTrackSheetRatio   = 0.42f;

    switch (layoutClass) {
    case LayoutClass::Compact:
        metrics.drawerWidthRatio = 0.38f;
        break;
    case LayoutClass::Medium:
        metrics.drawerWidthRatio = 0.34f;
        break;
    case LayoutClass::Expanded:
    case LayoutClass::Large:
    case LayoutClass::ExtraLarge:
    default:
        metrics.drawerWidthRatio = 0.26f;
        break;
    }

    metrics.compactTimelineRatio = (dm.logicalHeightDp() >= 520.0f) ? 0.36f : 0.42f;
    return metrics;
}

} // namespace playback::core::ui
