#include "playback/editor/graphics/ReplayUILayout.h"

#include <atomic>
#include <mutex>

namespace playback::editor::ui {

namespace {

// Read on the render thread, written from the UI thread when the preference changes.
std::atomic<UiScaleTier>               gUiScaleTier{UiScaleTier::Auto};
std::atomic<core::ui::LayoutPreference> gLayoutPreference{core::ui::LayoutPreference::Auto};

std::mutex               gFrameUiStateMutex;
core::ui::DisplayMetrics gDisplayMetrics{};
core::ui::UiTokens       gUiTokens{};
core::ui::GestureOutput  gGestureOutput{};

} // namespace

UiScaleTier currentUiScaleTier() noexcept { return gUiScaleTier.load(std::memory_order_acquire); }

void setCurrentUiScaleTier(UiScaleTier tier) noexcept { gUiScaleTier.store(tier, std::memory_order_release); }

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

core::ui::UiTokens currentUiTokens() noexcept {
    std::scoped_lock lock(gFrameUiStateMutex);
    return gUiTokens;
}

void setCurrentUiTokens(core::ui::UiTokens const& tokens) noexcept {
    std::scoped_lock lock(gFrameUiStateMutex);
    gUiTokens = tokens;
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
