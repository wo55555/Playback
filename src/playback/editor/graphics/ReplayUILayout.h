#pragma once

#include "playback/core/ui/DisplayMetrics.h"
#include "playback/core/ui/GestureRecognizer.h"
#include "playback/core/ui/UiMetrics.h"

#include <algorithm>

namespace playback::editor::ui {

// Base rasterisation size; ImGui re-rasterises on style.FontScaleMain changes, so scaling stays sharp.
inline constexpr float kBaseFontSize = 14.0f;

[[nodiscard]] constexpr float uiScaleTierFactor(core::ui::UiScaleTier tier) {
    switch (tier) {
    case core::ui::UiScaleTier::Medium:
        return 1.25f;
    case core::ui::UiScaleTier::Large:
        return 1.5f;
    case core::ui::UiScaleTier::Huge:
        return 1.75f;
    default:
        return 1.0f;
    }
}

// Large (150%) covers 1080p/1200p; Medium (125%) covers <=720p; Huge (175%) covers >=1440p (1440p/1600p/2160p).
[[nodiscard]] constexpr core::ui::UiScaleTier resolveAutoTier(float displayHeight) noexcept {
    if (displayHeight <= 0.0f) return core::ui::UiScaleTier::Large;
    if (displayHeight < 900.0f) return core::ui::UiScaleTier::Medium;
    if (displayHeight < 1300.0f) return core::ui::UiScaleTier::Large;
    return core::ui::UiScaleTier::Huge;
}

[[nodiscard]] constexpr float calculateReplayUIScale(core::ui::UiScaleTier tier, float displayHeight) {
    return uiScaleTierFactor(tier == core::ui::UiScaleTier::Auto ? resolveAutoTier(displayHeight) : tier);
}

[[nodiscard]] constexpr float densityUiScaleTierFactor(core::ui::UiScaleTier tier) noexcept {
    switch (tier) {
    case core::ui::UiScaleTier::Small:
        return 0.85f;
    case core::ui::UiScaleTier::Large:
        return 1.15f;
    case core::ui::UiScaleTier::Huge:
        return 1.30f;
    case core::ui::UiScaleTier::Medium:
    case core::ui::UiScaleTier::Auto:
    default:
        return 1.0f;
    }
}

[[nodiscard]] constexpr float resolveDisplayDpiScale(float nativeDensity, float width, float height) noexcept {
    float const rawDpiScale =
        (nativeDensity > 0.0f) ? nativeDensity : std::clamp(std::min(width / 800.0f, height / 380.0f), 1.0f, 3.5f);
    return std::clamp(rawDpiScale, 1.0f, 4.5f);
}

[[nodiscard]] constexpr float calculateDensityUiScale(core::ui::UiScaleTier tier, float dpiScale) noexcept {
    float const clampedDpi = std::clamp(dpiScale, 1.0f, 4.5f);
    return std::clamp(clampedDpi * densityUiScaleTierFactor(tier), 0.85f, 5.5f);
}

[[nodiscard]] constexpr float
resolveAndroidBaseUiScale(float nativeDensity, float gameGuiScale, float width, float height) noexcept {
    return gameGuiScale > 0.0f ? std::clamp(gameGuiScale * 0.58f, 1.0f, 4.5f)
                               : resolveDisplayDpiScale(nativeDensity, width, height);
}

[[nodiscard]] constexpr float resolveCompactShellScale(float uiScale, float safeW, float safeH) noexcept {
    float const desired = uiScale > 0.5f ? uiScale / 1.45f : safeW / 1280.0f;
    float const maxFit  = std::max(0.72f, std::min({2.80f, safeW / 680.0f, safeH / 410.0f}));
    return std::clamp(desired, 0.72f, maxFit);
}

// Auto resolves to its concrete tier first, so stepping from Auto moves relative to what is on screen.
[[nodiscard]] constexpr core::ui::UiScaleTier steppedUiScaleTier(
    core::ui::UiScaleTier tier,
    int                   delta,
    float                 displayHeight
) {
    auto const concrete = tier == core::ui::UiScaleTier::Auto ? resolveAutoTier(displayHeight) : tier;
    int const  stepped  = std::clamp(
        static_cast<int>(concrete) + delta,
        static_cast<int>(core::ui::UiScaleTier::Small),
        static_cast<int>(core::ui::UiScaleTier::Huge)
    );
    return static_cast<core::ui::UiScaleTier>(stepped);
}

// Set by the editor from persisted preferences; read by whichever backend drives the frame.
[[nodiscard]] core::ui::UiScaleTier currentUiScaleTier() noexcept;
void                                setCurrentUiScaleTier(core::ui::UiScaleTier tier) noexcept;

[[nodiscard]] core::ui::LayoutPreference currentLayoutPreference() noexcept;
void                                     setCurrentLayoutPreference(core::ui::LayoutPreference pref) noexcept;

[[nodiscard]] core::ui::DisplayMetrics currentDisplayMetrics() noexcept;
void                                   setCurrentDisplayMetrics(core::ui::DisplayMetrics const& metrics) noexcept;

[[nodiscard]] core::ui::UiMetrics currentUiMetrics() noexcept;
void                              setCurrentUiMetrics(core::ui::UiMetrics const& uiMetrics) noexcept;

[[nodiscard]] core::ui::GestureOutput currentGestureOutput() noexcept;
void                                  setCurrentGestureOutput(core::ui::GestureOutput const& gesture) noexcept;

} // namespace playback::editor::ui
