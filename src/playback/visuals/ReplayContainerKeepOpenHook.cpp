#include "ReplayContainerKeepOpenHook.h"

#include "playback/game/variants/screen/ScreenHooksVariant.h"
#include "playback/ports/PlatformHost.h"

#include <Windows.h>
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

void install() {
    game::variants::setShouldKeepContainerOpenCallback(&shouldOverrideContainerInvalid);
    uintptr_t target = 0;
    int const result = game::variants::installContainerStillValidHook(&target);
    if (result != 0) {
        game::variants::setShouldKeepContainerOpenCallback(nullptr);
        ports::logError("Unable to install the container keep-open hook (code {})", result);
        return;
    }
    gInstalled = true;
    gHooked    = true;
    ports::logInfo(
        "containerKeepOpen hook installed rva=0x{:X}",
        target - reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr))
    );
}

} // namespace

void setReplayContainerKeepOpen(bool enable) {
    if (enable && !gInstalled) install();
    gKeepOpen.store(enable && gHooked, std::memory_order_release);
}

void releaseReplayContainerKeepOpen() {
    gKeepOpen.store(false, std::memory_order_release);
    if (!gHooked) return;
    if (!game::variants::uninstallContainerStillValidHook()) {
        ports::logError("Unable to remove the container keep-open hook");
        return;
    }
    game::variants::setShouldKeepContainerOpenCallback(nullptr);
    gHooked    = false;
    gInstalled = false;
}

uint64_t replayContainerKeepOpenOverrides() { return gOverrides.load(std::memory_order_relaxed); }

} // namespace playback::visuals
