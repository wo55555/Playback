#include "playback/visuals/ReplayContainerKeepOpenHook.h"

#include "playback/game/sym/GameSymbols.h"
#include "playback/platform/windows/game/AdaptiveHook.h"
#include "playback/ports/PlatformHost.h"
#include "playback/profiles/ActiveProfile.h"

#include "mc/client/gui/screens/controllers/ContainerScreenController.h"

#if defined(_WIN32)
#include <Windows.h>
#endif
#include <atomic>
#include <cstdint>

namespace playback::visuals {

namespace {

std::atomic<bool>     gKeepOpen{false};
std::atomic<uint64_t> gOverrides{0};
bool                  gInstalled = false;
bool                  gHooked    = false;

// The replay observer is a spectator, so the validity check of every container screen controller (chest, barrel,
// furnace, dispenser, ...) fails on its first tick and the controller requests to leave. While enabled, a failed
// check is turned into a pass so the previewed screen stays up for the recorded interval.
bool shouldOverrideContainerInvalid() {
    if (gKeepOpen.load(std::memory_order_acquire)) {
        gOverrides.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    return false;
}

template <typename T = ContainerScreenController>
struct ContainerStillValidSymbolHook
: game::MemberHookBase<ContainerStillValidSymbolHook<T>, T, ll::memory::HookPriority::High, bool() const> {
    static uintptr_t identifier() { return game::sym::resolveAddress(game::sym::keys::ContainerScreenIsStillValid); }

    bool detour() const {
        bool const valid = this->origin();
        if (!valid && shouldOverrideContainerInvalid()) {
            return true;
        }
        return valid;
    }
};

template <typename T = ContainerScreenController>
struct ContainerStillValidDirectHook
: game::MemberHookBase<ContainerStillValidDirectHook<T>, T, ll::memory::HookPriority::High, bool() const> {
    static auto identifier() { return &T::$_isStillValid; }

    bool detour() const {
        bool const valid = this->origin();
        if (!valid && shouldOverrideContainerInvalid()) {
            return true;
        }
        return valid;
    }
};

void install() {
    if constexpr (profiles::kActiveProfile.osName != "windows") {
        gInstalled = true;
        gHooked    = true;
        return;
    } else {
        int       result = 0;
        uintptr_t target = 0;
        if constexpr (profiles::kActiveProfile.hasSymbol(game::sym::keys::ContainerScreenIsStillValid)) {
            result = ContainerStillValidSymbolHook<>::hook();
            if (result == 0) {
                target = reinterpret_cast<uintptr_t>(ContainerStillValidSymbolHook<>::target);
            }
        } else {
            result = ContainerStillValidDirectHook<>::hook();
            if (result == 0) {
                target = reinterpret_cast<uintptr_t>(ContainerStillValidDirectHook<>::target);
            }
        }
        if (result != 0) {
            ports::logError("Unable to install the container keep-open hook (code {})", result);
            return;
        }
        gInstalled = true;
        gHooked    = true;
#if defined(_WIN32)
        ports::logInfo(
            "containerKeepOpen hook installed rva=0x{:X}",
            target - reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr))
        );
#else
        ports::logInfo("containerKeepOpen hook installed addr=0x{:X}", target);
#endif
    }
}

} // namespace

void setReplayContainerKeepOpen(bool enable) {
    if (enable && !gInstalled) install();
    gKeepOpen.store(enable && gHooked, std::memory_order_release);
}

void releaseReplayContainerKeepOpen() {
    gKeepOpen.store(false, std::memory_order_release);
    if (!gHooked) return;
    bool unhooked = true;
    if constexpr (profiles::kActiveProfile.osName != "windows") {
        unhooked = true;
    } else if constexpr (profiles::kActiveProfile.hasSymbol(game::sym::keys::ContainerScreenIsStillValid)) {
        unhooked = ContainerStillValidSymbolHook<>::unhook();
    } else {
        unhooked = ContainerStillValidDirectHook<>::unhook();
    }
    if (!unhooked) {
        ports::logError("Unable to remove the container keep-open hook");
        return;
    }
    gHooked    = false;
    gInstalled = false;
}

uint64_t replayContainerKeepOpenOverrides() { return gOverrides.load(std::memory_order_relaxed); }

} // namespace playback::visuals
