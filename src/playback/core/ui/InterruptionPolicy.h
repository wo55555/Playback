#pragma once

#include <atomic>
#include <string_view>

namespace playback::core::ui {

struct InterruptionContext {
    bool exportActive{};
    bool uiVisible{};
    bool gameInputCaptured{};
};

class InterruptionPolicy {
public:
    [[nodiscard]] bool shouldSuppressIdleRoute(InterruptionContext const& ctx) const noexcept {
        return ctx.exportActive || (ctx.uiVisible && !ctx.gameInputCaptured);
    }

    [[nodiscard]] bool shouldSuppressPauseMenu(InterruptionContext const& ctx) noexcept {
        if (ctx.exportActive) {
            clearAllowNextPauseMenu();
            return true;
        }
        if (mAllowNextPauseMenu.exchange(false, std::memory_order_acq_rel)) return false;
        return ctx.uiVisible && !ctx.gameInputCaptured;
    }

    [[nodiscard]] static constexpr bool shouldForceFocused(bool exportActive) noexcept { return exportActive; }

    void allowNextPauseMenu(bool exportActive) noexcept {
        if (exportActive) {
            clearAllowNextPauseMenu();
            return;
        }
        mAllowNextPauseMenu.store(true, std::memory_order_release);
    }

    void clearAllowFlagOnly() noexcept {
        mAllowNextPauseMenu.store(false, std::memory_order_release);
    }

    void clearAllowNextPauseMenu() noexcept {
        mPendingNativePauseMenu.store(false, std::memory_order_release);
        mAllowNextPauseMenu.store(false, std::memory_order_release);
    }

    void requestNativePauseMenuOpen(bool exportActive) noexcept {
        if (exportActive) {
            clearAllowNextPauseMenu();
            return;
        }
        mPendingNativePauseMenu.store(true, std::memory_order_release);
    }

    [[nodiscard]] bool takePendingNativePauseMenu(bool exportActive) noexcept {
        if (exportActive) {
            clearAllowNextPauseMenu();
            return false;
        }
        return mPendingNativePauseMenu.exchange(false, std::memory_order_acq_rel);
    }

    [[nodiscard]] static constexpr bool shouldOpenPendingPause(
        bool             exportActive,
        bool             loadingScreen,
        bool             hasLevel,
        bool             worldActive,
        std::string_view topScreen
    ) noexcept {
        return !exportActive && !loadingScreen && hasLevel && worldActive && topScreen != "pause_screen";
    }

private:
    std::atomic_bool mAllowNextPauseMenu{false};
    std::atomic_bool mPendingNativePauseMenu{false};
};

} // namespace playback::core::ui
