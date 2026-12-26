#include "playback/platform/windows/runtime/WindowCloseGuard.h"

#include "playback/platform/windows/mc/Context.h"
#include "playback/Playback.h"
#include "playback/ui/HostUi.h"
#include "playback/utils/Log.h"

#include <atomic>

namespace playback::runtime {

namespace {

std::atomic<void*> gCloseWindow{};
std::atomic_bool   gCloseReady{};

} // namespace

bool deferWindowClose(void* window) {
    if (gCloseReady.exchange(false, std::memory_order_acq_rel)) {
        gCloseWindow.store(nullptr, std::memory_order_release);
        return false;
    }
    gCloseWindow.store(window, std::memory_order_release);
    return true;
}

void advanceWindowClose() {
    auto* const window = gCloseWindow.load(std::memory_order_acquire);
    if (!window || gCloseReady.load(std::memory_order_acquire)) return;

    auto& app = platform::windows::mc::activePlayback();
    if (!app.isSettled()) {
        // Client update drives deferred shutdown, including the render release and world cleanup.
        if (!app.isStopping() && app.requestStop())
            playback::log::debug(game::activeContext(), "Waiting for Playback shutdown before closing the window");
        return;
    }

    gCloseReady.store(true, std::memory_order_release);
    if (!ui::requestDeferredWindowClose(window)) {
        gCloseReady.store(false, std::memory_order_release);
        gCloseWindow.store(nullptr, std::memory_order_release);
        playback::log::error(game::activeContext(), "Unable to resume closing the window after replay cleanup");
    }
}

} // namespace playback::runtime
