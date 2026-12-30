#include "playback/editor/graphics/ReplayMouseHook.h"
#include "playback/platform/windows/render/WindowsReplayMouseHook.h"

#include "playback/core/replay/ReplayScreenPreviewState.h"
#include "playback/core/ui/DisplayMetrics.h"
#include "playback/core/ui/GestureRecognizer.h"
#include "playback/core/ui/InputModeTracker.h"
#include "playback/core/ui/PointerOwnership.h"
#include "playback/core/ui/UiMetrics.h"
#include "playback/editor/graphics/ReplayUILayout.h"
#include "playback/editor/input/EditorInput.h"
#include "playback/editor/input/MouseButtonRouter.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/exporting/ExportActivity.h"
#include "playback/game/caps/SessionCap.h"
#include "playback/platform/windows/runtime/WindowCloseGuard.h"
#include "playback/core/ui/HostTypes.h"
#include "playback/utils/Log.h"

#include "ll/api/event/EventBus.h"
#include "ll/api/event/input/KeyInputEvent.h"
#include "ll/api/event/input/MouseInputEvent.h"
#include "ll/api/memory/Hook.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/deps/input/Keyboard.h"
#include "mc/deps/input/MouseAction.h"

#include "imgui.h"

#include <Windows.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace playback::exporting {
// Defined in IdleDetectionHooks.cpp until hoisted to IdleDetectionHooks.h (outside this edit scope).
void requestNativePauseMenuOpen() noexcept;
void clearAllowNextPauseMenu() noexcept;
} // namespace playback::exporting

namespace playback::editor::graphics {

namespace {

using core::ui::MouseOwner;
using core::ui::mouseOwnerName;
using input::MouseButtonRoute;

enum class QueuedEventType : uint8_t { Button, Wheel };

struct QueuedEvent {
    QueuedEventType type{};
    float           x{};
    float           y{};
    int             button{};
    bool            down{};
};

constexpr size_t MaxQueuedEvents      = 512;
constexpr auto   CallbackDrainTimeout = std::chrono::seconds(2);

std::atomic_bool        gInstalled{};
std::atomic_bool        gReplayUiActive{};
std::atomic_bool        gInputActive{};
std::atomic_bool        gBlockGameMouseInput{};
std::atomic_bool        gNativeMenuOpen{};
std::atomic<bool>       gThirdPersonOrbitMode{false};
std::atomic_bool        gPopupOpen{};
std::atomic_bool        gFocusKnown{};
std::atomic_bool        gReportedFocused{};
std::atomic_bool        gLeftMouseDown{};
std::atomic_bool        gCaptureRequested{};
std::atomic_bool        gReleaseRequested{};
std::atomic<MouseOwner> gMouseOwner{MouseOwner::Inactive};

std::mutex               gGameViewportMutex;
core::ui::ViewportRegion gGameViewportRegion{};
std::atomic<float>       gInputScaleX{1.0f};
std::atomic<float>       gInputScaleY{1.0f};
std::atomic<float>       gCaptureRequestX{};
std::atomic<float>       gCaptureRequestY{};

std::mutex               gQueuedEventsMutex;
std::vector<QueuedEvent> gQueuedEvents;
ll::event::ListenerPtr   gMouseInputListener;
ll::event::ListenerPtr   gKeyInputListener;

// Press ownership and the ImGui queue change together under gQueuedEventsMutex.
input::MouseButtonRouter<ImGuiMouseButton_COUNT> gMouseButtons;
bool                                            gReleaseUiButtons{};

std::atomic<uint32_t>   gActiveCallbacks{};
std::mutex              gActiveCallbacksMutex;
std::condition_variable gActiveCallbacksChanged;
thread_local uint32_t   gCallbackDepth{};

std::mutex gOwnershipMutex;
bool       gLastInWorldNoMenu{true}; // Protected by gOwnershipMutex.
bool       gCachedClientMenuOpen{};  // Protected by gOwnershipMutex.

std::mutex                  gGestureMutex;
core::ui::GestureRecognizer gGestureRecognizer;
std::atomic<float>          gWindowDpiScale{1.0f};
std::atomic<HWND>           gCachedDpiWindow{};
std::atomic<float>          gCachedDpiScale{1.0f};
std::atomic_bool            gLastCursorVisible{true};

// ImGui picks the cursor on the render thread, but SetCursor only takes effect on the window's own thread.
std::mutex           gCursorProcMutex;
HWND                 gDestroyingCursorWindow{}; // Protected by gCursorProcMutex.
std::atomic<HWND>    gCursorWindow{};
std::atomic<WNDPROC> gCursorOriginalProc{};
std::atomic<int>     gUiCursor{ImGuiMouseCursor_Arrow};
bool                 gCursorOverridden{}; // Window thread only.
int                  gLastMouseX{};       // Window thread only.
int                  gLastMouseY{};       // Window thread only.
bool                 gHasLastMousePos{};  // Window thread only.

uint64_t monotonicNowMs() noexcept {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count()
    );
}

bool isTouchSynthesizedMouseMessage() noexcept {
    auto const extra = static_cast<uint64_t>(static_cast<ULONG_PTR>(GetMessageExtraInfo()));
    return (extra & 0xFFFFFF00ULL) == 0xFF515700ULL;
}

float queryWindowDpiScale(HWND window) noexcept {
    if (!window) return 1.0f;
    UINT const dpi = GetDpiForWindow(window);
    if (dpi == 0) return 1.0f;
    return std::clamp(static_cast<float>(dpi) / 96.0f, 1.0f, 4.0f);
}

float cachedWindowDpiScale(HWND window) noexcept {
    if (!window) return 1.0f;
    if (gCachedDpiWindow.load(std::memory_order_acquire) == window) {
        return gCachedDpiScale.load(std::memory_order_acquire);
    }
    float const scale = queryWindowDpiScale(window);
    gCachedDpiScale.store(scale, std::memory_order_release);
    gCachedDpiWindow.store(window, std::memory_order_release);
    return scale;
}

void resetTouchAndKeyboardState() {
    std::scoped_lock lock(gGestureMutex);
    gGestureRecognizer.reset();
}

class ActiveCallback {
public:
    ActiveCallback() {
        gActiveCallbacks.fetch_add(1, std::memory_order_acq_rel);
        ++gCallbackDepth;
    }

    ~ActiveCallback() {
        --gCallbackDepth;
        // Publish zero and notify under the waiter's mutex so teardown cannot miss the last exit.
        std::scoped_lock lock(gActiveCallbacksMutex);
        if (gActiveCallbacks.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            gActiveCallbacksChanged.notify_all();
        }
    }

    ActiveCallback(ActiveCallback const&)            = delete;
    ActiveCallback& operator=(ActiveCallback const&) = delete;
};

LL_TYPE_INSTANCE_HOOK(
    ReplayMouseGrabHook,
    ll::memory::HookPriority::Highest,
    ClientInstance,
    &ClientInstance::$grabMouse,
    void
) {
    if (input::shouldMCBEConsumeMouse()) origin();
}

bool replayUiOwnsMouse() {
    return gInstalled.load(std::memory_order_acquire) && gReplayUiActive.load(std::memory_order_acquire)
        && gInputActive.load(std::memory_order_acquire);
}

UINT applyCursorMessage() {
    static UINT const message = RegisterWindowMessageW(L"Playback.ApplyUiCursor");
    return message;
}

LPCTSTR systemCursor(int cursor) {
    switch (cursor) {
    case ImGuiMouseCursor_TextInput:
        return IDC_IBEAM;
    case ImGuiMouseCursor_ResizeAll:
        return IDC_SIZEALL;
    case ImGuiMouseCursor_ResizeNS:
        return IDC_SIZENS;
    case ImGuiMouseCursor_ResizeEW:
        return IDC_SIZEWE;
    case ImGuiMouseCursor_ResizeNESW:
        return IDC_SIZENESW;
    case ImGuiMouseCursor_ResizeNWSE:
        return IDC_SIZENWSE;
    case ImGuiMouseCursor_Hand:
        return IDC_HAND;
    case ImGuiMouseCursor_Wait:
        return IDC_WAIT;
    case ImGuiMouseCursor_Progress:
        return IDC_APPSTARTING;
    case ImGuiMouseCursor_NotAllowed:
        return IDC_NO;
    default:
        return nullptr;
    }
}

struct Capsule {
    float ax{};
    float ay{};
    float bx{};
    float by{};
    float radius{};
};

// Hand outlines in a 32-unit box: a rounded palm plus capsule fingers, with crease lines drawn inside.
struct HandShape {
    float                  palmX{};
    float                  palmY{};
    float                  palmHalfWidth{};
    float                  palmHalfHeight{};
    float                  palmRadius{};
    std::array<Capsule, 5> parts{};
    std::array<Capsule, 3> creases{};
    size_t                 creaseCount{};
    float                  hotX{};
    float                  hotY{};
};

// Narrow gaps between fingers fall inside the outline band and read as dark separators.
constexpr HandShape OpenHand{
    17.0f,
    21.0f,
    7.5f,
    6.5f,
    4.5f,
    {{
        {11.8f, 7.0f, 11.8f, 16.0f, 1.9f},
        {16.2f, 5.0f, 16.2f, 16.0f, 1.9f},
        {20.6f, 6.0f, 20.6f, 16.0f, 1.9f},
        {24.8f, 10.0f, 24.2f, 17.5f, 1.7f},
        {10.5f, 23.0f, 5.5f, 16.5f, 2.1f},
    }},
    {},
    0,
    16.0f,
    18.0f,
};

constexpr HandShape ClosedHand{
    17.0f,
    21.5f,
    7.5f,
    6.0f,
    4.5f,
    {{
        {11.8f, 13.2f, 11.8f, 16.0f, 2.1f},
        {16.0f, 12.6f, 16.0f, 16.0f, 2.1f},
        {20.2f, 13.0f, 20.2f, 16.0f, 2.1f},
        {24.2f, 14.4f, 24.2f, 17.0f, 1.9f},
        {10.0f, 22.0f, 7.0f, 18.0f, 2.1f},
    }},
    {{
        {13.9f, 12.0f, 13.9f, 17.5f, 0.0f},
        {18.1f, 11.6f, 18.1f, 17.5f, 0.0f},
        {22.3f, 12.6f, 22.3f, 17.5f, 0.0f},
    }},
    3,
    16.0f,
    19.0f,
};

float capsuleDistance(float x, float y, Capsule const& capsule) {
    float const dx       = capsule.bx - capsule.ax;
    float const dy       = capsule.by - capsule.ay;
    float const lengthSq = dx * dx + dy * dy;
    float const t =
        lengthSq > 0.0f ? std::clamp(((x - capsule.ax) * dx + (y - capsule.ay) * dy) / lengthSq, 0.0f, 1.0f) : 0.0f;
    return std::hypot(x - (capsule.ax + t * dx), y - (capsule.ay + t * dy)) - capsule.radius;
}

float handDistance(float x, float y, HandShape const& hand) {
    float const qx = std::abs(x - hand.palmX) - hand.palmHalfWidth + hand.palmRadius;
    float const qy = std::abs(y - hand.palmY) - hand.palmHalfHeight + hand.palmRadius;
    float       distance =
        std::hypot(std::max(qx, 0.0f), std::max(qy, 0.0f)) + std::min(std::max(qx, qy), 0.0f) - hand.palmRadius;
    for (auto const& part : hand.parts) distance = std::min(distance, capsuleDistance(x, y, part));
    return distance;
}

// White fill with a black outline, anti-aliased from the distance field so it stays smooth at any DPI.
HCURSOR createHandCursor(int size, HandShape const& hand) {
    BITMAPINFO info{};
    info.bmiHeader.biSize        = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth       = size;
    info.bmiHeader.biHeight      = -size;
    info.bmiHeader.biPlanes      = 1;
    info.bmiHeader.biBitCount    = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void*         bits{};
    HBITMAP const color = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!color) return nullptr;

    // The hand fills most of its 32-unit box; shrinking it about the centre matches the system arrow's height.
    float const scale   = static_cast<float>(size) / 32.0f * 0.72f;
    float const centre  = static_cast<float>(size) * 0.5f;
    float const outline = std::max(1.0f, 1.1f * scale);
    auto* const pixels  = static_cast<uint32_t*>(bits);
    for (int py = 0; py < size; ++py) {
        for (int px = 0; px < size; ++px) {
            float const x        = (static_cast<float>(px) + 0.5f - centre) / scale + 16.0f;
            float const y        = (static_cast<float>(py) + 0.5f - centre) / scale + 16.0f;
            float const distance = handDistance(x, y, hand) * scale;
            float       crease   = 1.0f;
            for (size_t i = 0; i < hand.creaseCount; ++i) {
                float const d = capsuleDistance(x, y, hand.creases[i]) * scale;
                crease        = std::min(crease, std::clamp(d - outline * 0.5f + 0.5f, 0.0f, 1.0f));
            }
            float const alpha      = std::clamp(outline + 0.5f - distance, 0.0f, 1.0f);
            float const white      = std::clamp(0.5f - distance, 0.0f, 1.0f) * crease;
            auto const  a          = static_cast<uint32_t>(std::lround(alpha * 255.0f));
            auto const  c          = static_cast<uint32_t>(std::lround(white * alpha * 255.0f));
            pixels[py * size + px] = (a << 24) | (c << 16) | (c << 8) | c;
        }
    }

    // The colour bitmap's alpha carries the shape, so the AND mask stays empty.
    std::vector<uint8_t> maskBits(static_cast<size_t>((size + 15) / 16 * 2 * size), 0);
    HBITMAP const        mask = CreateBitmap(size, size, 1, 1, maskBits.data());
    HCURSOR              cursor{};
    if (mask) {
        ICONINFO iconInfo{};
        iconInfo.fIcon    = FALSE;
        iconInfo.xHotspot = static_cast<DWORD>(std::lround((hand.hotX - 16.0f) * scale + centre));
        iconInfo.yHotspot = static_cast<DWORD>(std::lround((hand.hotY - 16.0f) * scale + centre));
        iconInfo.hbmMask  = mask;
        iconInfo.hbmColor = color;
        cursor            = CreateIconIndirect(&iconInfo);
        DeleteObject(mask);
    }
    DeleteObject(color);
    return cursor;
}

// Window thread only. Cursors from an earlier DPI are kept, since one may still be on screen.
HCURSOR handCursor(HWND window, bool closed) {
    static int     cachedSize{};
    static HCURSOR open{};
    static HCURSOR grabbing{};
    int const      size = std::clamp(GetSystemMetricsForDpi(SM_CXCURSOR, GetDpiForWindow(window)), 32, 128);
    if (size != cachedSize) {
        open       = createHandCursor(size, OpenHand);
        grabbing   = createHandCursor(size, ClosedHand);
        cachedSize = size;
    }
    return closed ? grabbing : open;
}

HCURSOR uiCursorHandle(HWND window, int cursor) {
    if (cursor == ui::theme::kCursorGrab) return handCursor(window, false);
    if (cursor == ui::theme::kCursorGrabbing) return handCursor(window, true);
    LPCTSTR const id = systemCursor(cursor);
    return id ? LoadCursor(nullptr, id) : nullptr;
}

// Window thread. Only non-arrow shapes are forced, so the game keeps its own arrow and hidden-cursor handling.
bool applyUiCursor(HWND window) {
    bool const uiReleased =
        replayUiOwnsMouse() && gMouseOwner.load(std::memory_order_acquire) == MouseOwner::UiReleased;
    bool const allowCursor =
        core::ui::globalInputModeTracker().capabilities().primaryPointer == core::ui::PrimaryPointer::Mouse;
    if (uiReleased && !allowCursor) {
        SetCursor(nullptr);
        gCursorOverridden = true;
        return true;
    }
    HCURSOR const shape = uiReleased ? uiCursorHandle(window, gUiCursor.load(std::memory_order_acquire)) : nullptr;
    if (!shape) {
        if (gCursorOverridden) SetCursor(LoadCursor(nullptr, IDC_ARROW));
        gCursorOverridden = false;
        return false;
    }
    SetCursor(shape);
    gCursorOverridden = true;
    return true;
}

bool isCursorInClient(HWND window) {
    POINT point{};
    RECT  client{};
    return GetCursorPos(&point) && ScreenToClient(window, &point) && GetClientRect(window, &client)
        && PtInRect(&client, point);
}

void resetMouseButtons() {
    std::scoped_lock lock(gQueuedEventsMutex);
    gMouseButtons.reset();
    gQueuedEvents.clear();
    gReleaseUiButtons = true;
    gLeftMouseDown.store(false, std::memory_order_release);
    gCaptureRequested.store(false, std::memory_order_release);
}

std::optional<LRESULT> handleCursorMessage(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_CLOSE && runtime::deferWindowClose(window)) return 0;
    if (message == WM_SETCURSOR && LOWORD(lParam) == HTCLIENT && applyUiCursor(window)) return TRUE;
    // WM_SETCURSOR only follows mouse movement, and not at all while the mouse is captured.
    if (message == applyCursorMessage()) {
        if (isCursorInClient(window)) (void)applyUiCursor(window);
        return 0;
    }

    switch (message) {
    case WM_KILLFOCUS:
    case WM_ACTIVATE:
    case WM_ACTIVATEAPP:
        if (message == WM_KILLFOCUS || LOWORD(wParam) == WA_INACTIVE) resetMouseButtons();
        break;
    case WM_POINTERDOWN:
    case WM_POINTERUPDATE:
    case WM_POINTERUP:
    case WM_POINTERCAPTURECHANGED: {
        UINT32 const       pointerId = GET_POINTERID_WPARAM(wParam);
        POINTER_INPUT_TYPE pointerType{};
        if (GetPointerType(pointerId, &pointerType) && pointerType == PT_TOUCH) {
            uint64_t const nowMs = monotonicNowMs();
            core::ui::globalInputModeTracker().onTouchEvent(nowMs);
            if (message == WM_POINTERCAPTURECHANGED) {
                std::scoped_lock lock(gGestureMutex);
                gGestureRecognizer.onTouchCancel();
            } else if (message == WM_POINTERUP) {
                std::scoped_lock lock(gGestureMutex);
                gGestureRecognizer.onTouchUp(static_cast<int32_t>(pointerId), nowMs);
            } else {
                POINTER_INFO info{};
                if (GetPointerInfo(pointerId, &info)) {
                    POINT pt = info.ptPixelLocation;
                    if (ScreenToClient(window, &pt)) {
                        float const      x  = static_cast<float>(pt.x) * gInputScaleX.load(std::memory_order_relaxed);
                        float const      y  = static_cast<float>(pt.y) * gInputScaleY.load(std::memory_order_relaxed);
                        auto const       id = static_cast<int32_t>(pointerId);
                        std::scoped_lock lock(gGestureMutex);
                        if (message == WM_POINTERDOWN) {
                            gGestureRecognizer.onTouchDown(id, x, y, nowMs);
                        } else {
                            gGestureRecognizer.onTouchMove(id, x, y, nowMs);
                        }
                    }
                }
            }
        }
        break;
    }
    case WM_DPICHANGED: {
        if (UINT const dpi = LOWORD(wParam); dpi != 0 && window == gCursorWindow.load(std::memory_order_acquire)) {
            gCachedDpiScale.store(std::clamp(static_cast<float>(dpi) / 96.0f, 1.0f, 4.0f), std::memory_order_release);
            gCachedDpiWindow.store(window, std::memory_order_release);
        } else {
            gCachedDpiWindow.store(nullptr, std::memory_order_release);
        }
        break;
    }
    case WM_MOUSEMOVE: {
        int const x = static_cast<int>(static_cast<short>(LOWORD(lParam)));
        int const y = static_cast<int>(static_cast<short>(HIWORD(lParam)));
        if (!isTouchSynthesizedMouseMessage() && gHasLastMousePos) {
            float const dpiScale = cachedWindowDpiScale(window);
            float const dxDp     = static_cast<float>(x - gLastMouseX) / dpiScale;
            float const dyDp     = static_cast<float>(y - gLastMouseY) / dpiScale;
            core::ui::globalInputModeTracker().onPointerMove(dxDp, dyDp, monotonicNowMs());
        }
        gLastMouseX      = x;
        gLastMouseY      = y;
        gHasLastMousePos = true;
        break;
    }
    case WM_LBUTTONDOWN:
    case WM_RBUTTONDOWN:
    case WM_MBUTTONDOWN:
    case WM_XBUTTONDOWN:
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL: {
        if (!isTouchSynthesizedMouseMessage()) {
            core::ui::globalInputModeTracker().onMouseButtonOrWheel(monotonicNowMs());
        }
        break;
    }
    default:
        break;
    }

    return std::nullopt;
}

[[nodiscard]] bool removeCursorProc(HWND destroyingWindow = nullptr);

LRESULT CALLBACK cursorWndProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    std::optional<ActiveCallback> callback{std::in_place};
    WNDPROC const                 original = gCursorOriginalProc.load(std::memory_order_acquire);
    if (message == WM_DESTROY || message == WM_NCDESTROY) {
        resetMouseButtons();
        (void)removeCursorProc(window);
    } else if (gInstalled.load(std::memory_order_acquire)) {
        if (auto const result = handleCursorMessage(window, message, wParam, lParam)) return *result;
    }

    // The original proc can synchronously disable Playback, including through a nested WM_DESTROY.
    // Only count our own work so teardown never waits for the forwarding frame that invoked it.
    callback.reset();
    return CallWindowProcW(original, window, message, wParam, lParam);
}

void installCursorProc(HWND window) {
    std::scoped_lock lock(gCursorProcMutex);
    if (!gInstalled.load(std::memory_order_acquire)) return;
    // A still-live window may have been subclassed over us, so it keeps the proc rather than moving it.
    HWND const current = gCursorWindow.load(std::memory_order_acquire);
    if (!window || window == gDestroyingCursorWindow || current == window || (current && IsWindow(current))) return;
    // A detached proc may still be draining after a timeout. Preserve its forwarding target until then.
    if (gCursorOriginalProc.load(std::memory_order_acquire) && gActiveCallbacks.load(std::memory_order_acquire)) return;

    auto const original = reinterpret_cast<WNDPROC>(GetWindowLongPtrW(window, GWLP_WNDPROC));
    if (!original || original == &cursorWndProc) return;
    // Published before the swap: the window thread can call the new proc immediately.
    gCursorOriginalProc.store(original, std::memory_order_release);
    SetLastError(0);
    auto const previous = SetWindowLongPtrW(window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&cursorWndProc));
    if (!previous && GetLastError() != 0) return;
    if (previous) gCursorOriginalProc.store(reinterpret_cast<WNDPROC>(previous), std::memory_order_release);
    gCursorWindow.store(window, std::memory_order_release);
}

[[nodiscard]] bool removeCursorProc(HWND destroyingWindow) {
    std::scoped_lock lock(gCursorProcMutex);
    HWND const       window = gCursorWindow.load(std::memory_order_acquire);
    if (destroyingWindow) {
        if (window != destroyingWindow) return true;
        // A render frame can race the original WM_DESTROY handler before it disables input.
        gDestroyingCursorWindow = destroyingWindow;
    }
    if (!window || !IsWindow(window)) {
        gCursorWindow.store(nullptr, std::memory_order_release);
        return true;
    }
    // Another subclass on top still calls us; we stay in its chain as a pass-through.
    if (GetWindowLongPtrW(window, GWLP_WNDPROC) != reinterpret_cast<LONG_PTR>(&cursorWndProc)) {
        playback::log::error(game::activeContext(), "Cannot detach replay mouse WndProc: it is not the top subclass; retaining pass-through");
        return false;
    }
    SetLastError(0);
    auto const previous = SetWindowLongPtrW(
        window,
        GWLP_WNDPROC,
        reinterpret_cast<LONG_PTR>(gCursorOriginalProc.load(std::memory_order_acquire))
    );
    if (!previous) {
        if (auto const error = GetLastError(); error != 0) {
            playback::log::error(game::activeContext(), "Cannot restore replay mouse WndProc (Win32 error {}); retaining pass-through", error);
            return false;
        }
    }
    gCursorWindow.store(nullptr, std::memory_order_release);
    return true;
}

void publishUiCursor(int cursor) {
    if (gUiCursor.exchange(cursor, std::memory_order_acq_rel) == cursor) return;
    if (HWND const window = gCursorWindow.load(std::memory_order_acquire)) {
        PostMessageW(window, applyCursorMessage(), 0, 0);
    }
}

void setMouseOwner(MouseOwner owner) {
    auto const previous = gMouseOwner.load(std::memory_order_acquire);
    input::setGameInputCaptured(owner == MouseOwner::GameCaptured);
    gMouseOwner.store(owner, std::memory_order_release);
    if (previous != owner) {
        playback::log::debug(game::activeContext(), "Replay mouse owner changed ({} -> {})", mouseOwnerName(previous), mouseOwnerName(owner));
    }
}

bool isCurrentProcessForeground(HWND* window = nullptr) {
    HWND const foreground = GetForegroundWindow();
    DWORD      processId{};
    if (foreground) GetWindowThreadProcessId(foreground, &processId);
    bool const focused = foreground && processId == GetCurrentProcessId();
    if (window) *window = focused ? foreground : nullptr;
    return focused;
}

bool isGameViewportPoint(float x, float y) {
    std::scoped_lock lock(gGameViewportMutex);
    return gGameViewportRegion.contains(x, y);
}

int getImGuiMouseButton(char action) {
    switch (action) {
    case MouseAction::ActionLeft:
        return ImGuiMouseButton_Left;
    case MouseAction::ActionRight:
        return ImGuiMouseButton_Right;
    case MouseAction::ActionMiddle:
        return ImGuiMouseButton_Middle;
    case MouseAction::ActionX1:
        return 3;
    case MouseAction::ActionX2:
        return 4;
    default:
        return -1;
    }
}

void queueEventLocked(QueuedEvent event) {
    if (gQueuedEvents.size() >= MaxQueuedEvents) gQueuedEvents.erase(gQueuedEvents.begin());
    gQueuedEvents.emplace_back(event);
}

bool queryUiCursorPosition(float& x, float& y) {
    HWND window{};
    if (!isCurrentProcessForeground(&window)) return false;

    POINT screenPosition{};
    if (!GetCursorPos(&screenPosition)) return false;
    POINT clientPosition = screenPosition;
    if (!ScreenToClient(window, &clientPosition)) return false;

    x = static_cast<float>(clientPosition.x) * gInputScaleX.load(std::memory_order_relaxed);
    y = static_cast<float>(clientPosition.y) * gInputScaleY.load(std::memory_order_relaxed);
    return true;
}

void handleMouseInput(ll::event::MouseInputEvent& event) {
    ActiveCallback callback;
    bool const     exportActive = exporting::isExportActivityActive();
    bool const     uiActive     = replayUiOwnsMouse();
    bool const     intercept    = exportActive || (uiActive && !gNativeMenuOpen.load(std::memory_order_acquire));
    char const     action       = event.actionButtonId();
    int const      button       = getImGuiMouseButton(action);
    if (!intercept && button < 0) return;

    bool const blockGameInput = exportActive || gBlockGameMouseInput.load(std::memory_order_acquire);
    bool const captured       = intercept && gMouseOwner.load(std::memory_order_acquire) == MouseOwner::GameCaptured;
    bool const touchMode =
        intercept
        && core::ui::globalInputModeTracker().capabilities().primaryPointer == core::ui::PrimaryPointer::Touch;
    if (captured && (touchMode || blockGameInput)) gReleaseRequested.store(true, std::memory_order_release);

    // Observe native presses too: opening or closing the browser can happen between feeds.
    if (button >= 0) {
        bool const down = event.buttonData() != MouseAction::DataUp;
        bool const left = button == ImGuiMouseButton_Left;
        float      x{}, y{};
        bool const requestCapture = intercept && !captured && left && down && !blockGameInput && !touchMode
                                 && !gPopupOpen.load(std::memory_order_acquire)
                                 && !gThirdPersonOrbitMode.load(std::memory_order_acquire)
                                 && queryUiCursorPosition(x, y) && isGameViewportPoint(x, y);

        std::scoped_lock lock(gQueuedEventsMutex);
        if (!gInstalled.load(std::memory_order_acquire)) return;
        if (intercept && left) {
            gLeftMouseDown.store(down, std::memory_order_release);
            if (!down || touchMode) gCaptureRequested.store(false, std::memory_order_release);
            if (!down && captured) gReleaseRequested.store(true, std::memory_order_release);
        }
        if (requestCapture) {
            gCaptureRequestX.store(x, std::memory_order_relaxed);
            gCaptureRequestY.store(y, std::memory_order_relaxed);
            gCaptureRequested.store(true, std::memory_order_release);
        }

        auto current = MouseButtonRoute::Game;
        if (intercept && (!captured || blockGameInput)) {
            current = captured || requestCapture || !uiActive ? MouseButtonRoute::Consume : MouseButtonRoute::Overlay;
        }
        auto const route = gMouseButtons.route(button, down, current);
        if (route == MouseButtonRoute::Game) return;
        if (route == MouseButtonRoute::Overlay && (!down || replayUiOwnsMouse())) {
            queueEventLocked({QueuedEventType::Button, 0.0f, 0.0f, button, down});
        }
        event.cancel();
        return;
    }

    if (captured) {
        if (blockGameInput) event.cancel();
        return;
    }
    if (action == MouseAction::ActionWheel) {
        float wheel = static_cast<float>(event.buttonData());
        if (wheel == 0.0f) wheel = static_cast<float>(event.dy());
        std::scoped_lock lock(gQueuedEventsMutex);
        if (wheel != 0.0f && replayUiOwnsMouse()) {
            queueEventLocked({QueuedEventType::Wheel, 0.0f, wheel > 0.0f ? 1.0f : -1.0f});
        }
    }
    event.cancel();
}

void handleKeyInput(ll::event::KeyInputEvent& event) {
    ActiveCallback callback;
    bool const     exportActive   = exporting::isExportActivityActive();
    bool const     nativeMenuOpen = gNativeMenuOpen.load(std::memory_order_acquire);
    bool const     isEscape       = event.keyCode() == Keyboard::Escape;
    if (!replayUiOwnsMouse() && !exportActive) {
        if (event.keyCode() == Keyboard::F1 && !nativeMenuOpen) {
            if (!input::routeKeyEvent(event.keyCode(), event.isDown())) event.cancel();
        }
        return;
    }
    if (nativeMenuOpen && !exportActive) return;

    if (event.isDown()) {
        core::ui::globalInputModeTracker().onKeyboardKey(monotonicNowMs());
    }

    bool const topLayerBlocksGame = exportActive || gBlockGameMouseInput.load(std::memory_order_acquire)
                                 || gPopupOpen.load(std::memory_order_acquire)
                                 || (input::isUiKeyboardCaptured() && !input::isGameInputCaptured());
    if ((input::isUiVisible() || exportActive) && topLayerBlocksGame) {
        if (input::isGameInputCaptured() && isEscape && event.isDown()) {
            gReleaseRequested.store(true, std::memory_order_release);
        }
        if (!input::routeKeyEvent(event.keyCode(), event.isDown(), true) || (exportActive && isEscape)) {
            event.cancel();
        }
        return;
    }

    if (input::isUiVisible() && input::isGameInputCaptured() && isEscape && event.isDown()) {
        gReleaseRequested.store(true, std::memory_order_release);
    }

    if (!input::routeKeyEvent(event.keyCode(), event.isDown())) event.cancel();
}

void discardInactiveUiEvents() {
    std::scoped_lock lock(gQueuedEventsMutex);
    // Hidden frames must keep releases for ImGui's next frame, including a late Back release.
    std::erase_if(gQueuedEvents, [](QueuedEvent const& e) { return e.type != QueuedEventType::Button || e.down; });
}

void resetOwnershipRequests() {
    gPopupOpen.store(false, std::memory_order_release);
    gBlockGameMouseInput.store(false, std::memory_order_release);
    gThirdPersonOrbitMode.store(false, std::memory_order_release);
    gCaptureRequested.store(false, std::memory_order_release);
    gReleaseRequested.store(false, std::memory_order_release);
    gLeftMouseDown.store(false, std::memory_order_release);
}

void removeListeners() {
    auto& eventBus = ll::event::EventBus::getInstance();
    if (gMouseInputListener) {
        eventBus.removeListener(gMouseInputListener);
        gMouseInputListener.reset();
    }
    if (gKeyInputListener) {
        eventBus.removeListener(gKeyInputListener);
        gKeyInputListener.reset();
    }
}

bool waitForCallbacks() {
    std::unique_lock lock(gActiveCallbacksMutex);
    return gActiveCallbacksChanged.wait_for(lock, CallbackDrainTimeout, [] {
        return gActiveCallbacks.load(std::memory_order_acquire) == 0;
    });
}

} // namespace

// Defined here until hoisted to WindowsReplayMouseHook.h (header outside this edit scope).
bool postSyntheticPauseEscape() noexcept {
    std::scoped_lock lock(gCursorProcMutex);
    HWND const       window     = gCursorWindow.load(std::memory_order_acquire);
    bool const       destroying = window && window == gDestroyingCursorWindow;
    if (destroying || !replayUiOwnsMouse()) return false;
    if (exporting::isExportActivityActive() || gNativeMenuOpen.load(std::memory_order_acquire)) return false;
    gReleaseRequested.store(true, std::memory_order_release);
    exporting::requestNativePauseMenuOpen();
    return true;
}

void resetSyntheticPauseEscape() noexcept { exporting::clearAllowNextPauseMenu(); }

bool hookReplayMouse(bool enable) {
    static bool grabHookInstalled{};
    if (enable) {
        if (gInstalled.load(std::memory_order_acquire) && gMouseInputListener && gKeyInputListener
            && grabHookInstalled) {
            return true;
        }

        gInstalled.store(false, std::memory_order_release);
        if (!grabHookInstalled) grabHookInstalled = ReplayMouseGrabHook::hook() == 0;
        auto& eventBus = ll::event::EventBus::getInstance();
        gMouseInputListener =
            eventBus.emplaceListener<ll::event::MouseInputEvent>(&handleMouseInput, ll::event::EventPriority::Highest);
        gKeyInputListener =
            eventBus.emplaceListener<ll::event::KeyInputEvent>(&handleKeyInput, ll::event::EventPriority::Highest);
        if (grabHookInstalled && gMouseInputListener && gKeyInputListener) {
            gInstalled.store(true, std::memory_order_release);
            return true;
        }

        removeListeners();
        if (grabHookInstalled && ReplayMouseGrabHook::unhook()) grabHookInstalled = false;
        input::resetInputState();
        return false;
    }

    gInstalled.store(false, std::memory_order_release);
    gInputActive.store(false, std::memory_order_release);
    publishUiCursor(ImGuiMouseCursor_Arrow);
    bool const cursorRemoved = removeCursorProc();
    setMouseOwner(MouseOwner::Inactive);
    resetOwnershipRequests();
    resetSyntheticPauseEscape();
    resetMouseButtons();
    resetTouchAndKeyboardState();
    if (gCallbackDepth != 0) {
        playback::log::error(game::activeContext(), "Cannot drain replay input callbacks from inside a callback (depth={})", gCallbackDepth);
        return false;
    }
    removeListeners();
    bool const drained = waitForCallbacks();
    if (!drained) {
        playback::log::error(
            game::activeContext(),
            "Timed out draining replay input callbacks after {}s (active={})",
            CallbackDrainTimeout.count(),
            gActiveCallbacks.load(std::memory_order_acquire)
        );
    }
    if (grabHookInstalled && ReplayMouseGrabHook::unhook()) grabHookInstalled = false;
    if (grabHookInstalled) playback::log::error(game::activeContext(), "Failed to remove ReplayMouseGrabHook (ClientInstance::grabMouse)");
    gNativeMenuOpen.store(false, std::memory_order_release);
    gCachedDpiWindow.store(nullptr, std::memory_order_release);
    gCachedDpiScale.store(1.0f, std::memory_order_release);
    {
        std::scoped_lock lock(gOwnershipMutex);
        gLastInWorldNoMenu    = true;
        gCachedClientMenuOpen = false;
    }
    input::resetInputState();
    return cursorRemoved && drained && !grabHookInstalled;
}

// Defined here until hoisted to WindowsReplayMouseHook.h (header outside this edit scope).
void setReplayNativeMenuOpen(bool open) {
    bool const changed = gNativeMenuOpen.exchange(open, std::memory_order_acq_rel) != open;
    if (open && changed) {
        gCaptureRequested.store(false, std::memory_order_release);
        gReleaseRequested.store(true, std::memory_order_release);
        gLeftMouseDown.store(false, std::memory_order_release);
        setReplayGameViewport(0.0f, 0.0f, 0.0f, 0.0f);
        setReplayGameViewportExclusion(0.0f, 0.0f, 0.0f, 0.0f);
        discardInactiveUiEvents();
    }
}

void setReplayMouseInputActive(bool active) {
    active = active && gInstalled.load(std::memory_order_acquire) && gReplayUiActive.load(std::memory_order_acquire);
    gInputActive.store(active, std::memory_order_release);
    if (active) return;

    publishUiCursor(ImGuiMouseCursor_Arrow);
    resetOwnershipRequests();
    gReleaseRequested.store(true, std::memory_order_release);
    input::setGameInputCaptured(false);
    input::setUiKeyboardCaptured(false);
    gFocusKnown.store(false, std::memory_order_release);
    setReplayGameViewport(0.0f, 0.0f, 0.0f, 0.0f);
    discardInactiveUiEvents();
    resetTouchAndKeyboardState();
}

void setReplayUIActive(bool active) {
    gReplayUiActive.store(active, std::memory_order_release);
    if (!active) {
        setReplayMouseInputActive(false);
        input::setUiVisible(false);
    }
}

void setReplayThirdPersonOrbitMode(bool enabled) {
    if (gThirdPersonOrbitMode.exchange(enabled, std::memory_order_acq_rel) != enabled && enabled) {
        gCaptureRequested.store(false, std::memory_order_release);
        gReleaseRequested.store(true, std::memory_order_release);
    }
}

void beginReplayMouseFrame(float displayWidth, float displayHeight, bool blockGameMouseInput) {
    bool const inputWasActive = gInputActive.load(std::memory_order_acquire);
    bool const exportActive   = exporting::isExportActivityActive();
    gBlockGameMouseInput.store(blockGameMouseInput, std::memory_order_release);
    if (blockGameMouseInput || !inputWasActive) {
        setReplayGameViewport(0.0f, 0.0f, 0.0f, 0.0f);
    }
    if (blockGameMouseInput) {
        gCaptureRequested.store(false, std::memory_order_release);
        if (!exportActive) gReleaseRequested.store(true, std::memory_order_release);
        gLeftMouseDown.store(false, std::memory_order_release);
        input::setUiKeyboardCaptured(true);
    }
    setReplayMouseInputActive(true);
    if (!gInputActive.load(std::memory_order_acquire)) return;

    ImGuiIO& io = ImGui::GetIO();

    HWND       foreground{};
    bool const focused         = isCurrentProcessForeground(&foreground);
    bool const focusKnown      = gFocusKnown.load(std::memory_order_acquire);
    bool const reportedFocused = gReportedFocused.load(std::memory_order_acquire);
    if (!focusKnown || focused != reportedFocused) {
        if (focusKnown && !focused) resetMouseButtons();
        if (!focused) input::releaseKeysForFocusLoss();
        io.AddFocusEvent(focused);
        gReportedFocused.store(focused, std::memory_order_release);
        gFocusKnown.store(true, std::memory_order_release);
    }

    HWND const  dpiWindow = (focused && foreground) ? foreground : gCursorWindow.load(std::memory_order_acquire);
    float const dpiScale  = cachedWindowDpiScale(dpiWindow);
    gWindowDpiScale.store(dpiScale, std::memory_order_release);

    core::ui::GestureOutput gesture{};
    {
        std::scoped_lock lock(gGestureMutex);
        gesture = gGestureRecognizer.endFrame(monotonicNowMs(), dpiScale);
    }
    ui::setCurrentGestureOutput(gesture);

    auto const               inputCaps = core::ui::globalInputModeTracker().capabilities();
    float const              uiScale   = ui::calculateReplayUIScale(ui::currentUiScaleTier(), displayHeight);
    core::ui::DisplayMetrics dm{};
    dm.framebufferWidth  = displayWidth;
    dm.framebufferHeight = displayHeight;
    dm.dpiScale          = dpiScale;
    dm.userScale         = uiScale;
    dm.setInputCapabilities(inputCaps);
    dm.preference        = ui::currentLayoutPreference();
    auto const uiMetrics = core::ui::buildUiMetrics(dm, uiScale);
    ui::setCurrentDisplayMetrics(dm);
    ui::setCurrentUiMetrics(uiMetrics);
    ui::metrics::setActiveUiMetrics(uiMetrics);

    if (uiMetrics.isTouch()) {
        io.ConfigFlags |= ImGuiConfigFlags_IsTouchScreen;
    } else {
        io.ConfigFlags &= ~ImGuiConfigFlags_IsTouchScreen;
    }
    ImGui::GetStyle().TouchExtraPadding =
        uiMetrics.isTouch() ? ImVec2(6.0f * dm.effectiveDpi(), 6.0f * dm.effectiveDpi()) : ImVec2(0.0f, 0.0f);
    io.AddMouseSourceEvent(uiMetrics.isTouch() ? ImGuiMouseSource_TouchScreen : ImGuiMouseSource_Mouse);

    if (focused) {
        RECT clientRect{};
        if (GetClientRect(foreground, &clientRect)) {
            float const clientWidth  = static_cast<float>(clientRect.right - clientRect.left);
            float const clientHeight = static_cast<float>(clientRect.bottom - clientRect.top);
            if (clientWidth > 0.0f && clientHeight > 0.0f) {
                float const scaleX = displayWidth / clientWidth;
                float const scaleY = displayHeight / clientHeight;
                float const oldX   = gInputScaleX.exchange(scaleX, std::memory_order_relaxed);
                float const oldY   = gInputScaleY.exchange(scaleY, std::memory_order_relaxed);
                if (std::abs(oldX - scaleX) > 0.001f || std::abs(oldY - scaleY) > 0.001f) {
                    playback::log::debug(game::activeContext(), "Replay mouse input scale changed (scale={}x{})", scaleX, scaleY);
                }
            }
        }
    }

    // Export still needs the cursor: the progress dialog's cancel button is hit-tested against it.
    if (focused && gMouseOwner.load(std::memory_order_acquire) != MouseOwner::GameCaptured) {
        float x{};
        float y{};
        if (queryUiCursorPosition(x, y)) io.AddMousePosEvent(x, y);
    }

    std::vector<QueuedEvent> events;
    bool                     releaseUiButtons{};
    {
        std::scoped_lock lock(gQueuedEventsMutex);
        events.swap(gQueuedEvents);
        releaseUiButtons = std::exchange(gReleaseUiButtons, false);
    }
    if (releaseUiButtons) {
        for (int button = 0; button < ImGuiMouseButton_COUNT; ++button) io.AddMouseButtonEvent(button, false);
    }
    for (auto const& event : events) {
        switch (event.type) {
        case QueuedEventType::Button:
            if (!event.down || !gesture.suppressSinglePointer) {
                io.AddMouseButtonEvent(event.button, event.down);
            }
            break;
        case QueuedEventType::Wheel:
            io.AddMouseWheelEvent(event.x, event.y);
            break;
        }
    }

    if (gMouseOwner.load(std::memory_order_acquire) == MouseOwner::GameCaptured || !focused) {
        for (int button = 0; button < ImGuiMouseButton_COUNT; ++button) io.AddMouseButtonEvent(button, false);
    }
}

void setReplayGameViewport(float left, float top, float right, float bottom) {
    std::scoped_lock lock(gGameViewportMutex);
    gGameViewportRegion.setViewport(left, top, right, bottom);
}

void setReplayGameViewportExclusion(float left, float top, float right, float bottom) {
    std::scoped_lock lock(gGameViewportMutex);
    gGameViewportRegion.setExclusion(left, top, right, bottom);
}

void endReplayMouseFrame(void* window) {
    installCursorProc(static_cast<HWND>(window));
    publishUiCursor(ImGui::GetMouseCursor());

    bool const cursorVisible =
        core::ui::globalInputModeTracker().capabilities().primaryPointer == core::ui::PrimaryPointer::Mouse;
    if (gLastCursorVisible.exchange(cursorVisible, std::memory_order_acq_rel) != cursorVisible) {
        if (HWND const cursorWindow = gCursorWindow.load(std::memory_order_acquire)) {
            PostMessageW(cursorWindow, applyCursorMessage(), 0, 0);
        }
    }

    bool const popupOpen = ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId);
    gPopupOpen.store(popupOpen, std::memory_order_release);
    input::setUiKeyboardCaptured(
        popupOpen || ImGui::GetIO().WantTextInput || (ImGui::IsAnyItemActive() && !input::isGameInputCaptured())
        || gBlockGameMouseInput.load(std::memory_order_acquire)
    );
}

void updateReplayMouseOwnership(ClientInstance& client) {
    std::scoped_lock lock(gOwnershipMutex);

    auto const owner   = gMouseOwner.load(std::memory_order_acquire);
    bool const focused = isCurrentProcessForeground();
    bool const touchMode =
        core::ui::globalInputModeTracker().capabilities().primaryPointer == core::ui::PrimaryPointer::Touch;
    bool const grabbedBefore = client.getMouseGrabbed();
    bool const inputActive = replayUiOwnsMouse();
    bool       clientMenuOpen{};
    if (owner == MouseOwner::GameCaptured) {
        bool const inWorldNoMenu = client.isInWorldAndNotShowingAnyMenuScreens();
        if (inWorldNoMenu) {
            gLastInWorldNoMenu    = true;
            gCachedClientMenuOpen = false;
        } else if (gLastInWorldNoMenu) {
            gLastInWorldNoMenu    = false;
            gCachedClientMenuOpen = true;
        }
        clientMenuOpen = gCachedClientMenuOpen;
    } else {
        gLastInWorldNoMenu    = true;
        gCachedClientMenuOpen = false;
    }
    bool const nativeMenuOpen = gNativeMenuOpen.load(std::memory_order_acquire) || clientMenuOpen;
    if (!inputActive && nativeMenuOpen && owner == MouseOwner::GameCaptured && grabbedBefore) {
        client.releaseMouse();
    }

    core::ui::MouseOwnershipInputs const inputs{
        .inputActive            = inputActive,
        .exportActive           = exporting::isExportActivityActive(),
        .focused                = focused,
        .touchMode              = touchMode,
        .mouseGrabbed           = grabbedBefore,
        .leftMouseDown          = gLeftMouseDown.load(std::memory_order_acquire),
        .captureRequested       = gCaptureRequested.load(std::memory_order_acquire),
        .releaseRequested       = gReleaseRequested.load(std::memory_order_acquire),
        .thirdPersonOrbitMode   = gThirdPersonOrbitMode.load(std::memory_order_acquire),
        .blockGameMouseInput    = gBlockGameMouseInput.load(std::memory_order_acquire),
        .popupOpen              = gPopupOpen.load(std::memory_order_acquire),
        .capturePointInViewport = isGameViewportPoint(
            gCaptureRequestX.load(std::memory_order_relaxed),
            gCaptureRequestY.load(std::memory_order_relaxed)
        ),
        .nativeMenuOpen = nativeMenuOpen,
    };

    auto const decision = core::ui::evaluateMouseOwnership(owner, inputs);

    if (decision.clearCaptureRequest) gCaptureRequested.store(false, std::memory_order_release);
    if (decision.clearReleaseRequest) gReleaseRequested.store(false, std::memory_order_release);
    if (decision.clearLeftMouseDown) gLeftMouseDown.store(false, std::memory_order_release);

    if (decision.releaseMouse && client.getMouseGrabbed()) {
        client.releaseMouse();
    }

    if (decision.requestCaptureAttempt) {
        playback::log::debug(
            game::activeContext(),
            "Replay mouse capture requested (owner={}, grabbedBefore={})",
            mouseOwnerName(owner),
            client.getMouseGrabbed()
        );
        setMouseOwner(MouseOwner::GameCaptured);
        if (decision.grabMouse && !client.getMouseGrabbed()) client.grabMouse();
        if (!client.getMouseGrabbed()) setMouseOwner(MouseOwner::UiReleased);
    } else if (decision.requestReleaseTransition) {
        playback::log::debug(
            game::activeContext(),
            "Replay mouse release requested (owner={}, focused={}, grabbedBefore={})",
            mouseOwnerName(owner),
            focused,
            grabbedBefore
        );
        setMouseOwner(MouseOwner::UiReleased);
    } else {
        setMouseOwner(decision.nextOwner);
    }
}

} // namespace playback::editor::graphics
