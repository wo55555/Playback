#include "playback/platform/windows/hooks/IdleDetectionHooks.h"

#include "playback/core/ui/InterruptionPolicy.h"
#include "playback/editor/input/EditorInput.h"
#include "playback/exporting/ExportActivity.h"
#include "playback/platform/windows/game/AdaptiveHook.h"
#include "playback/platform/windows/game/Services.h"
#include "playback/profiles/ActiveProfile.h"

#include "ll/api/memory/Hook.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/game/IMinecraftGame.h"
#include "mc/client/game/MinecraftGame.h"
#if __has_include("mc/client/gui/SceneStackNavigation.h")
#include "mc/client/gui/SceneStackNavigation.h"
#endif
#include "mc/client/gui/oreui/Idle.h"
#include "mc/client/gui/oreui/routing/Router.h"
#include "mc/deps/application/AppPlatform.h"
#include "mc/deps/core/platform/AppFocusState.h"

#include <atomic>
#include <mutex>
#include <string>

namespace playback::exporting {

namespace {

std::atomic_bool           gIdleDetectionGuardInstalled{false};
core::ui::InterruptionPolicy gInterruptionPolicy;

core::ui::InterruptionContext currentInterruptionContext() noexcept {
    bool const exportActive = exporting::isExportActivityActive();
    if (exportActive) return {.exportActive = true};
    return {
        .exportActive      = false,
        .uiVisible         = editor::input::isUiVisible(),
        .gameInputCaptured = editor::input::isGameInputCaptured(),
    };
}

// Playback owns the cursor while its UI is up, so the game sees no input and interrupts itself.
bool shouldSuppressGameInterruptions() {
    return gInterruptionPolicy.shouldSuppressIdleRoute(currentInterruptionContext());
}

bool shouldSuppressGameInterruptionsForPauseMenu() {
    return gInterruptionPolicy.shouldSuppressPauseMenu(currentInterruptionContext());
}

template <typename T>
concept HasMinecraftGameOpenPauseMenu = requires(T& game) { game.$openPauseMenu(); };

template <typename T = ::MinecraftGame>
struct LegacyOpenPauseMenuHook
: game::MemberHookBase<LegacyOpenPauseMenuHook<T>, T, ll::memory::HookPriority::Highest, void()> {
    using Base = game::MemberHookBase<LegacyOpenPauseMenuHook<T>, T, ll::memory::HookPriority::Highest, void()>;

    static constexpr typename Base::OriginFn identifier() noexcept { return &T::$openPauseMenu; }

    void detour() {
        if (shouldSuppressGameInterruptionsForPauseMenu()) return;
        this->origin();
    }
};

#if __has_include("mc/client/gui/SceneStackNavigation.h")
template <typename T = ::IMinecraftGame>
struct ModernOpenPauseMenuHook
: game::StaticHookBase<ModernOpenPauseMenuHook<T>, ll::memory::HookPriority::Highest, void(T&)> {
    using Base = game::StaticHookBase<ModernOpenPauseMenuHook<T>, ll::memory::HookPriority::Highest, void(T&)>;

    static constexpr typename Base::OriginFn identifier() noexcept { return &::SceneStackNavigation::openPauseMenu; }

    static void detour(T& minecraftGame) {
        if (shouldSuppressGameInterruptionsForPauseMenu()) return;
        Base::origin(minecraftGame);
    }
};
#endif

template <typename T = ::MinecraftGame>
bool installOpenPauseMenuHook() {
    if constexpr (profiles::kActiveProfile.osName != "windows") {
        return false;
    } else if constexpr (HasMinecraftGameOpenPauseMenu<T>) {
        return LegacyOpenPauseMenuHook<T>::hook() == 0;
    } else {
#if __has_include("mc/client/gui/SceneStackNavigation.h")
        return ModernOpenPauseMenuHook<>::hook() == 0;
#else
        return false;
#endif
    }
}

template <typename T = ::MinecraftGame>
bool uninstallOpenPauseMenuHook() {
    if constexpr (profiles::kActiveProfile.osName != "windows") {
        return true;
    } else if constexpr (HasMinecraftGameOpenPauseMenu<T>) {
        return LegacyOpenPauseMenuHook<T>::unhook();
    } else {
#if __has_include("mc/client/gui/SceneStackNavigation.h")
        return ModernOpenPauseMenuHook<>::unhook();
#else
        return true;
#endif
    }
}

LL_TYPE_INSTANCE_HOOK(
    PlaybackFocusStateHook,
    ll::memory::HookPriority::Highest,
    AppPlatform,
    &AppPlatform::$getFocusState,
    AppFocusState
) {
    if (core::ui::InterruptionPolicy::shouldForceFocused(exporting::isExportActivityActive())) {
        return AppFocusState::Focused;
    }
    return origin();
}

// The idle screen is an HBUI route, not a native screen, so it has to be blocked at the router.
LL_TYPE_INSTANCE_HOOK(
    PlaybackIdleRouteHook,
    ll::memory::HookPriority::Highest,
    OreUI::Router,
    &OreUI::Router::_pushRoute,
    bool,
    std::string const&            route,
    OreUI::Router::RouterPushMode mode
) {
    if (shouldSuppressGameInterruptions() && route == OreUI::EntryPoints::Idle::ROUTE()) return false;
    return origin(route, mode);
}

} // namespace

bool hookIdleDetection(bool enable) {
    struct HookState {
        bool focusState{};
        bool pause{};
        bool idleRoute{};
    };
    static std::mutex stateMutex;
    static HookState  state;
    std::scoped_lock  lock(stateMutex);

    auto allInstalled  = [&] { return state.focusState && state.pause && state.idleRoute; };
    auto noneInstalled = [&] { return !state.focusState && !state.pause && !state.idleRoute; };
    auto installAll    = [&] {
        if (!state.focusState) state.focusState = PlaybackFocusStateHook::hook() == 0;
        if (!state.focusState) return false;
        if (!state.pause) state.pause = installOpenPauseMenuHook();
        if (!state.pause) return false;
        if (!state.idleRoute) state.idleRoute = PlaybackIdleRouteHook::hook() == 0;
        return state.idleRoute;
    };
    auto removeAll = [&] {
        if (state.idleRoute && PlaybackIdleRouteHook::unhook()) state.idleRoute = false;
        if (state.pause && uninstallOpenPauseMenuHook()) state.pause = false;
        if (state.focusState && PlaybackFocusStateHook::unhook()) state.focusState = false;
        return noneInstalled();
    };

    if (enable) {
        if (allInstalled()) {
            gIdleDetectionGuardInstalled.store(true, std::memory_order_release);
            return true;
        }
        if (installAll()) {
            gIdleDetectionGuardInstalled.store(true, std::memory_order_release);
            return true;
        }
        (void)removeAll();
        gIdleDetectionGuardInstalled.store(false, std::memory_order_release);
        return false;
    }

    if (noneInstalled()) {
        gIdleDetectionGuardInstalled.store(false, std::memory_order_release);
        return true;
    }
    if (removeAll()) {
        gIdleDetectionGuardInstalled.store(false, std::memory_order_release);
        return true;
    }

    bool const restored = installAll();
    gIdleDetectionGuardInstalled.store(restored, std::memory_order_release);
    return false;
}

template <typename McGame = ::MinecraftGame, typename GameT = ::IMinecraftGame>
void invokeOpenPauseMenu(GameT& mcGame) {
    if constexpr (HasMinecraftGameOpenPauseMenu<McGame>) {
        mcGame.openPauseMenu();
    } else {
#if __has_include("mc/client/gui/SceneStackNavigation.h")
        ::SceneStackNavigation::openPauseMenu(mcGame);
#endif
    }
}

void allowNextPauseMenu() noexcept { gInterruptionPolicy.allowNextPauseMenu(exporting::isExportActivityActive()); }

void clearAllowNextPauseMenu() noexcept { gInterruptionPolicy.clearAllowNextPauseMenu(); }

void requestNativePauseMenuOpen() noexcept {
    gInterruptionPolicy.requestNativePauseMenuOpen(exporting::isExportActivityActive());
}

void flushPendingNativePauseMenu() noexcept {
    if (!gInterruptionPolicy.takePendingNativePauseMenu(exporting::isExportActivityActive())) return;
    auto ci = game::clientInstance();
    if (!ci) return;
    bool const loadingScreen =
        ci->isShowingLoadingScreen() || ci->isShowingProgressScreen() || ci->isShowingWorldProgressScreen();
    bool const hasLevel    = ci->hasLevel();
    bool const worldActive = ci->isWorldActive();
    if (loadingScreen || !hasLevel || !worldActive) return;
    if (!core::ui::InterruptionPolicy::shouldOpenPendingPause(
            exporting::isExportActivityActive(),
            loadingScreen,
            hasLevel,
            worldActive,
            ci->getTopScreenName()
        )) {
        return;
    }

    struct AllowPauseGuard {
        AllowPauseGuard() noexcept { allowNextPauseMenu(); }
        ~AllowPauseGuard() noexcept { clearAllowNextPauseMenu(); }
    } guard;

    if (exporting::isExportActivityActive()) return;
    auto& mcGame = ci->getMinecraftGame_DEPRECATED();
    invokeOpenPauseMenu(mcGame);
}

bool isIdleDetectionGuardInstalled() noexcept { return gIdleDetectionGuardInstalled.load(std::memory_order_acquire); }

} // namespace playback::exporting
