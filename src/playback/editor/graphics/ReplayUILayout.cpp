#include "playback/editor/graphics/ReplayUILayout.h"

#include <atomic>
#include <mutex>

namespace playback::editor::ui {

namespace {

// Read on the render thread, written from the UI thread when the preference changes.
std::atomic<core::ui::UiScaleTier>      gUiScaleTier{core::ui::UiScaleTier::Auto};
std::atomic<float>                      gCustomUiScaleFactor{0.0f};
std::atomic<core::ui::LayoutPreference> gLayoutPreference{core::ui::LayoutPreference::Auto};

std::mutex               gFrameUiStateMutex;
core::ui::DisplayMetrics gDisplayMetrics{};
core::ui::UiMetrics      gUiMetrics{};
core::ui::GestureOutput  gGestureOutput{};

} // namespace

core::ui::UiScaleTier currentUiScaleTier() noexcept { return gUiScaleTier.load(std::memory_order_acquire); }

void setCurrentUiScaleTier(core::ui::UiScaleTier tier) noexcept {
    gUiScaleTier.store(tier, std::memory_order_release);
}

float currentCustomUiScaleFactor() noexcept { return gCustomUiScaleFactor.load(std::memory_order_acquire); }

void setCurrentCustomUiScaleFactor(float factor) noexcept {
    gCustomUiScaleFactor.store(core::ui::normalizeCustomUiScaleFactor(factor), std::memory_order_release);
}

core::ui::LayoutPreference currentLayoutPreference() noexcept {
    return gLayoutPreference.load(std::memory_order_acquire);
}

void setCurrentLayoutPreference(core::ui::LayoutPreference pref) noexcept {
    gLayoutPreference.store(pref, std::memory_order_release);
}

core::ui::DisplayMetrics currentDisplayMetrics() noexcept {
    std::scoped_lock lock(gFrameUiStateMutex);
    return gDisplayMetrics;
}

void setCurrentDisplayMetrics(core::ui::DisplayMetrics const& metrics) noexcept {
    std::scoped_lock lock(gFrameUiStateMutex);
    gDisplayMetrics = metrics;
}

core::ui::UiMetrics currentUiMetrics() noexcept {
    std::scoped_lock lock(gFrameUiStateMutex);
    return gUiMetrics;
}

void setCurrentUiMetrics(core::ui::UiMetrics const& uiMetrics) noexcept {
    std::scoped_lock lock(gFrameUiStateMutex);
    gUiMetrics = uiMetrics;
}

core::ui::GestureOutput currentGestureOutput() noexcept {
    std::scoped_lock lock(gFrameUiStateMutex);
    return gGestureOutput;
}

void setCurrentGestureOutput(core::ui::GestureOutput const& gesture) noexcept {
    std::scoped_lock lock(gFrameUiStateMutex);
    gGestureOutput = gesture;
}

} // namespace playback::editor::ui
