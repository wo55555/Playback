#pragma once

#include "playback/core/ui/DisplayMetrics.h"

namespace playback::core::ui {

struct UiTokens {
    ports::InputMode      inputMode{ports::InputMode::MouseKeyboard};
    ports::PrimaryPointer primaryPointer{ports::PrimaryPointer::Mouse};
    bool                  hasKeyboard{true};
    bool                  hasGamepad{false};
    LayoutProfile         layoutProfile{LayoutProfile::Desktop};
    bool                  showCustomCursor{true};
    bool                  enableHoverTooltips{true};
    bool                  autoSoftKeyboard{false};
    bool                  showVirtualJoystick{false};
    float                 scale{1.0f};
    float                 dpiScale{1.0f};
    float                 minHitSizePx{26.0f};
    float                 rowHeightPx{24.0f};
    float                 keyframeHitRadiusPx{7.0f};
    float                 clipEdgeHandlePx{6.0f};
    float                 entityPickSlackPx{6.0f};
    float                 drawerWidthRatio{0.21f};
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
};

[[nodiscard]] constexpr UiTokens buildUiTokens(DisplayMetrics const& dm, float uiScale = 1.0f) noexcept {
    LayoutProfile const profile = dm.resolveProfile();
    auto const          caps    = dm.effectiveInputCapabilities();
    bool const          touch   = (caps.primaryPointer == ports::PrimaryPointer::Touch);
    bool const          mouse   = (caps.primaryPointer == ports::PrimaryPointer::Mouse);
    float const         dp      = dm.effectiveDpi();
    float const         scale   = (uiScale > 0.5f ? uiScale : 1.0f);

    UiTokens tokens{};
    tokens.inputMode           = dm.activeInput;
    tokens.primaryPointer      = caps.primaryPointer;
    tokens.hasKeyboard         = caps.hasKeyboard;
    tokens.hasGamepad          = caps.hasGamepad;
    tokens.layoutProfile       = profile;
    tokens.showCustomCursor    = mouse;
    tokens.enableHoverTooltips = mouse;
    tokens.autoSoftKeyboard    = touch && !caps.hasKeyboard;
    tokens.showVirtualJoystick = false;
    tokens.scale               = scale;
    tokens.dpiScale            = dp;
    tokens.minHitSizePx        = touch ? (44.0f * dp) : (26.0f * scale);
    tokens.rowHeightPx         = touch ? (44.0f * dp) : (24.0f * scale);
    tokens.keyframeHitRadiusPx = touch ? (22.0f * dp) : (7.0f * scale);
    tokens.clipEdgeHandlePx    = touch ? (18.0f * dp) : (6.0f * scale);
    tokens.entityPickSlackPx   = touch ? (24.0f * dp) : (6.0f * scale);

    if (profile == LayoutProfile::Desktop) {
        tokens.drawerWidthRatio = 0.21f;
    } else if (dm.logicalWidthDp() >= 760.0f) {
        tokens.drawerWidthRatio = 0.36f;
    } else {
        tokens.drawerWidthRatio = 0.48f;
    }

    tokens.compactTimelineRatio = (dm.logicalHeightDp() >= 520.0f) ? 0.36f : 0.42f;
    return tokens;
}

} // namespace playback::core::ui
