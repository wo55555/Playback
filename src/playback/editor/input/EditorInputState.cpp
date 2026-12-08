#include "playback/editor/input/EditorInputState.h"

#include "playback/exporting/ExportActivity.h"

#include <atomic>

namespace playback::editor::input {
namespace {

std::atomic<bool> gUiVisible{false};
std::atomic<bool> gGameInputCaptured{false};
std::atomic<bool> gUiKeyboardCaptured{false};

} // namespace

namespace detail {

void storeUiVisible(bool visible) noexcept {
    gUiVisible.store(visible, std::memory_order_release);
    if (!visible) gUiKeyboardCaptured.store(false, std::memory_order_release);
}

bool exchangeGameInputCaptured(bool captured) noexcept {
    return gGameInputCaptured.exchange(captured, std::memory_order_acq_rel) != captured;
}

void resetVisibilityAtomics() noexcept {
    gUiVisible.store(false, std::memory_order_release);
    gGameInputCaptured.store(false, std::memory_order_release);
    gUiKeyboardCaptured.store(false, std::memory_order_release);
}

} // namespace detail

bool isUiVisible() { return gUiVisible.load(std::memory_order_acquire); }

bool isGameInputCaptured() { return gGameInputCaptured.load(std::memory_order_acquire); }

void setUiKeyboardCaptured(bool captured) { gUiKeyboardCaptured.store(captured, std::memory_order_release); }

bool isUiKeyboardCaptured() { return gUiKeyboardCaptured.load(std::memory_order_acquire); }

bool shouldMCBEConsumeMouse() {
    return !exporting::isExportActivityActive() && (!isUiVisible() || isGameInputCaptured());
}

} // namespace playback::editor::input
