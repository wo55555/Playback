#pragma once

#include "playback/ports/PlatformHost.h"

#include <cstdint>
#include <optional>
#include <string_view>

namespace playback::core::ui {

struct SafeAreaInsets {
    float left{0.0f};
    float top{0.0f};
    float right{0.0f};
    float bottom{0.0f};
};

enum class LayoutProfile : uint8_t { Desktop, CompactTouch };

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

[[nodiscard]] constexpr std::string_view inputModeName(ports::InputMode mode) noexcept {
    switch (mode) {
    case ports::InputMode::Touch:
        return "touch";
    case ports::InputMode::Gamepad:
        return "gamepad";
    case ports::InputMode::MouseKeyboard:
    default:
        return "mouse_keyboard";
    }
}

[[nodiscard]] constexpr std::optional<ports::InputMode> inputModeFromName(std::string_view name) noexcept {
    if (name == "mouse_keyboard") {
        return ports::InputMode::MouseKeyboard;
    }
    if (name == "touch") {
        return ports::InputMode::Touch;
    }
    if (name == "gamepad") {
        return ports::InputMode::Gamepad;
    }
    return std::nullopt;
}

struct DisplayMetrics {
    float                    framebufferWidth{1920.0f};
    float                    framebufferHeight{1080.0f};
    float                    dpiScale{1.0f};
    float                    userScale{1.0f};
    SafeAreaInsets           safeArea{};
    ports::InputMode         activeInput{ports::InputMode::MouseKeyboard};
    ports::InputCapabilities inputCapabilities{};
    bool                     hasInputCapabilities{false};
    LayoutPreference         preference{LayoutPreference::Auto};

    constexpr void setInputCapabilities(ports::InputCapabilities caps) noexcept {
        inputCapabilities    = caps;
        hasInputCapabilities = true;
        activeInput = (caps.primaryPointer == ports::PrimaryPointer::Mouse) ? ports::InputMode::MouseKeyboard
                                                                            : ports::InputMode::Touch;
    }

    [[nodiscard]] constexpr ports::InputCapabilities effectiveInputCapabilities() const noexcept {
        if (hasInputCapabilities) {
            return inputCapabilities;
        }
        switch (activeInput) {
        case ports::InputMode::Touch:
            return {ports::PrimaryPointer::Touch, false, false};
        case ports::InputMode::Gamepad:
            return {ports::PrimaryPointer::Touch, false, true};
        case ports::InputMode::MouseKeyboard:
        default:
            return {ports::PrimaryPointer::Mouse, true, false};
        }
    }

    [[nodiscard]] constexpr float effectiveDpi() const noexcept {
        return dpiScale > 0.25f ? dpiScale : 1.0f;
    }

    [[nodiscard]] constexpr float logicalWidthDp() const noexcept {
        return framebufferWidth / effectiveDpi();
    }

    [[nodiscard]] constexpr float logicalHeightDp() const noexcept {
        return framebufferHeight / effectiveDpi();
    }

    [[nodiscard]] constexpr LayoutProfile resolveProfile() const noexcept {
        if (preference == LayoutPreference::ForceDesktop) {
            return LayoutProfile::Desktop;
        }
        if (preference == LayoutPreference::ForceCompactTouch) {
            return LayoutProfile::CompactTouch;
        }
        auto const caps = effectiveInputCapabilities();
        return (caps.primaryPointer == ports::PrimaryPointer::Mouse && logicalWidthDp() >= 900.0f)
                 ? LayoutProfile::Desktop
                 : LayoutProfile::CompactTouch;
    }
};

} // namespace playback::core::ui
