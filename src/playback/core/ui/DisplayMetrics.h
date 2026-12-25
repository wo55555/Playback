#pragma once

#include "playback/core/ui/HostTypes.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>

namespace playback::core::ui {

struct SafeAreaInsets {
    float left{0.0f};
    float top{0.0f};
    float right{0.0f};
    float bottom{0.0f};
};

enum class WidthSizeClass : uint8_t { Compact, Medium, Expanded, Large, ExtraLarge };
enum class HeightSizeClass : uint8_t { Compact, Medium, Expanded };

[[nodiscard]] constexpr WidthSizeClass classifyWidthDp(float w) noexcept {
    if (w < 600.0f) {
        return WidthSizeClass::Compact;
    }
    if (w < 840.0f) {
        return WidthSizeClass::Medium;
    }
    if (w < 1200.0f) {
        return WidthSizeClass::Expanded;
    }
    if (w < 1600.0f) {
        return WidthSizeClass::Large;
    }
    return WidthSizeClass::ExtraLarge;
}

[[nodiscard]] constexpr HeightSizeClass classifyHeightDp(float h) noexcept {
    if (h < 480.0f) {
        return HeightSizeClass::Compact;
    }
    if (h < 900.0f) {
        return HeightSizeClass::Medium;
    }
    return HeightSizeClass::Expanded;
}

enum class LayoutProfile : uint8_t { Desktop, CompactTouch };

enum class LayoutClass : uint8_t { Compact, Medium, Expanded, Large, ExtraLarge };

[[nodiscard]] constexpr std::string_view layoutClassName(LayoutClass layoutClass) noexcept {
    switch (layoutClass) {
    case LayoutClass::Compact:
        return "compact";
    case LayoutClass::Medium:
        return "medium";
    case LayoutClass::Large:
        return "large";
    case LayoutClass::ExtraLarge:
        return "extra_large";
    case LayoutClass::Expanded:
    default:
        return "expanded";
    }
}

enum class LayoutPreference : uint8_t { Auto, ForceDesktop, ForceCompactTouch };

[[nodiscard]] constexpr std::string_view layoutPreferenceName(LayoutPreference pref) noexcept {
    switch (pref) {
    case LayoutPreference::ForceDesktop:
        return "desktop";
    case LayoutPreference::ForceCompactTouch:
        return "compact_touch";
    case LayoutPreference::Auto:
    default:
        return "auto";
    }
}

[[nodiscard]] constexpr LayoutPreference layoutPreferenceFromName(std::string_view name) noexcept {
    if (name == "desktop") {
        return LayoutPreference::ForceDesktop;
    }
    if (name == "compact_touch") {
        return LayoutPreference::ForceCompactTouch;
    }
    return LayoutPreference::Auto;
}

enum class UiScaleTier : uint8_t { Auto = 0, Small, Medium, Large, Huge };

inline constexpr float kMinUiScaleFactor  = 0.75f;
inline constexpr float kMaxUiScaleFactor  = 2.50f;
inline constexpr float kUiScaleStepFine   = 0.05f;
inline constexpr float kUiScaleStepCoarse = 0.10f;

[[nodiscard]] constexpr bool hasCustomUiScaleFactor(float factor) noexcept {
    return factor > 0.0f && factor < std::numeric_limits<float>::infinity();
}

[[nodiscard]] constexpr float clampUiScaleFactor(float factor) noexcept {
    return std::clamp(factor, kMinUiScaleFactor, kMaxUiScaleFactor);
}

[[nodiscard]] constexpr float normalizeCustomUiScaleFactor(float factor) noexcept {
    return hasCustomUiScaleFactor(factor) ? clampUiScaleFactor(factor) : 0.0f;
}

[[nodiscard]] constexpr std::string_view uiScaleTierName(UiScaleTier tier) {
    switch (tier) {
    case UiScaleTier::Small:
        return "small";
    case UiScaleTier::Medium:
        return "medium";
    case UiScaleTier::Large:
        return "large";
    case UiScaleTier::Huge:
        return "huge";
    case UiScaleTier::Auto:
    default:
        return "auto";
    }
}

[[nodiscard]] constexpr UiScaleTier uiScaleTierFromName(std::string_view name) {
    if (name == "small") return UiScaleTier::Small;
    if (name == "medium") return UiScaleTier::Medium;
    if (name == "large") return UiScaleTier::Large;
    if (name == "huge") return UiScaleTier::Huge;
    return UiScaleTier::Auto;
}

[[nodiscard]] constexpr std::string_view inputModeName(InputMode mode) noexcept {
    switch (mode) {
    case InputMode::Touch:
        return "touch";
    case InputMode::Gamepad:
        return "gamepad";
    case InputMode::MouseKeyboard:
    default:
        return "mouse_keyboard";
    }
}

[[nodiscard]] constexpr std::optional<InputMode> inputModeFromName(std::string_view name) noexcept {
    if (name == "mouse_keyboard") {
        return InputMode::MouseKeyboard;
    }
    if (name == "touch") {
        return InputMode::Touch;
    }
    if (name == "gamepad") {
        return InputMode::Gamepad;
    }
    return std::nullopt;
}

struct DisplayMetrics {
    float             framebufferWidth{1920.0f};
    float             framebufferHeight{1080.0f};
    float             dpiScale{1.0f};
    float             userScale{1.0f};
    float             fontScale{1.0f};
    SafeAreaInsets    safeArea{};
    InputMode         activeInput{InputMode::MouseKeyboard};
    InputCapabilities inputCapabilities{};
    bool              hasInputCapabilities{false};
    LayoutPreference  preference{LayoutPreference::Auto};

    constexpr void setInputCapabilities(InputCapabilities caps) noexcept {
        inputCapabilities    = caps;
        hasInputCapabilities = true;
        activeInput = (caps.primaryPointer == PrimaryPointer::Mouse) ? InputMode::MouseKeyboard : InputMode::Touch;
    }

    [[nodiscard]] constexpr InputCapabilities effectiveInputCapabilities() const noexcept {
        if (hasInputCapabilities) {
            return inputCapabilities;
        }
        switch (activeInput) {
        case InputMode::Touch:
            return {PrimaryPointer::Touch, false, false};
        case InputMode::Gamepad:
            return {PrimaryPointer::Touch, false, true};
        case InputMode::MouseKeyboard:
        default:
            return {PrimaryPointer::Mouse, true, false};
        }
    }

    [[nodiscard]] constexpr float effectiveDpi() const noexcept { return dpiScale > 0.25f ? dpiScale : 1.0f; }

    [[nodiscard]] constexpr float effectiveFontScale() const noexcept {
        return (fontScale >= 0.5f && fontScale <= 2.5f) ? std::clamp(fontScale, 0.85f, 1.5f) : 1.0f;
    }

    [[nodiscard]] constexpr float logicalWidthDp() const noexcept { return framebufferWidth / effectiveDpi(); }

    [[nodiscard]] constexpr float logicalHeightDp() const noexcept { return framebufferHeight / effectiveDpi(); }

    [[nodiscard]] constexpr WidthSizeClass widthSizeClass() const noexcept { return classifyWidthDp(logicalWidthDp()); }

    [[nodiscard]] constexpr HeightSizeClass heightSizeClass() const noexcept {
        return classifyHeightDp(logicalHeightDp());
    }

    [[nodiscard]] constexpr LayoutClass resolveLayoutClass() const noexcept {
        if (preference == LayoutPreference::ForceCompactTouch) {
            return LayoutClass::Compact;
        }
        float const w = logicalWidthDp();
        float const h = logicalHeightDp();
        if (preference == LayoutPreference::ForceDesktop) {
            if (w >= 1600.0f) {
                return LayoutClass::ExtraLarge;
            }
            if (w >= 1200.0f) {
                return LayoutClass::Large;
            }
            return LayoutClass::Expanded;
        }
        if (h < 480.0f || w < 600.0f) {
            return LayoutClass::Compact;
        }
        if (w < 840.0f) {
            return LayoutClass::Medium;
        }
        if (w < 1200.0f) {
            return LayoutClass::Expanded;
        }
        if (w < 1600.0f) {
            return LayoutClass::Large;
        }
        return LayoutClass::ExtraLarge;
    }

    [[nodiscard]] constexpr LayoutProfile resolveProfile() const noexcept {
        return (resolveLayoutClass() == LayoutClass::Compact) ? LayoutProfile::CompactTouch : LayoutProfile::Desktop;
    }
};

} // namespace playback::core::ui
