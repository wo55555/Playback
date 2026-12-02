#include "GuiScaleHooks.h"

#include "playback/game/variants/screen/ScreenHooksVariant.h"

#include <atomic>
#include <chrono>
#include <cstdint>

namespace playback::exporting {

namespace {

std::atomic_bool    gHookInstalled{false};
std::atomic<float>  gForcedGuiScale{0.0f};
std::atomic_int64_t gForcedGuiScaleExpiryMs{0};

constexpr int64_t ForcedGuiScaleLifetimeMs = 2000;

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

float consumeForcedGuiScale() {
    float const forced = gForcedGuiScale.exchange(0.0f);
    if (forced > 0.0f && nowMs() <= gForcedGuiScaleExpiryMs.load(std::memory_order_relaxed)) return forced;
    return 0.0f;
}

bool installHook() {
    game::variants::setConsumeForcedGuiScaleCallback(&consumeForcedGuiScale);
    if (!game::variants::installGuiScaleHook()) {
        game::variants::setConsumeForcedGuiScaleCallback(nullptr);
        return false;
    }
    gHookInstalled.store(true, std::memory_order_release);
    return true;
}

bool removeHook() {
    if (!game::variants::uninstallGuiScaleHook()) return false;
    game::variants::setConsumeForcedGuiScaleCallback(nullptr);
    clearForcedGuiScale();
    gHookInstalled.store(false, std::memory_order_release);
    return true;
}

} // namespace

bool hookGuiScale(bool enable) {
    if (!game::variants::supportsGuiScaleHook()) return true;
    if (enable == gHookInstalled.load(std::memory_order_acquire)) return true;
    if (enable) return installHook();
    return removeHook();
}

void forceGuiScale(float scale) {
    if (!game::variants::supportsGuiScaleHook()) return;
    if (!(scale > 0.0f)) {
        clearForcedGuiScale();
        return;
    }
    gForcedGuiScaleExpiryMs.store(nowMs() + ForcedGuiScaleLifetimeMs, std::memory_order_relaxed);
    gForcedGuiScale.store(scale, std::memory_order_release);
}

void clearForcedGuiScale() {
    if (!game::variants::supportsGuiScaleHook()) return;
    gForcedGuiScale.store(0.0f, std::memory_order_release);
    gForcedGuiScaleExpiryMs.store(0, std::memory_order_relaxed);
}

} // namespace playback::exporting
