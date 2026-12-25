#pragma once

#include <cstdint>

namespace playback::core::replay {

inline constexpr int64_t kPendingReloadPopCooldownMs = 200;
inline constexpr int64_t kPendingReloadTimeoutMs     = 10000;

enum class PendingReloadAction { Wait, PopToStartMenu, StartReplay, AbortTimeout };

struct PendingReloadInputs {
    bool    showingBlockingScreen{false};
    bool    onStartMenu{false};
    bool    startMenuOnStack{false};
    int     scheduledPopCount{0};
    bool    screenModelReady{false};
    bool    popRateLimited{false};
    int64_t elapsedMs{0};
    int64_t timeoutMs{kPendingReloadTimeoutMs};
};

[[nodiscard]] constexpr PendingReloadAction evaluatePendingReload(PendingReloadInputs const& in) noexcept {
    if (in.showingBlockingScreen) {
        return PendingReloadAction::Wait;
    }
    if (in.elapsedMs >= in.timeoutMs) {
        return PendingReloadAction::AbortTimeout;
    }
    if (in.onStartMenu) {
        return (in.scheduledPopCount == 0 && in.screenModelReady) ? PendingReloadAction::StartReplay
                                                                  : PendingReloadAction::Wait;
    }
    if (in.startMenuOnStack && in.scheduledPopCount == 0 && !in.popRateLimited) {
        return PendingReloadAction::PopToStartMenu;
    }
    return PendingReloadAction::Wait;
}

} // namespace playback::core::replay
