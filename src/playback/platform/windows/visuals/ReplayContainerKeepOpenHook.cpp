#include "playback/visuals/ReplayContainerKeepOpenHook.h"

#include "playback/platform/windows/game/sym/GameSymbols.h"
#include "playback/platform/windows/game/AdaptiveHook.h"
#include "playback/utils/Log.h"
#include "playback/profiles/ActiveProfile.h"

#include "mc/client/gui/screens/controllers/ContainerScreenController.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <type_traits>

namespace playback::visuals {

namespace {

std::atomic<bool>     gKeepOpen{false};
std::atomic<uint64_t> gOverrides{0};
std::atomic<bool>     gInstalled{false};
std::atomic<bool>     gHookFailed{false};
std::mutex            gHookMutex;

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

using ContainerHook = std::conditional_t<
    profiles::kActiveProfile.hasSymbol(game::sym::keys::ContainerScreenIsStillValid),
    ContainerStillValidSymbolHook<>,
    ContainerStillValidDirectHook<>>;

bool install() {
    if constexpr (profiles::kActiveProfile.osName != "windows") {
        return false;
    } else {
        int const result = ContainerHook::hook();
        if (result != 0) {
            log::error(game::activeContext(), "Unable to install the container keep-open hook (code {})", result);
            return false;
        }
        gInstalled.store(true, std::memory_order_release);
        auto const target = reinterpret_cast<uintptr_t>(ContainerHook::target);
        auto const image  = game::sym::verifiedGameImage();
        if (image.base != 0 && target >= image.base && target - image.base < image.size) {
            log::info(game::activeContext(), "containerKeepOpen hook installed rva=0x{:X}", target - image.base);
        } else {
            log::info(game::activeContext(), "containerKeepOpen hook installed addr=0x{:X}", target);
        }
        return true;
    }
}

// Capability checks run frequently. Retry a failed installation only after teardown.
bool ensureInstalledLocked() {
    if (gHookFailed.load(std::memory_order_acquire)) return false;
    if (gInstalled.load(std::memory_order_acquire)) return true;
    try {
        if (install()) return true;
    } catch (...) {
        log::error(game::activeContext(), "Exception installing the container keep-open hook");
    }
    gHookFailed.store(true, std::memory_order_release);
    return false;
}

} // namespace

bool containerKeepOpen::isInstalled() noexcept { return gInstalled.load(std::memory_order_acquire); }

bool containerKeepOpen::isAvailable() noexcept { return isInstalled() && !gHookFailed.load(std::memory_order_acquire); }

namespace containerKeepOpen {
bool prepareForPreview() noexcept {
    if (isAvailable()) return true;
    if (gHookFailed.load(std::memory_order_acquire)) return false;
    std::lock_guard lock(gHookMutex);
    return ensureInstalledLocked();
}
} // namespace containerKeepOpen

bool setReplayContainerKeepOpen(bool enable) {
    std::lock_guard lock(gHookMutex);
    if (enable && !ensureInstalledLocked()) return false;
    gKeepOpen.store(enable, std::memory_order_release);
    return true;
}

bool tryUnhookReplayContainerKeepOpen() {
    std::lock_guard lock(gHookMutex);
    gKeepOpen.store(false, std::memory_order_release);
    if (containerKeepOpen::isInstalled() && !ContainerHook::unhook()) {
        gHookFailed.store(true, std::memory_order_release);
        log::error(game::activeContext(), "Unable to remove the container keep-open hook");
        return false;
    }
    gInstalled.store(false, std::memory_order_release);
    gHookFailed.store(false, std::memory_order_release);
    return true;
}

void releaseReplayContainerKeepOpen() { (void)tryUnhookReplayContainerKeepOpen(); }

uint64_t replayContainerKeepOpenOverrides() { return gOverrides.load(std::memory_order_relaxed); }

} // namespace playback::visuals
