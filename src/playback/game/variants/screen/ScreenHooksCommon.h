#pragma once

// Internal implementation header — include only from a single ScreenHooks*.cpp variant TU.

#include "playback/game/variants/screen/ScreenHooksVariant.h"

#include <atomic>

namespace playback::game::variants {

namespace detail {

inline std::atomic<StartMenuEventsCallback>         gStartMenuEventsCallback{nullptr};
inline std::atomic<PauseRegisterEventsCallback>     gPauseRegisterEventsCallback{nullptr};
inline std::atomic<HudRegisterEventsCallback>       gHudRegisterEventsCallback{nullptr};
inline std::atomic<ShouldSuppressPauseMenuCallback> gShouldSuppressPauseMenuCallback{nullptr};
inline std::atomic<ConsumeForcedGuiScaleCallback>   gConsumeForcedGuiScaleCallback{nullptr};
inline std::atomic<ShouldKeepContainerOpenCallback> gShouldKeepContainerOpenCallback{nullptr};

inline void dispatchStartMenuEvents(StartMenuScreenController& controller) {
    if (auto const cb = gStartMenuEventsCallback.load(std::memory_order_acquire)) {
        cb(controller);
    }
}

inline void dispatchPauseRegisterEvents(PauseScreenController& controller) {
    if (auto const cb = gPauseRegisterEventsCallback.load(std::memory_order_acquire)) {
        cb(controller);
    }
}

inline void dispatchHudRegisterEvents(HudScreenController& controller) {
    if (auto const cb = gHudRegisterEventsCallback.load(std::memory_order_acquire)) {
        cb(controller);
    }
}

[[nodiscard]] inline bool shouldSuppressPauseMenu() {
    auto const cb = gShouldSuppressPauseMenuCallback.load(std::memory_order_acquire);
    return cb != nullptr && cb();
}

[[nodiscard]] inline float consumeForcedGuiScale() {
    auto const cb = gConsumeForcedGuiScaleCallback.load(std::memory_order_acquire);
    return cb != nullptr ? cb() : 0.0f;
}

[[nodiscard]] inline bool shouldKeepContainerOpen() {
    auto const cb = gShouldKeepContainerOpenCallback.load(std::memory_order_acquire);
    return cb != nullptr && cb();
}

} // namespace detail

void setStartMenuEventsCallback(StartMenuEventsCallback callback) noexcept {
    detail::gStartMenuEventsCallback.store(callback, std::memory_order_release);
}

void setPauseRegisterEventsCallback(PauseRegisterEventsCallback callback) noexcept {
    detail::gPauseRegisterEventsCallback.store(callback, std::memory_order_release);
}

void setHudRegisterEventsCallback(HudRegisterEventsCallback callback) noexcept {
    detail::gHudRegisterEventsCallback.store(callback, std::memory_order_release);
}

void setShouldSuppressPauseMenuCallback(ShouldSuppressPauseMenuCallback callback) noexcept {
    detail::gShouldSuppressPauseMenuCallback.store(callback, std::memory_order_release);
}

void setConsumeForcedGuiScaleCallback(ConsumeForcedGuiScaleCallback callback) noexcept {
    detail::gConsumeForcedGuiScaleCallback.store(callback, std::memory_order_release);
}

void setShouldKeepContainerOpenCallback(ShouldKeepContainerOpenCallback callback) noexcept {
    detail::gShouldKeepContainerOpenCallback.store(callback, std::memory_order_release);
}

} // namespace playback::game::variants
