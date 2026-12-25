#include "playback/editor/input/EditorInputState.h"

#include "playback/editor/input/EditorInput.h"
#include "playback/exporting/ExportActivity.h"

#include <atomic>

namespace playback::editor::input {
namespace {

std::atomic<bool> gUiVisible{false};
std::atomic<bool> gGameInputCaptured{false};
std::atomic<uint64_t> gGameTouchDownSeq{0};
std::atomic<bool> gGameTouchActive{false};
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
    gGameTouchActive.store(false, std::memory_order_release);
    gUiKeyboardCaptured.store(false, std::memory_order_release);
}

} // namespace detail

bool isUiVisible() { return gUiVisible.load(std::memory_order_acquire); }

bool isGameInputCaptured() { return gGameInputCaptured.load(std::memory_order_acquire); }

void noteGameTouchDown() noexcept { gGameTouchDownSeq.fetch_add(1, std::memory_order_release); }

uint64_t gameTouchDownSeq() noexcept { return gGameTouchDownSeq.load(std::memory_order_acquire); }

void setGameTouchActive(bool active) noexcept { gGameTouchActive.store(active, std::memory_order_release); }

bool isGameTouchActive() noexcept { return gGameTouchActive.load(std::memory_order_acquire); }

void setUiKeyboardCaptured(bool captured) { gUiKeyboardCaptured.store(captured, std::memory_order_release); }

bool isUiKeyboardCaptured() { return gUiKeyboardCaptured.load(std::memory_order_acquire); }

bool shouldMCBEConsumeMouse() {
    return !exporting::isExportActivityActive() && (!isUiVisible() || isGameInputCaptured());
}

} // namespace playback::editor::input
