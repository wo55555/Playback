#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace playback::core::replay {

inline constexpr int64_t kPendingReloadPopCooldownMs = 500;
inline constexpr int64_t kPendingReloadTimeoutMs     = 10000;
inline constexpr int64_t kReturnToStartPopCooldownMs = kPendingReloadPopCooldownMs;
inline constexpr int64_t kReturnToStartTimeoutMs     = 15000;
inline constexpr int64_t kReturnToStartMaxArmedMs    = 60000;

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

enum class ReturnToStartAction : std::uint8_t { Wait, PopToStartMenu, Finish };

struct ReturnToStartInputs {
    PendingReloadInputs         menu{};
    bool                        armed{};
    bool                        outsideWorld{};
    bool                        leaveDone{};
    bool                        loadingScreenVisible{};
    bool                        inNonReplayWorld{};
    bool                        canPopToStartMenu{};
    std::int64_t                elapsedMs{};
    std::optional<std::int64_t> sinceLastPopMs{};
};

[[nodiscard]] constexpr ReturnToStartAction evaluateReturnToStart(ReturnToStartInputs const& in) noexcept {
    if (!in.armed) return ReturnToStartAction::Wait;
    if (in.inNonReplayWorld || (in.outsideWorld && in.menu.onStartMenu) || in.elapsedMs >= kReturnToStartTimeoutMs) {
        return ReturnToStartAction::Finish;
    }
    if (in.outsideWorld && in.leaveDone && !in.loadingScreenVisible && !in.menu.onStartMenu && in.canPopToStartMenu
        && in.menu.scheduledPopCount == 0
        && (!in.sinceLastPopMs.has_value() || *in.sinceLastPopMs >= kReturnToStartPopCooldownMs)) {
        return ReturnToStartAction::PopToStartMenu;
    }
    return ReturnToStartAction::Wait;
}

[[nodiscard]] constexpr bool isReturnToStartPoppableScreen(std::string_view screenName) noexcept {
    return screenName == "play_screen" || screenName.starts_with("ui://");
}

[[nodiscard]] inline bool inferClientStartMenuOnStack(
    bool onStart, bool inWorld, bool leaveDone, bool loading, std::string_view screenName
) noexcept {
    return onStart || (!inWorld && leaveDone && !loading && isReturnToStartPoppableScreen(screenName));
}

} // namespace playback::core::replay
