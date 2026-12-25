#include "playback/editor/input/EditorInput.h"
#include "playback/core/ui/KeyInputRouter.h"
#include "playback/editor/input/EditorInputState.h"
#include "playback/exporting/ExportActivity.h"
#include "playback/platform/windows/mc/Context.h"
#include "playback/state/EditorContext.h"

#include "imgui.h"
#include "mc/deps/input/Keyboard.h"

#include <Windows.h>
#include <atomic>
#include <cstdint>
#include <mutex>

namespace playback::exporting {
// Defined in IdleDetectionHooks.cpp until hoisted to IdleDetectionHooks.h (outside this edit scope).
void clearAllowNextPauseMenu() noexcept;
} // namespace playback::exporting

namespace playback::editor::graphics {
// Defined in ReplayMouseHook.cpp until hoisted to WindowsReplayMouseHook.h (outside this edit scope).
bool postSyntheticPauseEscape() noexcept;
void resetSyntheticPauseEscape() noexcept;
} // namespace playback::editor::graphics

namespace playback::editor::input {

namespace {

std::mutex               gKeyMutex;
core::ui::KeyInputRouter gKeyRouter;
std::atomic<bool>        gEditorConsumesEscape{false};
std::atomic<bool>        gBlockNativePause{false};
std::atomic<bool>        gNativeMenuOpen{false};
std::atomic<bool>        gEditorUiHidden{false};
bool                     gF1RecoveryHeld{false};

unsigned textCharacter(uint32_t keyCode, bool shift, bool capsLock) {
    if (keyCode >= Keyboard::Key0 && keyCode <= Keyboard::Key9) {
        if (!shift) return keyCode;
        constexpr char shiftedDigits[] = ")!@#$%^&*(";
        return static_cast<unsigned>(shiftedDigits[keyCode - Keyboard::Key0]);
    }
    if (keyCode >= Keyboard::A && keyCode <= Keyboard::Z) {
        bool const uppercase = shift != capsLock;
        auto const offset    = static_cast<unsigned>(keyCode - Keyboard::A);
        return static_cast<unsigned>(uppercase ? 'A' + offset : 'a' + offset);
    }
    if (keyCode >= Keyboard::Numpad0 && keyCode <= Keyboard::Numpad9) {
        return static_cast<unsigned>('0' + (keyCode - Keyboard::Numpad0));
    }

    switch (keyCode) {
    case Keyboard::Add:
    case Keyboard::Equals:
        return shift || keyCode == Keyboard::Add ? '+' : '=';
    case Keyboard::Subtract:
        return '-';
    case Keyboard::Minus:
        return shift ? '_' : '-';
    case Keyboard::Decimal:
        return '.';
    case Keyboard::Divide:
        return '/';
    case Keyboard::Multiply:
        return '*';
    case Keyboard::Semicolon:
        return shift ? ':' : ';';
    case Keyboard::Comma:
        return shift ? '<' : ',';
    case Keyboard::Period:
        return shift ? '>' : '.';
    case Keyboard::Slash:
        return shift ? '?' : '/';
    case Keyboard::Grave:
        return shift ? '~' : '`';
    case Keyboard::Lbracket:
        return shift ? '{' : '[';
    case Keyboard::Backslash:
        return shift ? '|' : '\\';
    case Keyboard::Rbracket:
        return shift ? '}' : ']';
    case Keyboard::Apostrophe:
        return shift ? '"' : '\'';
    case Keyboard::Space:
        return ' ';
    default:
        return 0;
    }
}

ImGuiKey vkToImGuiKey(uint32_t vk) {
    if (vk >= 'A' && vk <= 'Z') {
        return static_cast<ImGuiKey>(static_cast<int>(ImGuiKey_A) + (vk - 'A'));
    }
    if (vk >= '0' && vk <= '9') {
        return static_cast<ImGuiKey>(static_cast<int>(ImGuiKey_0) + (vk - '0'));
    }
    switch (vk) {
    case Keyboard::Backspace:
        return ImGuiKey_Backspace;
    case Keyboard::Tab:
        return ImGuiKey_Tab;
    case Keyboard::Return:
        return ImGuiKey_Enter;
    case Keyboard::Up:
        return ImGuiKey_UpArrow;
    case Keyboard::Down:
        return ImGuiKey_DownArrow;
    case Keyboard::PgUp:
        return ImGuiKey_PageUp;
    case Keyboard::PgDown:
        return ImGuiKey_PageDown;
    case Keyboard::Insert:
        return ImGuiKey_Insert;
    case Keyboard::CapsLock:
        return ImGuiKey_CapsLock;
    case Keyboard::Space:
        return ImGuiKey_Space;
    case Keyboard::Home:
        return ImGuiKey_Home;
    case Keyboard::End:
        return ImGuiKey_End;
    case Keyboard::Left:
        return ImGuiKey_LeftArrow;
    case Keyboard::Right:
        return ImGuiKey_RightArrow;
    case Keyboard::Delete:
        return ImGuiKey_Delete;
    case Keyboard::Escape:
        return ImGuiKey_Escape;
    case Keyboard::Lshift:
        return ImGuiKey_LeftShift;
    case Keyboard::Control:
        return ImGuiKey_LeftCtrl;
    case Keyboard::Menu:
        return ImGuiKey_LeftAlt;
    case Keyboard::Equals:
        return ImGuiKey_Equal;
    case Keyboard::Minus:
        return ImGuiKey_Minus;
    case Keyboard::Comma:
        return ImGuiKey_Comma;
    case Keyboard::Period:
        return ImGuiKey_Period;
    case Keyboard::Slash:
        return ImGuiKey_Slash;
    case Keyboard::Semicolon:
        return ImGuiKey_Semicolon;
    case Keyboard::Grave:
        return ImGuiKey_GraveAccent;
    case Keyboard::Lbracket:
        return ImGuiKey_LeftBracket;
    case Keyboard::Backslash:
        return ImGuiKey_Backslash;
    case Keyboard::Rbracket:
        return ImGuiKey_RightBracket;
    case Keyboard::Apostrophe:
        return ImGuiKey_Apostrophe;
    case Keyboard::Numpad0:
    case Keyboard::Numpad1:
    case Keyboard::Numpad2:
    case Keyboard::Numpad3:
    case Keyboard::Numpad4:
    case Keyboard::Numpad5:
    case Keyboard::Numpad6:
    case Keyboard::Numpad7:
    case Keyboard::Numpad8:
    case Keyboard::Numpad9:
        return static_cast<ImGuiKey>(ImGuiKey_Keypad0 + (vk - Keyboard::Numpad0));
    case Keyboard::Decimal:
        return ImGuiKey_KeypadDecimal;
    case Keyboard::Divide:
        return ImGuiKey_KeypadDivide;
    case Keyboard::Multiply:
        return ImGuiKey_KeypadMultiply;
    case Keyboard::Subtract:
        return ImGuiKey_KeypadSubtract;
    case Keyboard::Add:
        return ImGuiKey_KeypadAdd;
    case Keyboard::F1:
        return ImGuiKey_F1;
    case Keyboard::F5:
        return ImGuiKey_F5;
    default:
        return ImGuiKey_None;
    }
}

ImGuiKey vkToImGuiMod(uint32_t vk) {
    switch (vk) {
    case Keyboard::Control:
        return ImGuiMod_Ctrl;
    case Keyboard::Lshift:
        return ImGuiMod_Shift;
    case Keyboard::Menu:
        return ImGuiMod_Alt;
    default:
        return ImGuiKey_None;
    }
}

// Escape routing follows core::ui::KeyInputRouter's priority stack.
bool isEditorOwnedEscape(uint32_t keyCode) { return keyCode == Keyboard::Escape; }

bool isChatOrCommandKey(uint32_t keyCode, bool ctrl, bool alt) {
    return !ctrl && !alt && (keyCode == Keyboard::T || keyCode == Keyboard::Slash);
}

} // namespace

// Defined here until hoisted to playback/editor/input/EditorInput.h (shared header outside this edit scope).
void setEditorConsumesEscape(bool consumes) { gEditorConsumesEscape.store(consumes, std::memory_order_release); }
void setBlockNativePause(bool block) { gBlockNativePause.store(block, std::memory_order_release); }
void setNativeMenuOpen(bool open) { gNativeMenuOpen.store(open, std::memory_order_release); }
void setEditorUiHidden(bool hidden) { gEditorUiHidden.store(hidden, std::memory_order_release); }

void requestNativePauseMenu() {
    if (exporting::isExportActivityActive() || gNativeMenuOpen.load(std::memory_order_acquire)) return;
    if (!graphics::postSyntheticPauseEscape()) {
        exporting::clearAllowNextPauseMenu();
    }
}

void syncFrame() {
    auto const frame = []() {
        std::scoped_lock lock(gKeyMutex);
        return gKeyRouter.takeFrame([](uint32_t keyCode) { return vkToImGuiKey(keyCode) != ImGuiKey_None; });
    }();

    ImGuiIO& io = ImGui::GetIO();

    // io.KeyCtrl and friends are not derived from the left/right keys; the backend must submit them.
    auto submitKey = [&io](uint32_t keyCode, bool down) {
        ImGuiKey const key = vkToImGuiKey(keyCode);
        if (key == ImGuiKey_None) return;
        io.AddKeyEvent(key, down);
        if (ImGuiKey const mod = vkToImGuiMod(keyCode); mod != ImGuiKey_None) io.AddKeyEvent(mod, down);
    };

    for (uint32_t keyCode : frame.pendingReleases) submitKey(keyCode, false);

    for (auto const& ev : frame.events) {
        if (vkToImGuiKey(ev.keyCode) != ImGuiKey_None) {
            submitKey(ev.keyCode, ev.down);
            if (ev.down && ev.unicodeChar != 0) io.AddInputCharacter(ev.unicodeChar);
        }
    }
}

bool routeKeyEvent(uint32_t keyCode, bool down, bool forceUi) {
    std::scoped_lock lock(gKeyMutex);

    bool const shift    = gKeyRouter.isPhysicalKeyDown(Keyboard::Lshift);
    bool const ctrl     = gKeyRouter.isPhysicalKeyDown(Keyboard::Control);
    bool const alt      = gKeyRouter.isPhysicalKeyDown(Keyboard::Menu);
    bool const isRepeat = down && gKeyRouter.isPhysicalKeyDown(keyCode);

    if (keyCode == Keyboard::F1) {
        if (!down && gF1RecoveryHeld) {
            gF1RecoveryHeld = false;
            return false;
        }
        if (down && gF1RecoveryHeld) return false;
        if (down && !isRepeat && !ctrl && !alt && !shift && !gNativeMenuOpen.load(std::memory_order_acquire)
            && !isUiKeyboardCaptured()) {
            auto* const editorContext = game::activeContext().editorContext;
            if (editorContext && editorContext->editorVisible() && editorContext->editorUiHidden()
                && !exporting::isExportActivityActive()) {
                editorContext->submit(state::EditorAction{state::EditorActionType::ToggleEditorUi});
                gF1RecoveryHeld = true;
                return false;
            }
        }
    }

    uint32_t const character =
        down && !ctrl && !alt ? static_cast<uint32_t>(textCharacter(keyCode, shift, (GetKeyState(VK_CAPITAL) & 1) != 0))
                              : 0u;

    core::ui::KeyRouteContext const ctx{
        .uiVisible            = isUiVisible(),
        .gameInputCaptured    = isGameInputCaptured(),
        .uiKeyboardCaptured   = isUiKeyboardCaptured(),
        .forceUi              = forceUi,
        .isEditorOwnedEscape  = isEditorOwnedEscape(keyCode),
        .editorConsumesEscape = gEditorConsumesEscape.load(std::memory_order_acquire),
        .blockNativePause     = gBlockNativePause.load(std::memory_order_acquire),
        .nativeMenuOpen       = gNativeMenuOpen.load(std::memory_order_acquire),
        .isChatOrCommandKey   = isChatOrCommandKey(keyCode, ctrl, alt),
    };
    return gKeyRouter.routeKey(keyCode, down, character, ctx).deliverToGame;
}

void setUiVisible(bool visible) {
    std::scoped_lock lock(gKeyMutex);
    detail::storeUiVisible(visible);
    if (!visible) gKeyRouter.releaseEditorKeys();
}

void setGameInputCaptured(bool captured) {
    std::scoped_lock lock(gKeyMutex);
    bool const       changed = detail::exchangeGameInputCaptured(captured);
    if (captured && changed) gKeyRouter.releaseEditorKeys();
}

void releaseKeysForFocusLoss() {
    std::scoped_lock lock(gKeyMutex);
    gKeyRouter.onFocusLost();
}

void resetInputState() {
    std::scoped_lock lock(gKeyMutex);
    detail::resetVisibilityAtomics();
    gEditorConsumesEscape.store(false, std::memory_order_release);
    gBlockNativePause.store(false, std::memory_order_release);
    gNativeMenuOpen.store(false, std::memory_order_release);
    gEditorUiHidden.store(false, std::memory_order_release);
    gF1RecoveryHeld = false;
    exporting::clearAllowNextPauseMenu();
    graphics::resetSyntheticPauseEscape();
    gKeyRouter.reset();
}

} // namespace playback::editor::input
