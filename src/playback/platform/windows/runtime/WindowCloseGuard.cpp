#include "playback/platform/windows/runtime/WindowCloseGuard.h"

#include "playback/platform/windows/editor/ReplayUI.h"
#include "playback/exporting/ExportActivity.h"
#include "playback/platform/windows/replay/WindowsReplayHookBridge.h"
#include "playback/ports/PlatformHost.h"

#include <atomic>

namespace playback::runtime {

namespace {

std::atomic<void*> gCloseWindow{};
std::atomic_bool   gCloseReady{};
bool               gStopRequested{}; // Client thread only.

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

    auto* bridge = replay::tryActiveReplayHookBridge();
    if ((bridge && (bridge->isIsolatingReplayWorld() || bridge->isReplayWorldCleanupPending()))
        || exporting::isExportActivityActive()) {
        if (!gStopRequested) {
            editor::submitEditorAction({state::EditorActionType::StopReplay});
            gStopRequested = true;
            ports::logDebug("Waiting for replay world cleanup before closing the window");
        }
        return;
    }

    gStopRequested = false;
    gCloseReady.store(true, std::memory_order_release);
    if (!ports::platformHost().requestDeferredWindowClose(window)) {
        gCloseReady.store(false, std::memory_order_release);
        gCloseWindow.store(nullptr, std::memory_order_release);
        ports::logError("Unable to resume closing the window after replay cleanup");
    }
}

} // namespace playback::runtime
