#include "playback/platform/android/input/AndroidInputBridge.h"

#include "playback/core/ui/InputModeTracker.h"
#include "playback/editor/graphics/ReplayMouseHook.h"
#include "playback/editor/graphics/ReplayUILayout.h"
#include "playback/editor/input/EditorInput.h"
#include "playback/editor/input/KeyMap.h"

#include "imgui.h"

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
#include <pl/Input.hpp>
#endif

#include <algorithm>
#include <chrono>
#include <cfloat>
#include <string_view>
#include <utility>

namespace playback::platform::android {

namespace {

constexpr size_t kMaxQueuedTouchEvents = 512;
constexpr size_t kMaxQueuedKeyEvents   = 256;
constexpr size_t kMaxQueuedMouseEvents = 128;

// Android MotionEvent masked action codes.
constexpr int kActionDown        = 0;
constexpr int kActionUp          = 1;
constexpr int kActionMove        = 2;
constexpr int kActionCancel      = 3;
constexpr int kActionPointerDown = 5;
constexpr int kActionPointerUp   = 6;

// Android KeyEvent keycodes mapped to ImGui keys.
constexpr int kKeyCodeBack       = 4;
constexpr int kKeyCode0          = 7;
constexpr int kKeyCode9          = 16;
constexpr int kKeyCodeDpadUp     = 19;
constexpr int kKeyCodeDpadDown   = 20;
constexpr int kKeyCodeDpadLeft   = 21;
constexpr int kKeyCodeDpadRight  = 22;
constexpr int kKeyCodeVolumeUp   = 24;
constexpr int kKeyCodeVolumeDown = 25;
constexpr int kKeyCodePower      = 26;
constexpr int kKeyCodeA          = 29;
constexpr int kKeyCodeZ          = 54;
constexpr int kKeyCodeAltLeft    = 57;
constexpr int kKeyCodeAltRight   = 58;
constexpr int kKeyCodeShiftLeft  = 59;
constexpr int kKeyCodeShiftRight = 60;
constexpr int kKeyCodeTab        = 61;
constexpr int kKeyCodeSpace      = 62;
constexpr int kKeyCodeEnter      = 66;
constexpr int kKeyCodeDel        = 67;
constexpr int kKeyCodeMinus      = 69;
constexpr int kKeyCodeEquals     = 70;
constexpr int kKeyCodeLeftBrack  = 71;
constexpr int kKeyCodeRightBrack = 72;
constexpr int kKeyCodeBackslash  = 73;
constexpr int kKeyCodePageUp     = 92;
constexpr int kKeyCodePageDown   = 93;
constexpr int kKeyCodeEscape     = 111;
constexpr int kKeyCodeForwardDel = 112;
constexpr int kKeyCodeCtrlLeft   = 113;
constexpr int kKeyCodeCtrlRight  = 114;
constexpr int kKeyCodeMoveHome   = 122;
constexpr int kKeyCodeMoveEnd    = 123;
constexpr int kKeyCodeF1         = 131;
constexpr int kKeyCodeF5         = 135;
constexpr int kKeyCodeVolumeMute = 164;

[[nodiscard]] uint64_t monotonicNowMs() noexcept {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()
        )
            .count()
    );
}

[[nodiscard]] bool isSystemHardwareKey(int keyCode) noexcept {
    return keyCode == kKeyCodeVolumeUp || keyCode == kKeyCodeVolumeDown || keyCode == kKeyCodePower
        || keyCode == kKeyCodeVolumeMute;
}

[[nodiscard]] ImGuiKey androidKeyCodeToImGuiKey(int keyCode) noexcept {
    if (keyCode >= kKeyCodeA && keyCode <= kKeyCodeZ) {
        return static_cast<ImGuiKey>(static_cast<int>(ImGuiKey_A) + (keyCode - kKeyCodeA));
    }
    if (keyCode >= kKeyCode0 && keyCode <= kKeyCode9) {
        return static_cast<ImGuiKey>(static_cast<int>(ImGuiKey_0) + (keyCode - kKeyCode0));
    }
    switch (keyCode) {
    case kKeyCodeSpace:
        return ImGuiKey_Space;
    case kKeyCodeEnter:
        return ImGuiKey_Enter;
    case kKeyCodeDel:
        return ImGuiKey_Backspace;
    case kKeyCodeEscape:
    case kKeyCodeBack:
        return ImGuiKey_Escape;
    case kKeyCodeTab:
        return ImGuiKey_Tab;
    case kKeyCodeForwardDel:
        return ImGuiKey_Delete;
    case kKeyCodeDpadUp:
        return ImGuiKey_UpArrow;
    case kKeyCodeDpadDown:
        return ImGuiKey_DownArrow;
    case kKeyCodeDpadLeft:
        return ImGuiKey_LeftArrow;
    case kKeyCodeDpadRight:
        return ImGuiKey_RightArrow;
    case kKeyCodeCtrlLeft:
        return ImGuiKey_LeftCtrl;
    case kKeyCodeCtrlRight:
        return ImGuiKey_RightCtrl;
    case kKeyCodeShiftLeft:
        return ImGuiKey_LeftShift;
    case kKeyCodeShiftRight:
        return ImGuiKey_RightShift;
    case kKeyCodeAltLeft:
        return ImGuiKey_LeftAlt;
    case kKeyCodeAltRight:
        return ImGuiKey_RightAlt;
    case kKeyCodeMoveHome:
        return ImGuiKey_Home;
    case kKeyCodeMoveEnd:
        return ImGuiKey_End;
    case kKeyCodePageUp:
        return ImGuiKey_PageUp;
    case kKeyCodePageDown:
        return ImGuiKey_PageDown;
    case kKeyCodeMinus:
        return ImGuiKey_Minus;
    case kKeyCodeEquals:
        return ImGuiKey_Equal;
    case kKeyCodeLeftBrack:
        return ImGuiKey_LeftBracket;
    case kKeyCodeRightBrack:
        return ImGuiKey_RightBracket;
    case kKeyCodeBackslash:
        return ImGuiKey_Backslash;
    case kKeyCodeF1:
        return ImGuiKey_F1;
    case kKeyCodeF5:
        return ImGuiKey_F5;
    default:
        return ImGuiKey_None;
    }
}

#if defined(PLAYBACK_ANDROID_PRELOADER)
std::atomic<bool> gUiVisible{false};
std::atomic<bool> gGameInputCaptured{false};
std::atomic<bool> gUiKeyboardCaptured{false};
std::atomic<bool> gReplayUiActive{false};
std::atomic<bool> gMouseInputActive{false};
std::atomic<bool> gThirdPersonOrbitMode{false};
#endif

} // namespace

AndroidInputBridge& AndroidInputBridge::instance() {
    static AndroidInputBridge instance;
    return instance;
}

void AndroidInputBridge::install() {
    mInstalled.store(true, std::memory_order_release);

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    if (!mCallbacksRegistered.exchange(true, std::memory_order_acq_rel)) {
        pl::input::registerTouchCallback([](pl::input::TouchEvent const& ev) -> bool {
            return AndroidInputBridge::instance().handleTouchFromUiThread(
                ev.action,
                ev.pointerId,
                ev.x,
                ev.y
            );
        });
        pl::input::registerKeyCallback([](pl::input::KeyEvent const& ev) -> bool {
            return AndroidInputBridge::instance().handleKeyFromUiThread(
                ev.keyCode,
                ev.unicodeChar,
                ev.isKeyDown
            );
        });
        pl::input::registerMouseCallback([](pl::input::MouseEvent const& ev) -> bool {
            return AndroidInputBridge::instance().handleMouseFromUiThread(ev.button, ev.isDown);
        });
    }
#endif
}

void AndroidInputBridge::uninstall() {
    mInstalled.store(false, std::memory_order_release);
    mOverlayConsumeAll.store(false, std::memory_order_release);
    mPillVisible.store(false, std::memory_order_release);
    mActivePillPointerId.store(-1, std::memory_order_release);
    clearQueuesAndPointers();
}

bool AndroidInputBridge::isInstalled() const noexcept {
    return mInstalled.load(std::memory_order_acquire);
}

void AndroidInputBridge::setOverlayConsumeAll(bool consume) noexcept {
    mOverlayConsumeAll.store(consume, std::memory_order_release);
}

void AndroidInputBridge::setHudPillRect(float minX, float minY, float maxX, float maxY, bool visible) noexcept {
    mPillMinX.store(minX, std::memory_order_relaxed);
    mPillMinY.store(minY, std::memory_order_relaxed);
    mPillMaxX.store(maxX, std::memory_order_relaxed);
    mPillMaxY.store(maxY, std::memory_order_relaxed);
    mPillVisible.store(visible, std::memory_order_release);
    if (!visible) {
        mActivePillPointerId.store(-1, std::memory_order_release);
    }
}

void AndroidInputBridge::setViewportLookRect(float minX, float minY, float maxX, float maxY) noexcept {
    mViewportMinX.store(minX, std::memory_order_relaxed);
    mViewportMinY.store(minY, std::memory_order_relaxed);
    mViewportMaxX.store(maxX, std::memory_order_relaxed);
    mViewportMaxY.store(maxY, std::memory_order_relaxed);
}

bool AndroidInputBridge::overlayConsumeAll() const noexcept {
    return mOverlayConsumeAll.load(std::memory_order_acquire);
}

ScreenRect AndroidInputBridge::viewportLookRect() const noexcept {
    return ScreenRect{
        mViewportMinX.load(std::memory_order_relaxed),
        mViewportMinY.load(std::memory_order_relaxed),
        mViewportMaxX.load(std::memory_order_relaxed),
        mViewportMaxY.load(std::memory_order_relaxed),
    };
}

uint64_t AndroidInputBridge::touchEventCount() const noexcept {
    return mTouchEventCount.load(std::memory_order_relaxed);
}

uint64_t AndroidInputBridge::keyEventCount() const noexcept {
    return mKeyEventCount.load(std::memory_order_relaxed);
}

bool AndroidInputBridge::hitTestPill(float x, float y) const noexcept {
    if (!mPillVisible.load(std::memory_order_acquire)) {
        return false;
    }
    float const minX = mPillMinX.load(std::memory_order_relaxed);
    float const minY = mPillMinY.load(std::memory_order_relaxed);
    float const maxX = mPillMaxX.load(std::memory_order_relaxed);
    float const maxY = mPillMaxY.load(std::memory_order_relaxed);
    return x >= minX && x <= maxX && y >= minY && y <= maxY;
}

bool AndroidInputBridge::handleTouchFromUiThread(int action, int pointerId, float x, float y) {
    if (!mInstalled.load(std::memory_order_acquire)) {
        return false;
    }
    mTouchEventCount.fetch_add(1, std::memory_order_relaxed);

    bool consume = mOverlayConsumeAll.load(std::memory_order_acquire);
    int const maskedAction = action & 0xFF;

    if (!consume) {
        int const activePillPtr = mActivePillPointerId.load(std::memory_order_acquire);
        if (maskedAction == kActionDown || maskedAction == kActionPointerDown) {
            if (hitTestPill(x, y)) {
                if (activePillPtr < 0) {
                    mActivePillPointerId.store(pointerId, std::memory_order_release);
                }
                consume = true;
            } else if (activePillPtr == pointerId) {
                consume = true;
            }
        } else if (maskedAction == kActionMove) {
            if (activePillPtr == pointerId) {
                consume = true;
            }
        } else if (maskedAction == kActionUp || maskedAction == kActionPointerUp) {
            if (activePillPtr == pointerId) {
                mActivePillPointerId.store(-1, std::memory_order_release);
                consume = true;
            }
        } else if (maskedAction == kActionCancel) {
            if (mActivePillPointerId.exchange(-1, std::memory_order_acq_rel) >= 0) {
                consume = true;
            }
        }
    } else if (maskedAction == kActionCancel) {
        mActivePillPointerId.store(-1, std::memory_order_release);
    }

    if (!consume) {
        return false;
    }

    uint64_t const nowMs = monotonicNowMs();
    std::lock_guard lock(mQueueMutex);
    if (mTouchQueue.size() < kMaxQueuedTouchEvents) {
        mTouchQueue.push_back(QueuedTouch{action, pointerId, x, y, nowMs});
    }
    return true;
}

bool AndroidInputBridge::handleKeyFromUiThread(int keyCode, uint32_t unicodeChar, bool down) {
    if (!mInstalled.load(std::memory_order_acquire)) {
        return false;
    }
    mKeyEventCount.fetch_add(1, std::memory_order_relaxed);

    if (isSystemHardwareKey(keyCode)) {
        return false;
    }

    bool const overlayVisible = mOverlayConsumeAll.load(std::memory_order_acquire);
#if defined(PLAYBACK_ANDROID_PRELOADER)
    bool const uiHandlesKey = overlayVisible || gUiKeyboardCaptured.load(std::memory_order_acquire)
                           || (gUiVisible.load(std::memory_order_acquire)
                               && !gGameInputCaptured.load(std::memory_order_acquire));
#else
    bool const uiHandlesKey = overlayVisible;
#endif
    if (!uiHandlesKey) {
        return false;
    }

    enqueueKey(keyCode, unicodeChar, down);
    return true;
}

bool AndroidInputBridge::handleMouseFromUiThread(int button, bool down) {
    if (!mInstalled.load(std::memory_order_acquire)) {
        return false;
    }

    bool const overlayVisible = mOverlayConsumeAll.load(std::memory_order_acquire);
#if defined(PLAYBACK_ANDROID_PRELOADER)
    bool const uiHandlesMouse = overlayVisible
                             || (gUiVisible.load(std::memory_order_acquire)
                                 && !gGameInputCaptured.load(std::memory_order_acquire));
#else
    bool const uiHandlesMouse = overlayVisible;
#endif
    if (!uiHandlesMouse) {
        return false;
    }

    std::lock_guard lock(mQueueMutex);
    if (mMouseQueue.size() < kMaxQueuedMouseEvents) {
        mMouseQueue.push_back(QueuedMouse{button, down});
    }
    return true;
}

void AndroidInputBridge::enqueueKey(int keyCode, uint32_t unicodeChar, bool down) {
    std::lock_guard lock(mQueueMutex);
    if (mKeyQueue.size() < kMaxQueuedKeyEvents) {
        mKeyQueue.push_back(QueuedKey{keyCode, unicodeChar, down});
    }
}

void AndroidInputBridge::clearQueuesAndPointers() {
    {
        std::lock_guard lock(mQueueMutex);
        mTouchQueue.clear();
        mKeyQueue.clear();
        mMouseQueue.clear();
    }
    mGesture.reset();
    mActivePointers.clear();
    mPrimaryPointerId.reset();
    mParkCursorNextFrame = false;
    mCtrlLeftDown        = false;
    mCtrlRightDown       = false;
    mShiftLeftDown       = false;
    mShiftRightDown      = false;
    mAltLeftDown         = false;
    mAltRightDown        = false;
}

void AndroidInputBridge::releaseAllForPause() {
    mActivePillPointerId.store(-1, std::memory_order_release);
    std::lock_guard lock(mQueueMutex);
    mTouchQueue.clear();
    mKeyQueue.clear();
    mMouseQueue.clear();
    mTouchQueue.push_back(QueuedTouch{kActionCancel, 0, 0.0f, 0.0f, monotonicNowMs()});
}

void AndroidInputBridge::drainFrameToImGui(
    ImGuiIO& io,
    float    surfaceWidth,
    float    surfaceHeight,
    float    dpiScale,
    uint64_t nowMs
) {
    (void)surfaceWidth;
    (void)surfaceHeight;

    std::vector<QueuedTouch> touches;
    std::vector<QueuedKey>   keys;
    std::vector<QueuedMouse> mice;
    {
        std::lock_guard lock(mQueueMutex);
        touches.swap(mTouchQueue);
        keys.swap(mKeyQueue);
        mice.swap(mMouseQueue);
    }

    auto& tracker = core::ui::globalInputModeTracker();
    if (!touches.empty()) {
        tracker.onTouchEvent(nowMs);
    }
    if (!keys.empty()) {
        tracker.onKeyboardKey(nowMs);
    }
    if (!mice.empty()) {
        tracker.onMouseButtonOrWheel(nowMs);
    }

    if (mParkCursorNextFrame && mActivePointers.empty() && touches.empty()) {
        io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
        mParkCursorNextFrame = false;
    }

    auto addOrUpdatePointer = [&](int pointerId) {
        if (std::find(mActivePointers.begin(), mActivePointers.end(), pointerId) == mActivePointers.end()) {
            mActivePointers.push_back(pointerId);
        }
    };
    auto removePointer = [&](int pointerId) {
        mActivePointers.erase(
            std::remove(mActivePointers.begin(), mActivePointers.end(), pointerId),
            mActivePointers.end()
        );
    };

    for (QueuedTouch const& ev : touches) {
        int const masked = ev.action & 0xFF;
        switch (masked) {
        case kActionDown:
        case kActionPointerDown:
            addOrUpdatePointer(ev.pointerId);
            mGesture.onTouchDown(ev.pointerId, ev.x, ev.y, ev.timeMs);
            if (!mPrimaryPointerId.has_value()) {
                mPrimaryPointerId    = ev.pointerId;
                mParkCursorNextFrame = false;
                io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
                io.AddMousePosEvent(ev.x, ev.y);
                io.AddMouseButtonEvent(0, true);
            }
            break;
        case kActionMove:
            mGesture.onTouchMove(ev.pointerId, ev.x, ev.y, ev.timeMs);
            if (mPrimaryPointerId.has_value() && *mPrimaryPointerId == ev.pointerId) {
                io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
                io.AddMousePosEvent(ev.x, ev.y);
            }
            break;
        case kActionUp:
        case kActionPointerUp:
            removePointer(ev.pointerId);
            mGesture.onTouchUp(ev.pointerId, ev.timeMs);
            if (mPrimaryPointerId.has_value() && *mPrimaryPointerId == ev.pointerId) {
                io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
                io.AddMousePosEvent(ev.x, ev.y);
                io.AddMouseButtonEvent(0, false);
                mPrimaryPointerId.reset();
                mParkCursorNextFrame = true;
            }
            break;
        case kActionCancel:
            mActivePointers.clear();
            mGesture.onTouchCancel();
            if (mPrimaryPointerId.has_value()) {
                io.AddMouseButtonEvent(0, false);
                mPrimaryPointerId.reset();
            }
            mParkCursorNextFrame = true;
            break;
        default:
            break;
        }
    }

    core::ui::GestureOutput const gesture = mGesture.endFrame(nowMs, dpiScale);
    if (gesture.suppressSinglePointer && mPrimaryPointerId.has_value()) {
        io.AddMouseButtonEvent(0, false);
        mPrimaryPointerId.reset();
        mParkCursorNextFrame = true;
    }
    playback::editor::ui::setCurrentGestureOutput(gesture);

    for (QueuedKey const& ev : keys) {
        if (ev.keyCode == kKeyCodeCtrlLeft) mCtrlLeftDown = ev.down;
        if (ev.keyCode == kKeyCodeCtrlRight) mCtrlRightDown = ev.down;
        if (ev.keyCode == kKeyCodeShiftLeft) mShiftLeftDown = ev.down;
        if (ev.keyCode == kKeyCodeShiftRight) mShiftRightDown = ev.down;
        if (ev.keyCode == kKeyCodeAltLeft) mAltLeftDown = ev.down;
        if (ev.keyCode == kKeyCodeAltRight) mAltRightDown = ev.down;

        ImGuiKey const key = androidKeyCodeToImGuiKey(ev.keyCode);
        if (key != ImGuiKey_None) {
            io.AddKeyEvent(key, ev.down);
        }
        if (ev.keyCode == kKeyCodeCtrlLeft || ev.keyCode == kKeyCodeCtrlRight) {
            io.AddKeyEvent(ImGuiMod_Ctrl, mCtrlLeftDown || mCtrlRightDown);
        }
        if (ev.keyCode == kKeyCodeShiftLeft || ev.keyCode == kKeyCodeShiftRight) {
            io.AddKeyEvent(ImGuiMod_Shift, mShiftLeftDown || mShiftRightDown);
        }
        if (ev.keyCode == kKeyCodeAltLeft || ev.keyCode == kKeyCodeAltRight) {
            io.AddKeyEvent(ImGuiMod_Alt, mAltLeftDown || mAltRightDown);
        }
        if (ev.down && ev.unicodeChar >= 0x20u) {
            io.AddInputCharacter(ev.unicodeChar);
        }
    }

    for (QueuedMouse const& ev : mice) {
        io.AddMouseSourceEvent(ImGuiMouseSource_Mouse);
        io.AddMouseButtonEvent(ev.button, ev.down);
    }
}

} // namespace playback::platform::android

#if defined(PLAYBACK_ANDROID_PRELOADER)

namespace playback::editor::input {

namespace {

struct AndroidKeyBinding {
    EditorKeybind    id;
    std::string_view action;
    ImGuiKey         key;
    bool             ctrl;
    bool             shift;
    bool             alt;
};

constexpr AndroidKeyBinding kAndroidBindings[] = {
    {EditorKeybind::NamedOnly,               "playback.editor.openReplay",        ImGuiKey_O,            true,  false, false},
    {EditorKeybind::SaveProject,             "playback.editor.saveProject",       ImGuiKey_S,            true,  false, false},
    {EditorKeybind::OpenExport,              "playback.editor.export",            ImGuiKey_E,            true,  false, false},
    {EditorKeybind::Undo,                    "playback.editor.undo",              ImGuiKey_Z,            true,  false, false},
    {EditorKeybind::Redo,                    "playback.editor.redo",              ImGuiKey_Y,            true,  false, false},
    {EditorKeybind::Redo,                    "playback.editor.redo",              ImGuiKey_Z,            true,  true,  false},
    {EditorKeybind::DeleteSelection,         "playback.editor.delete",            ImGuiKey_Delete,       false, false, false},
    {EditorKeybind::DeleteSelection,         "playback.editor.delete",            ImGuiKey_Backspace,    false, false, false},
    {EditorKeybind::SelectAll,               "playback.editor.selectAll",         ImGuiKey_A,            true,  false, false},
    {EditorKeybind::ClearSelection,          "playback.editor.cancel",            ImGuiKey_Escape,       false, false, false},
    {EditorKeybind::NamedOnly,               "playback.editor.cut",               ImGuiKey_X,            true,  false, false},
    {EditorKeybind::Copy,                    "playback.editor.copy",              ImGuiKey_C,            true,  false, false},
    {EditorKeybind::Paste,                   "playback.editor.paste",             ImGuiKey_V,            true,  false, false},
    {EditorKeybind::TogglePlayback,          "playback.editor.playPause",         ImGuiKey_Space,        false, false, false},
    {EditorKeybind::JumpStart,               "playback.editor.jumpStart",         ImGuiKey_Home,         false, false, false},
    {EditorKeybind::JumpEnd,                 "playback.editor.jumpEnd",           ImGuiKey_End,          false, false, false},
    {EditorKeybind::SeekSecondLeft,          "playback.editor.stepSecondLeft",    ImGuiKey_LeftArrow,    false, false, false},
    {EditorKeybind::SeekSecondRight,         "playback.editor.stepSecondRight",   ImGuiKey_RightArrow,   false, false, false},
    {EditorKeybind::SeekTickLeft,            "playback.editor.stepLeft",          ImGuiKey_LeftArrow,    true,  false, false},
    {EditorKeybind::SeekTickRight,           "playback.editor.stepRight",         ImGuiKey_RightArrow,   true,  false, false},
    {EditorKeybind::PreviousEditPoint,       "playback.editor.previousPoint",     ImGuiKey_DownArrow,    false, false, false},
    {EditorKeybind::NextEditPoint,           "playback.editor.nextPoint",         ImGuiKey_UpArrow,      false, false, false},
    {EditorKeybind::DecreaseSpeed,           "playback.editor.decreaseSpeed",     ImGuiKey_J,            false, false, false},
    {EditorKeybind::IncreaseSpeed,           "playback.editor.increaseSpeed",     ImGuiKey_L,            false, false, false},
    {EditorKeybind::AddKeyframe,             "playback.editor.addKeyframe",       ImGuiKey_K,            false, false, false},
    {EditorKeybind::AddCameraTrack,          "playback.editor.addCameraTrack",    ImGuiKey_N,            true,  true,  false},
    {EditorKeybind::SelectCamera1,           "playback.editor.camera1",           ImGuiKey_1,            false, false, false},
    {EditorKeybind::SelectCamera2,           "playback.editor.camera2",           ImGuiKey_2,            false, false, false},
    {EditorKeybind::SelectCamera3,           "playback.editor.camera3",           ImGuiKey_3,            false, false, false},
    {EditorKeybind::MarkExportIn,            "playback.editor.setInPoint",        ImGuiKey_I,            false, false, false},
    {EditorKeybind::MarkExportOut,           "playback.editor.setOutPoint",       ImGuiKey_O,            false, false, false},
    {EditorKeybind::JumpExportIn,            "playback.editor.jumpExportIn",      ImGuiKey_I,            false, true,  false},
    {EditorKeybind::JumpExportOut,           "playback.editor.jumpExportOut",     ImGuiKey_O,            false, true,  false},
    {EditorKeybind::InsertMarker,            "playback.editor.insertMarker",      ImGuiKey_M,            false, false, false},
    {EditorKeybind::PreviousMarker,          "playback.editor.jumpPrevMarker",    ImGuiKey_LeftBracket,  false, false, false},
    {EditorKeybind::NextMarker,              "playback.editor.jumpNextMarker",    ImGuiKey_RightBracket, false, false, false},
    {EditorKeybind::SelectTool,              "playback.editor.selectTool",        ImGuiKey_V,            false, false, false},
    {EditorKeybind::BoxSelectTool,           "playback.editor.boxSelectTool",     ImGuiKey_B,            false, false, false},
    {EditorKeybind::RazorTool,               "playback.editor.razorTool",         ImGuiKey_C,            false, false, false},
    {EditorKeybind::PenTool,                 "playback.editor.penTool",           ImGuiKey_P,            false, false, false},
    {EditorKeybind::SplitClip,               "playback.editor.splitClip",         ImGuiKey_S,            false, false, false},
    {EditorKeybind::ToggleClipExport,        "playback.editor.toggleClipExport",  ImGuiKey_X,            false, false, false},
    {EditorKeybind::TrimClipInToPlayhead,    "playback.editor.trimClipIn",        ImGuiKey_Q,            false, false, false},
    {EditorKeybind::TrimClipOutToPlayhead,   "playback.editor.trimClipOut",       ImGuiKey_W,            false, false, false},
    {EditorKeybind::ClearExportRange,        "playback.editor.clearExportRange",  ImGuiKey_R,            false, true,  false},
    {EditorKeybind::ZoomInTimeline,          "playback.editor.zoomIn",            ImGuiKey_Equal,        true,  false, false},
    {EditorKeybind::ZoomOutTimeline,         "playback.editor.zoomOut",           ImGuiKey_Minus,        true,  false, false},
    {EditorKeybind::ResetTimelineZoom,       "playback.editor.resetZoom",         ImGuiKey_0,            true,  false, false},
    {EditorKeybind::IncreaseUiScale,         "playback.editor.increaseUiScale",   ImGuiKey_Equal,        true,  true,  false},
    {EditorKeybind::DecreaseUiScale,         "playback.editor.decreaseUiScale",   ImGuiKey_Minus,        true,  true,  false},
    {EditorKeybind::ResetUiScale,            "playback.editor.resetUiScale",      ImGuiKey_0,            true,  true,  false},
    {EditorKeybind::ToggleViewportMaximized, "playback.editor.maximizeViewport",  ImGuiKey_Backslash,    false, false, false},
    {EditorKeybind::ToggleFollowPerspective, "playback.editor.togglePerspective", ImGuiKey_F5,           false, false, false},
    {EditorKeybind::NamedOnly,               "playback.editor.help",              ImGuiKey_F1,           false, false, false},
};

[[nodiscard]] std::string imguiKeyDisplayName(ImGuiKey key) {
    if (key >= ImGuiKey_A && key <= ImGuiKey_Z) {
        return std::string(1, static_cast<char>('A' + (static_cast<int>(key) - static_cast<int>(ImGuiKey_A))));
    }
    if (key >= ImGuiKey_0 && key <= ImGuiKey_9) {
        return std::string(1, static_cast<char>('0' + (static_cast<int>(key) - static_cast<int>(ImGuiKey_0))));
    }
    switch (key) {
    case ImGuiKey_Backspace:
        return "Backspace";
    case ImGuiKey_Space:
        return "Space";
    case ImGuiKey_Home:
        return "Home";
    case ImGuiKey_End:
        return "End";
    case ImGuiKey_LeftArrow:
        return "Left";
    case ImGuiKey_RightArrow:
        return "Right";
    case ImGuiKey_UpArrow:
        return "Up";
    case ImGuiKey_DownArrow:
        return "Down";
    case ImGuiKey_Delete:
        return "Delete";
    case ImGuiKey_Escape:
        return "Esc";
    case ImGuiKey_Equal:
        return "=";
    case ImGuiKey_Minus:
        return "-";
    case ImGuiKey_LeftBracket:
        return "[";
    case ImGuiKey_Backslash:
        return "\\";
    case ImGuiKey_RightBracket:
        return "]";
    case ImGuiKey_F1:
        return "F1";
    case ImGuiKey_F5:
        return "F5";
    default:
        return {};
    }
}

template <class Predicate>
[[nodiscard]] std::string formatAndroidBindingString(Predicate&& predicate) {
    std::string result;
    for (auto const& binding : kAndroidBindings) {
        if (!predicate(binding)) continue;
        std::string display;
        if (binding.ctrl) display += "Ctrl+";
        if (binding.shift) display += "Shift+";
        if (binding.alt) display += "Alt+";
        display += imguiKeyDisplayName(binding.key);
        if (display.empty()) continue;
        if (!result.empty()) result += " / ";
        result += display;
    }
    return result;
}

} // namespace

void syncFrame() {}

void setUiVisible(bool visible) {
    platform::android::gUiVisible.store(visible, std::memory_order_release);
    if (!visible) {
        platform::android::gUiKeyboardCaptured.store(false, std::memory_order_release);
    }
}

bool isUiVisible() { return platform::android::gUiVisible.load(std::memory_order_acquire); }

void setGameInputCaptured(bool captured) {
    platform::android::gGameInputCaptured.store(captured, std::memory_order_release);
}

bool isGameInputCaptured() { return platform::android::gGameInputCaptured.load(std::memory_order_acquire); }

void setUiKeyboardCaptured(bool captured) {
    platform::android::gUiKeyboardCaptured.store(captured, std::memory_order_release);
}

bool isUiKeyboardCaptured() { return platform::android::gUiKeyboardCaptured.load(std::memory_order_acquire); }

bool routeKeyEvent(uint32_t keyCode, bool down, bool forceUi) {
    bool const uiOwns = forceUi || isUiKeyboardCaptured() || (isUiVisible() && !isGameInputCaptured());
    if (!uiOwns) {
        return true;
    }
    platform::android::AndroidInputBridge::instance().enqueueKey(static_cast<int>(keyCode), 0, down);
    return false;
}

void releaseKeysForFocusLoss() {
    platform::android::AndroidInputBridge::instance().releaseAllForPause();
}

void resetInputState() {
    platform::android::gUiVisible.store(false, std::memory_order_release);
    platform::android::gGameInputCaptured.store(false, std::memory_order_release);
    platform::android::gUiKeyboardCaptured.store(false, std::memory_order_release);
    platform::android::AndroidInputBridge::instance().releaseAllForPause();
}

bool shouldMCBEConsumeMouse() {
    return !isUiVisible() || isGameInputCaptured();
}

void KeyMap::initialize() {}

bool KeyMap::pressed(EditorKeybind bindingId, bool repeat) {
    if (!ImGui::GetCurrentContext()) return false;
    ImGuiIO const& io = ImGui::GetIO();
    for (auto const& binding : kAndroidBindings) {
        if (binding.id != bindingId) continue;
        if (binding.ctrl != io.KeyCtrl || binding.shift != io.KeyShift || binding.alt != io.KeyAlt) continue;
        if (binding.key != ImGuiKey_None && ImGui::IsKeyPressed(binding.key, repeat)) return true;
    }
    return false;
}

std::string KeyMap::displayString(std::string const& actionName) {
    return formatAndroidBindingString([&](AndroidKeyBinding const& b) { return b.action == actionName; });
}

std::string KeyMap::displayString(EditorKeybind bindingId) {
    return formatAndroidBindingString([&](AndroidKeyBinding const& b) { return b.id == bindingId; });
}

} // namespace playback::editor::input

namespace playback::editor::graphics {

bool hookReplayMouse(bool enable) {
    if (enable) {
        platform::android::AndroidInputBridge::instance().install();
    } else {
        platform::android::AndroidInputBridge::instance().uninstall();
    }
    return true;
}

void setReplayMouseInputActive(bool active) {
    platform::android::gMouseInputActive.store(active, std::memory_order_release);
    playback::editor::input::setGameInputCaptured(active);
}

void setReplayUIActive(bool active) {
    platform::android::gReplayUiActive.store(active, std::memory_order_release);
    playback::editor::input::setUiVisible(active);
}

void setReplayThirdPersonOrbitMode(bool enabled) {
    platform::android::gThirdPersonOrbitMode.store(enabled, std::memory_order_release);
}

void beginReplayMouseFrame(float displayWidth, float displayHeight, bool blockGameMouseInput) {
    (void)displayWidth;
    (void)displayHeight;
    if (blockGameMouseInput) {
        setReplayMouseInputActive(false);
    }
}

void setReplayGameViewport(float left, float top, float right, float bottom) {
    platform::android::AndroidInputBridge::instance().setViewportLookRect(left, top, right, bottom);
}

void setReplayGameViewportExclusion(float left, float top, float right, float bottom) {
    (void)left;
    (void)top;
    (void)right;
    (void)bottom;
}

void endReplayMouseFrame(void* window) { (void)window; }

void updateReplayMouseOwnership(ClientInstance& client) { (void)client; }

} // namespace playback::editor::graphics

#endif // defined(PLAYBACK_ANDROID_PRELOADER)
