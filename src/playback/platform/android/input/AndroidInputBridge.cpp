#include "playback/platform/android/input/AndroidInputBridge.h"

#include "playback/core/ui/HostTypes.h"
#include "playback/core/ui/InputModeTracker.h"
#include "playback/editor/graphics/ReplayMouseHook.h"
#include "playback/editor/graphics/ReplayUILayout.h"
#include "playback/editor/input/EditorInput.h"
#include "playback/editor/input/EditorInputState.h"
#if defined(PLAYBACK_ANDROID_PRELOADER)
#include "playback/platform/android/runtime/AndroidGameRuntime.h"
#endif
#include "playback/utils/Log.h"

#include "imgui.h"

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
#include <dlfcn.h>
#include <jni.h>
#include <pl/Input.hpp>
#include <pl/memory/Hook.hpp>
#endif

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <initializer_list>
#include <string_view>
#include <utility>

namespace playback::platform::android {

namespace {

constexpr size_t   kMaxQueuedTouchEvents    = 512;
constexpr size_t   kMaxQueuedMouseEvents    = 512;
constexpr uint64_t kMouseDedupeWindowMs     = 50;
constexpr float    kMouseTouchMatchRadiusSq = 4.0f; // 2 px squared

// Android MotionEvent masked action codes and mouse constants.
constexpr int kActionDown        = 0;
constexpr int kActionUp          = 1;
constexpr int kActionMove        = 2;
constexpr int kActionCancel      = 3;
constexpr int kActionPointerDown = 5;
constexpr int kActionPointerUp   = 6;
constexpr int kActionScroll      = 8;
constexpr int kSourceMouse       = 0x2002;
constexpr int kToolTypeMouse     = 3;
constexpr int kAxisVScroll       = 9;
constexpr int kAxisHScroll       = 10;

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
constexpr int kKeyCodeT          = 48;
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
constexpr int kKeyCodeSlash      = 76;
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
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count()
    );
}

inline void* loadOrigPtr(void* const& slot) noexcept {
#if defined(__clang__) || defined(__GNUC__)
    return __atomic_load_n(&slot, __ATOMIC_ACQUIRE);
#else
    return slot;
#endif
}

inline void clearOrigPtr(void*& slot) noexcept {
#if defined(__clang__) || defined(__GNUC__)
    __atomic_store_n(&slot, nullptr, __ATOMIC_RELEASE);
#else
    slot = nullptr;
#endif
}

[[nodiscard]] bool isSystemHardwareKey(int keyCode) noexcept {
    return keyCode == kKeyCodeVolumeUp || keyCode == kKeyCodeVolumeDown || keyCode == kKeyCodePower
        || keyCode == kKeyCodeVolumeMute;
}

[[nodiscard]] core::ui::TouchPointerAction androidActionToTouchPointerAction(int maskedAction) noexcept {
    switch (maskedAction) {
    case kActionDown:
        return core::ui::TouchPointerAction::Down;
    case kActionPointerDown:
        return core::ui::TouchPointerAction::PointerDown;
    case kActionMove:
        return core::ui::TouchPointerAction::Move;
    case kActionUp:
        return core::ui::TouchPointerAction::Up;
    case kActionPointerUp:
        return core::ui::TouchPointerAction::PointerUp;
    case kActionCancel:
        return core::ui::TouchPointerAction::Cancel;
    default:
        return core::ui::TouchPointerAction::Other;
    }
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

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
using GameActivityMotionEventFromJavaFn =
    bool (*)(JNIEnv* env, jobject motionEvent, void* outEvent, int32_t pointerCount, int32_t historySize);

void* resolveSymbol(char const* name, std::initializer_list<char const*> fallbackLibs) {
    if (void* sym = ::dlsym(RTLD_DEFAULT, name)) {
        return sym;
    }
    for (char const* libName : fallbackLibs) {
        if (void* handle = ::dlopen(libName, RTLD_NOLOAD | RTLD_NOW)) {
            void* sym = ::dlsym(handle, name);
            ::dlclose(handle);
            if (sym) return sym;
        }
    }
    return nullptr;
}

bool gameActivityMotionEventFromJavaDetour(
    JNIEnv* env,
    jobject motionEvent,
    void*   outEvent,
    int32_t pointerCount,
    int32_t historySize
) {
    return AndroidInputBridge::instance()
        .onGameActivityMotionEventFromJava(env, motionEvent, outEvent, pointerCount, historySize);
}
#endif

thread_local int gInputDepth{};

std::atomic<bool> gEditorConsumesEscape{false};
std::atomic<bool> gBlockNativePause{false};
std::atomic<bool> gNativeMenuOpen{false};

#if defined(PLAYBACK_ANDROID_PRELOADER)
std::atomic<bool> gReplayUiActive{false};
std::atomic<bool> gMouseInputActive{false};
std::atomic<bool> gThirdPersonOrbitMode{false};
#endif

} // namespace

struct AndroidInputBridge::HookOwner {
    std::mutex              dispatchMutex;
    std::condition_variable dispatchChanged;
    std::atomic<unsigned>   activeDetourCalls{0};
    unsigned                activeTrampolineCalls{};
    bool                    unhooking{};
    bool                    hooked{};
    void*                   motionEventTarget{};
    void*                   original{};

    struct Dispatch {
        HookOwner& owner;
        bool       usedTrampoline{};
        void*      fn{};

        explicit Dispatch(HookOwner& hooks, bool motion = false) : owner(hooks) {
            ++owner.activeDetourCalls;
            if (motion) {
                std::unique_lock lock(owner.dispatchMutex);
                // Re-entry must not block an outer call that owns a trampoline lease.
                owner.dispatchChanged.wait(lock, [&] { return !owner.unhooking || gInputDepth > 0; });
                usedTrampoline = owner.hooked;
                if (usedTrampoline) {
                    ++owner.activeTrampolineCalls;
                    fn = loadOrigPtr(owner.original);
                } else {
                    fn = owner.motionEventTarget;
                }
            }
            ++gInputDepth;
        }

        ~Dispatch() {
            --gInputDepth;
            std::lock_guard lock(owner.dispatchMutex);
            bool const      lastLease = usedTrampoline && --owner.activeTrampolineCalls == 0;
            if (--owner.activeDetourCalls == 0 || lastLease) {
                owner.dispatchChanged.notify_all();
            }
        }
    };

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    std::mutex             jniMutex;
    std::atomic<bool>      jniReady{false};
    std::atomic<bool>      jniFailed{false};
    jmethodID              getSource{};
    jmethodID              getActionMasked{};
    jmethodID              getPointerCount{};
    jmethodID              getToolType{};
    jmethodID              getX{};
    jmethodID              getY{};
    jmethodID              getButtonState{};
    jmethodID              getAxisValue{};
#endif
};

AndroidInputBridge::AndroidInputBridge() : mHookOwner(std::make_unique<HookOwner>()) {}

AndroidInputBridge::~AndroidInputBridge() = default;

AndroidInputBridge& AndroidInputBridge::instance() {
    // Preloader input callbacks cannot be unregistered and may outlive mod shutdown.
    static auto* const instance = new AndroidInputBridge;
    return *instance;
}

void AndroidInputBridge::install() {
    if (gInputDepth > 0) {
        return;
    }
    std::lock_guard lock(mInstallMutex);
    if (mUninstallPending) {
        log::error(game::activeContext(), "AndroidInputBridge: refusing install while shutdown is pending");
        return;
    }
    mInstalled.store(true, std::memory_order_release);

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    if (!mCallbacksRegistered.exchange(true, std::memory_order_acq_rel)) {
        pl::input::registerTouchCallback([](pl::input::TouchEvent const& ev) -> bool {
            return AndroidInputBridge::instance().handleTouchFromUiThread(ev.action, ev.pointerId, ev.x, ev.y);
        });
        pl::input::registerKeyCallback([](pl::input::KeyEvent const& ev) -> bool {
            return AndroidInputBridge::instance().handleKeyFromUiThread(ev.keyCode, ev.unicodeChar, ev.isKeyDown);
        });
        pl::input::registerMouseCallback([](pl::input::MouseEvent const& ev) -> bool {
            return AndroidInputBridge::instance().handleMouseFromUiThread(ev.button, ev.isDown);
        });
    }

    if (!mHookOwner->hooked) {
        if (void* sym = resolveSymbol("GameActivityMotionEvent_fromJava", {"libminecraftpe.so"})) {
            std::unique_lock dispatchLock(mHookOwner->dispatchMutex);
            clearOrigPtr(mHookOwner->original);
            auto const result = pl::memory::hook(
                sym,
                reinterpret_cast<pl::memory::FuncPtr>(&gameActivityMotionEventFromJavaDetour),
                &mHookOwner->original,
                pl::memory::HookPriority::Normal
            );
            if (result == 0) {
                mHookOwner->motionEventTarget = sym;
                mHookOwner->hooked            = true;
                if (!loadOrigPtr(mHookOwner->original)) {
                    mUninstallPending = true;
                    mInstalled.store(false);
                    dispatchLock.unlock();
                    log::error(game::activeContext(), "AndroidInputBridge: motion hook installed without an original");
                    (void)uninstallLocked();
                    return;
                }
                dispatchLock.unlock();
                log::info(
                    game::activeContext(),
                    "AndroidInputBridge: hooked GameActivityMotionEvent_fromJava at {}",
                    sym
                );
            } else {
                clearOrigPtr(mHookOwner->original);
                dispatchLock.unlock();
                log::warn(game::activeContext(), "AndroidInputBridge: failed to hook GameActivityMotionEvent_fromJava");
            }
        } else {
            log::warn(
                game::activeContext(),
                "AndroidInputBridge: GameActivityMotionEvent_fromJava symbol not found; mouse hover/wheel fallback only"
            );
        }
    }
#endif
}

bool AndroidInputBridge::uninstall() {
    if (gInputDepth > 0) {
        return false;
    }
    std::lock_guard lock(mInstallMutex);
    return uninstallLocked();
}

bool AndroidInputBridge::uninstallLocked() {
    mUninstallPending = true;
    mInstalled.store(false);
    {
        std::lock_guard lock(mQueueMutex);
        mActivePassthroughPointers.clear();
        playback::editor::input::setGameTouchActive(false);
    }
    mOverlayConsumeAll.store(false, std::memory_order_release);
    mUiVisible.store(false, std::memory_order_release);
    gEditorConsumesEscape.store(false, std::memory_order_release);
    gBlockNativePause.store(false, std::memory_order_release);
    gNativeMenuOpen.store(false, std::memory_order_release);

    auto&            hooks    = *mHookOwner;
    auto const       deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
    std::unique_lock dispatchLock(hooks.dispatchMutex);
    hooks.unhooking = true;
    // PreLoader can retire the trampoline synchronously in unhook.
    bool const idle =
        hooks.dispatchChanged.wait_until(dispatchLock, deadline, [&] { return hooks.activeTrampolineCalls == 0; });
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    if (idle && hooks.hooked) {
        if (pl::memory::unhook(
                hooks.motionEventTarget,
                reinterpret_cast<pl::memory::FuncPtr>(&gameActivityMotionEventFromJavaDetour)
            )) {
            hooks.hooked = false;
            clearOrigPtr(hooks.original);
        }
    }
#endif
    hooks.unhooking = false;
    hooks.dispatchChanged.notify_all();
    if (!idle || hooks.hooked || !hooks.dispatchChanged.wait_until(dispatchLock, deadline, [&] {
            return hooks.activeDetourCalls.load() == 0;
        })) {
        dispatchLock.unlock();
        log::error(
            game::activeContext(),
            "AndroidInputBridge: retaining passthrough state (idle={}, hooked={})",
            idle,
            hooks.hooked
        );
        return false;
    }
    hooks.motionEventTarget = nullptr;
    dispatchLock.unlock();

    {
        std::lock_guard lock(mPointerMutex);
        mPointerTracker.setOverlayHitRects({}, false);
    }
    mHasMousePos.store(false, std::memory_order_release);
    mLastJavaMouseEventMs.store(0, std::memory_order_release);
    mLastJavaMouseConsumed.store(false, std::memory_order_release);
    mSawJavaMouseButtons.store(false, std::memory_order_release);
    mLastJavaMouseButtonMs.store(0, std::memory_order_release);
    mLastJavaMouseButtonMask.store(0, std::memory_order_release);
    mLastFallbackMouseButtonMs.store(0, std::memory_order_release);
    mLastFallbackMouseButtonMask.store(0, std::memory_order_release);
    mActiveMouseOverlayButtons.store(0, std::memory_order_release);
    mOverlayMouseButtonMask.store(0, std::memory_order_release);
    mCoordScaleX.store(1.0f, std::memory_order_release);
    mCoordScaleY.store(1.0f, std::memory_order_release);

    clearQueuesAndPointers();
    mUninstallPending = false;
    return true;
}

bool AndroidInputBridge::isInstalled() const noexcept { return mInstalled.load(std::memory_order_acquire); }

bool AndroidInputBridge::hasRetainedState() const noexcept {
    return isInstalled() || mUninstallPending.load(std::memory_order_acquire);
}

void AndroidInputBridge::setOverlayHitRects(std::span<core::ui::RectF const> rects, bool consumeAll) {
    {
        std::lock_guard lock(mPointerMutex);
        mPointerTracker.setOverlayHitRects(rects, consumeAll);
    }
    mOverlayConsumeAll.store(consumeAll, std::memory_order_release);
}

void AndroidInputBridge::setOverlayPassthroughExclusions(std::span<core::ui::RectF const> rects) {
    std::lock_guard lock(mPointerMutex);
    mPointerTracker.setPassthroughExclusionRects(std::vector<core::ui::RectF>(rects.begin(), rects.end()));
}

void AndroidInputBridge::setSoftKeyboardActive(bool active) noexcept {
    mSoftKeyboardLastActiveMs.store(monotonicNowMs(), std::memory_order_release);
    mSoftKeyboardActive.store(active, std::memory_order_release);
}

void AndroidInputBridge::setCoordinateScale(float scaleX, float scaleY) noexcept {
    auto const sanitize = [](float v) noexcept {
        if (!std::isfinite(v) || v <= 0.0f) {
            return 1.0f;
        }
        return std::clamp(v, 0.05f, 20.0f);
    };
    mCoordScaleX.store(sanitize(scaleX), std::memory_order_release);
    mCoordScaleY.store(sanitize(scaleY), std::memory_order_release);
}

bool AndroidInputBridge::overlayConsumeAll() const noexcept {
    return mOverlayConsumeAll.load(std::memory_order_acquire);
}

uint64_t AndroidInputBridge::touchEventCount() const noexcept {
    return mTouchEventCount.load(std::memory_order_relaxed);
}

uint64_t AndroidInputBridge::keyEventCount() const noexcept { return mKeyEventCount.load(std::memory_order_relaxed); }

bool AndroidInputBridge::hitTestOverlay(float x, float y) const noexcept {
    std::lock_guard lock(mPointerMutex);
    if (mPointerTracker.isInPassthroughExclusion(x, y)) {
        return false;
    }
    return mPointerTracker.hitTestOverlay(x, y);
}

bool AndroidInputBridge::isInPassthroughExclusion(float x, float y) const noexcept {
    std::lock_guard lock(mPointerMutex);
    return mPointerTracker.isInPassthroughExclusion(x, y);
}

bool AndroidInputBridge::clearCapturedPointers() noexcept {
    std::lock_guard lock(mPointerMutex);
    return mPointerTracker.clearCaptured();
}

bool AndroidInputBridge::ensureMotionEventJni(void* envPtr) {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    if (!mHookOwner) {
        return false;
    }
    if (mHookOwner->jniReady.load(std::memory_order_acquire)) {
        return true;
    }
    if (mHookOwner->jniFailed.load(std::memory_order_acquire)) {
        return false;
    }

    JNIEnv* env = static_cast<JNIEnv*>(envPtr);
    if (!env) {
        return false;
    }

    std::lock_guard lock(mHookOwner->jniMutex);
    if (mHookOwner->jniReady.load(std::memory_order_acquire)) {
        return true;
    }
    if (mHookOwner->jniFailed.load(std::memory_order_acquire)) {
        return false;
    }

    jclass motionEventCls = env->FindClass("android/view/MotionEvent");
    if (!motionEventCls || env->ExceptionCheck()) {
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        }
        if (motionEventCls) {
            env->DeleteLocalRef(motionEventCls);
        }
        mHookOwner->jniFailed.store(true, std::memory_order_release);
        return false;
    }

    jmethodID getSource       = env->GetMethodID(motionEventCls, "getSource", "()I");
    jmethodID getActionMasked = env->GetMethodID(motionEventCls, "getActionMasked", "()I");
    jmethodID getPointerCount = env->GetMethodID(motionEventCls, "getPointerCount", "()I");
    jmethodID getToolType     = env->GetMethodID(motionEventCls, "getToolType", "(I)I");
    jmethodID getX            = env->GetMethodID(motionEventCls, "getX", "()F");
    jmethodID getY            = env->GetMethodID(motionEventCls, "getY", "()F");
    jmethodID getButtonState  = env->GetMethodID(motionEventCls, "getButtonState", "()I");
    jmethodID getAxisValue    = env->GetMethodID(motionEventCls, "getAxisValue", "(I)F");

    bool const ok = !env->ExceptionCheck() && getSource && getActionMasked && getPointerCount && getToolType && getX
                 && getY && getButtonState && getAxisValue;
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
    }
    env->DeleteLocalRef(motionEventCls);

    if (!ok) {
        mHookOwner->jniFailed.store(true, std::memory_order_release);
        return false;
    }

    mHookOwner->getSource       = getSource;
    mHookOwner->getActionMasked = getActionMasked;
    mHookOwner->getPointerCount = getPointerCount;
    mHookOwner->getToolType     = getToolType;
    mHookOwner->getX            = getX;
    mHookOwner->getY            = getY;
    mHookOwner->getButtonState  = getButtonState;
    mHookOwner->getAxisValue    = getAxisValue;
    mHookOwner->jniReady.store(true, std::memory_order_release);
    return true;
#else
    (void)envPtr;
    return false;
#endif
}

void AndroidInputBridge::inspectJavaMouseMotionEvent(void* envPtr, void* motionEventPtr) {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    JNIEnv* env         = static_cast<JNIEnv*>(envPtr);
    jobject motionEvent = static_cast<jobject>(motionEventPtr);
    if (!env || !motionEvent || env->ExceptionCheck() || !ensureMotionEventJni(envPtr)) {
        return;
    }

    jint const source = env->CallIntMethod(motionEvent, mHookOwner->getSource);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return;
    }
    jint const pointerCount = env->CallIntMethod(motionEvent, mHookOwner->getPointerCount);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return;
    }
    jint toolType0 = 0;
    if (pointerCount > 0) {
        toolType0 = env->CallIntMethod(motionEvent, mHookOwner->getToolType, static_cast<jint>(0));
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            return;
        }
    }

    bool const isMouse = ((source & kSourceMouse) == kSourceMouse) || (pointerCount > 0 && toolType0 == kToolTypeMouse);
    if (!isMouse || pointerCount <= 0) {
        return;
    }

    jint const   actionMasked = env->CallIntMethod(motionEvent, mHookOwner->getActionMasked);
    jfloat const rawX         = env->CallFloatMethod(motionEvent, mHookOwner->getX);
    jfloat const rawY         = env->CallFloatMethod(motionEvent, mHookOwner->getY);
    jint const   buttonState  = env->CallIntMethod(motionEvent, mHookOwner->getButtonState);
    jfloat       vScroll      = 0.0f;
    jfloat       hScroll      = 0.0f;
    if (actionMasked == kActionScroll) {
        vScroll = env->CallFloatMethod(motionEvent, mHookOwner->getAxisValue, static_cast<jint>(kAxisVScroll));
        hScroll = env->CallFloatMethod(motionEvent, mHookOwner->getAxisValue, static_cast<jint>(kAxisHScroll));
    }
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return;
    }

    float const    x     = static_cast<float>(rawX) * mCoordScaleX.load(std::memory_order_relaxed);
    float const    y     = static_cast<float>(rawY) * mCoordScaleY.load(std::memory_order_relaxed);
    uint64_t const nowMs = monotonicNowMs();
    mLastMouseX.store(x, std::memory_order_relaxed);
    mLastMouseY.store(y, std::memory_order_relaxed);
    mHasMousePos.store(true, std::memory_order_release);
    mLastJavaMouseEventMs.store(nowMs, std::memory_order_release);

    int const  buttonMask           = (actionMasked == kActionCancel) ? 0 : (static_cast<int>(buttonState) & 0x7);
    int const  prevButtons          = mOverlayMouseButtonMask.load(std::memory_order_acquire);
    int const  activeOverlayButtons = mActiveMouseOverlayButtons.load(std::memory_order_acquire);
    bool const inExclusion          = isInPassthroughExclusion(x, y);
    bool const consumeAll           = !inExclusion && mOverlayConsumeAll.load(std::memory_order_acquire);
    bool const overOverlay          = !inExclusion && hitTestOverlay(x, y);
    bool const consume =
        consumeAll || overOverlay || (activeOverlayButtons != 0) || (prevButtons != 0 && buttonMask == 0);

    mLastJavaMouseConsumed.store(consume, std::memory_order_release);
    if (!consume) {
        if (prevButtons != 0) {
            std::lock_guard lock(mQueueMutex);
            for (int btn = 0; btn < 3; ++btn) {
                if ((prevButtons & (1 << btn)) != 0 && mMouseQueue.size() < kMaxQueuedMouseEvents) {
                    QueuedMouse rel{};
                    rel.hasButton = true;
                    rel.button    = btn;
                    rel.down      = false;
                    rel.timeMs    = nowMs;
                    mMouseQueue.push_back(rel);
                }
            }
            mOverlayMouseButtonMask.store(0, std::memory_order_release);
        }
        mActiveMouseOverlayButtons.store(0, std::memory_order_release);
        return;
    }

    mActiveMouseOverlayButtons.store(consumeAll ? 0 : buttonMask, std::memory_order_release);

    mSawJavaMouseButtons.store(true, std::memory_order_release);
    int const prevJavaBtns = mLastJavaMouseButtonMask.exchange(buttonMask, std::memory_order_acq_rel);
    if (prevJavaBtns != buttonMask) {
        mLastJavaMouseButtonMs.store(nowMs, std::memory_order_release);
    }

    int const      fallbackMask   = mLastFallbackMouseButtonMask.load(std::memory_order_acquire);
    uint64_t const fallbackMs     = mLastFallbackMouseButtonMs.load(std::memory_order_acquire);
    bool const     recentFallback = (nowMs >= fallbackMs) && ((nowMs - fallbackMs) <= kMouseDedupeWindowMs);

    std::lock_guard lock(mQueueMutex);
    if (!mMouseQueue.empty() && mMouseQueue.back().hasPos && !mMouseQueue.back().hasButton
        && mMouseQueue.back().scrollX == 0.0f && mMouseQueue.back().scrollY == 0.0f) {
        mMouseQueue.back().x      = x;
        mMouseQueue.back().y      = y;
        mMouseQueue.back().timeMs = nowMs;
    } else if (mMouseQueue.size() < kMaxQueuedMouseEvents) {
        QueuedMouse posEv{};
        posEv.hasPos = true;
        posEv.x      = x;
        posEv.y      = y;
        posEv.timeMs = nowMs;
        mMouseQueue.push_back(posEv);
    }

    for (int btn = 0; btn < 3; ++btn) {
        bool const wasDown = (prevButtons & (1 << btn)) != 0;
        bool const isDown  = (buttonMask & (1 << btn)) != 0;
        if (wasDown != isDown) {
            bool const fallbackAlreadyEmitted = recentFallback && (((fallbackMask >> btn) & 1) == (isDown ? 1 : 0));
            if (!fallbackAlreadyEmitted && mMouseQueue.size() < kMaxQueuedMouseEvents) {
                QueuedMouse btnEv{};
                btnEv.hasPos    = true;
                btnEv.x         = x;
                btnEv.y         = y;
                btnEv.hasButton = true;
                btnEv.button    = btn;
                btnEv.down      = isDown;
                btnEv.timeMs    = nowMs;
                mMouseQueue.push_back(btnEv);
            }
        }
    }
    mOverlayMouseButtonMask.store(buttonMask, std::memory_order_release);

    if (actionMasked == kActionScroll && (hScroll != 0.0f || vScroll != 0.0f)
        && mMouseQueue.size() < kMaxQueuedMouseEvents) {
        QueuedMouse wheelEv{};
        wheelEv.hasPos  = true;
        wheelEv.x       = x;
        wheelEv.y       = y;
        wheelEv.scrollX = hScroll;
        wheelEv.scrollY = vScroll;
        wheelEv.timeMs  = nowMs;
        mMouseQueue.push_back(wheelEv);
    }
#else
    (void)envPtr;
    (void)motionEventPtr;
#endif
}

bool AndroidInputBridge::onGameActivityMotionEventFromJava(
    void*   env,
    void*   motionEvent,
    void*   outEvent,
    int32_t pointerCount,
    int32_t historySize
) {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    HookOwner::Dispatch dispatch(*mHookOwner, true);
    if (dispatch.usedTrampoline && mInstalled.load() && env != nullptr && motionEvent != nullptr) {
        inspectJavaMouseMotionEvent(env, motionEvent);
    }
    auto orig = reinterpret_cast<GameActivityMotionEventFromJavaFn>(dispatch.fn);
    return orig
             ? orig(static_cast<JNIEnv*>(env), static_cast<jobject>(motionEvent), outEvent, pointerCount, historySize)
             : false;
#else
    (void)env;
    (void)motionEvent;
    (void)outEvent;
    (void)pointerCount;
    (void)historySize;
    return false;
#endif
}

bool AndroidInputBridge::handleTouchFromUiThread(int action, int pointerId, float x, float y) {
    HookOwner::Dispatch dispatch(*mHookOwner);
    if (!mInstalled.load()) {
        return false;
    }

    x *= mCoordScaleX.load(std::memory_order_relaxed);
    y *= mCoordScaleY.load(std::memory_order_relaxed);

    uint64_t const nowMs        = monotonicNowMs();
    int const      maskedAction = action & 0xFF;
    if (maskedAction != kActionCancel && mHasMousePos.load(std::memory_order_acquire)) {
        uint64_t const lastMouseMs = mLastJavaMouseEventMs.load(std::memory_order_acquire);
        if (nowMs >= lastMouseMs && (nowMs - lastMouseMs) <= kMouseDedupeWindowMs) {
            float const dx = x - mLastMouseX.load(std::memory_order_relaxed);
            float const dy = y - mLastMouseY.load(std::memory_order_relaxed);
            if ((dx * dx + dy * dy) <= kMouseTouchMatchRadiusSq) {
                bool const inExclusion = isInPassthroughExclusion(x, y);
                return (!inExclusion && (mOverlayConsumeAll.load(std::memory_order_acquire) || hitTestOverlay(x, y)))
                    || (mActiveMouseOverlayButtons.load(std::memory_order_acquire) != 0)
                    || (!inExclusion && mLastJavaMouseConsumed.load(std::memory_order_acquire));
            }
        }
    }

    mTouchEventCount.fetch_add(1, std::memory_order_relaxed);

    bool consume = false;
    {
        std::lock_guard lock(mPointerMutex);
        consume = mPointerTracker.routeTouch(androidActionToTouchPointerAction(maskedAction), pointerId, x, y);
    }

    std::lock_guard lock(mQueueMutex);
    if (!mInstalled.load()) return false;
    auto const      enqueue = [&](std::vector<QueuedTouch>& queue) {
        if (queue.size() >= kMaxQueuedTouchEvents) {
            if (maskedAction != kActionCancel) return;
            queue.pop_back();
        }
        queue.push_back(QueuedTouch{action, pointerId, x, y, nowMs});
    };
    if (maskedAction == kActionCancel) {
        // routeTouch cleared all captures; both recognizers must see the end of the stream.
        mActivePassthroughPointers.clear();
        playback::editor::input::setGameTouchActive(false);
        enqueue(mTouchQueue);
        enqueue(mPassthroughTouchQueue);
    } else if (consume) {
        enqueue(mTouchQueue);
    } else {
        auto& pointers = mActivePassthroughPointers;
        if (maskedAction == kActionDown || maskedAction == kActionPointerDown) {
            if (std::find(pointers.begin(), pointers.end(), pointerId) == pointers.end()) pointers.push_back(pointerId);
            playback::editor::input::setGameTouchActive(true);
            playback::editor::input::noteGameTouchDown();
        } else if (maskedAction == kActionUp || maskedAction == kActionPointerUp) {
            std::erase(pointers, pointerId);
            playback::editor::input::setGameTouchActive(!pointers.empty());
        }
        enqueue(mPassthroughTouchQueue);
    }
    return consume;
}

bool AndroidInputBridge::handleKeyFromUiThread(int keyCode, uint32_t unicodeChar, bool down) {
    HookOwner::Dispatch dispatch(*mHookOwner);
    if (!mInstalled.load()) {
        return false;
    }
    mKeyEventCount.fetch_add(1, std::memory_order_relaxed);

    if (isSystemHardwareKey(keyCode)) {
        return false;
    }

    return !routeKeyEvent(static_cast<uint32_t>(keyCode), down, unicodeChar, false);
}

bool AndroidInputBridge::handleMouseFromUiThread(int button, bool down) {
    HookOwner::Dispatch dispatch(*mHookOwner);
    if (!mInstalled.load()) {
        return false;
    }

    bool const  hasPos         = mHasMousePos.load(std::memory_order_acquire);
    float const lastX          = mLastMouseX.load(std::memory_order_relaxed);
    float const lastY          = mLastMouseY.load(std::memory_order_relaxed);
    bool const  inExclusion    = hasPos && isInPassthroughExclusion(lastX, lastY);
    bool const  overlayVisible = !inExclusion && mOverlayConsumeAll.load(std::memory_order_acquire);
    bool const  overlayActive  = (!inExclusion && hasPos && hitTestOverlay(lastX, lastY))
                            || (mActiveMouseOverlayButtons.load(std::memory_order_acquire) != 0);
#if defined(PLAYBACK_ANDROID_PRELOADER)
    bool const uiHandlesMouse =
        overlayVisible || overlayActive
        || (playback::editor::input::isUiVisible() && !playback::editor::input::isGameInputCaptured());
#else
    bool const uiHandlesMouse = overlayVisible || overlayActive;
#endif
    if (!uiHandlesMouse) {
        return false;
    }

    uint64_t const nowMs = monotonicNowMs();
    if (button >= 0 && button < 3) {
        uint64_t const lastJavaBtnMs = mLastJavaMouseButtonMs.load(std::memory_order_acquire);
        int const      lastJavaBtns  = mLastJavaMouseButtonMask.load(std::memory_order_acquire);
        bool const     bitMatches    = ((lastJavaBtns >> button) & 1) == (down ? 1 : 0);
        if (mSawJavaMouseButtons.load(std::memory_order_acquire) && nowMs >= lastJavaBtnMs
            && (nowMs - lastJavaBtnMs) <= kMouseDedupeWindowMs && bitMatches) {
            return true;
        }
        int const prevMask = mLastFallbackMouseButtonMask.load(std::memory_order_acquire);
        int const nextMask = down ? (prevMask | (1 << button)) : (prevMask & ~(1 << button));
        mLastFallbackMouseButtonMask.store(nextMask, std::memory_order_release);
        mLastFallbackMouseButtonMs.store(nowMs, std::memory_order_release);
    }

    QueuedMouse ev{};
    ev.hasPos    = hasPos;
    ev.x         = lastX;
    ev.y         = lastY;
    ev.hasButton = true;
    ev.button    = button;
    ev.down      = down;
    ev.timeMs    = nowMs;

    std::lock_guard lock(mQueueMutex);
    if (mMouseQueue.size() < kMaxQueuedMouseEvents) {
        mMouseQueue.push_back(ev);
    }
    return true;
}

void AndroidInputBridge::enqueueKey(int keyCode, uint32_t unicodeChar, bool down) {
    core::ui::KeyRouteContext ctx{};
    ctx.forceUi = true;
    std::lock_guard lock(mQueueMutex);
    (void)mKeyRouter.routeKey(static_cast<uint32_t>(keyCode), down, unicodeChar, ctx);
}

void setKeyRouteFlags(bool editorConsumesEscape, bool blockNativePause, bool nativeMenuOpen) noexcept {
    gEditorConsumesEscape.store(editorConsumesEscape, std::memory_order_release);
    gBlockNativePause.store(blockNativePause, std::memory_order_release);
    gNativeMenuOpen.store(nativeMenuOpen, std::memory_order_release);
}

bool AndroidInputBridge::routeKeyEvent(uint32_t keyCode, bool down, uint32_t unicodeChar, bool forceUi) {
    bool const                consumeAll = mOverlayConsumeAll.load(std::memory_order_acquire);
    core::ui::KeyRouteContext ctx{};
    ctx.forceUi              = forceUi || consumeAll;
    ctx.allowPassthroughKeys = !consumeAll;
    ctx.uiVisible            = consumeAll || mUiVisible.load(std::memory_order_acquire);
    ctx.isEditorOwnedEscape =
        (keyCode == static_cast<uint32_t>(kKeyCodeEscape) || keyCode == static_cast<uint32_t>(kKeyCodeBack));
    ctx.editorConsumesEscape = gEditorConsumesEscape.load(std::memory_order_acquire);
    ctx.blockNativePause     = gBlockNativePause.load(std::memory_order_acquire);
    ctx.nativeMenuOpen       = gNativeMenuOpen.load(std::memory_order_acquire);
#if defined(PLAYBACK_ANDROID_PRELOADER)
    ctx.uiVisible          = ctx.uiVisible || playback::editor::input::isUiVisible();
    ctx.gameInputCaptured  = playback::editor::input::isGameInputCaptured();
    ctx.uiKeyboardCaptured = playback::editor::input::isUiKeyboardCaptured();
#endif
    std::lock_guard lock(mQueueMutex);
    bool const      ctrl = mKeyRouter.isPhysicalKeyDown(static_cast<uint32_t>(kKeyCodeCtrlLeft))
                        || mKeyRouter.isPhysicalKeyDown(static_cast<uint32_t>(kKeyCodeCtrlRight));
    bool const      alt  = mKeyRouter.isPhysicalKeyDown(static_cast<uint32_t>(kKeyCodeAltLeft))
                        || mKeyRouter.isPhysicalKeyDown(static_cast<uint32_t>(kKeyCodeAltRight));
    ctx.isChatOrCommandKey =
        !ctrl && !alt
        && (keyCode == static_cast<uint32_t>(kKeyCodeT) || keyCode == static_cast<uint32_t>(kKeyCodeSlash));
    return mKeyRouter.routeKey(keyCode, down, unicodeChar, ctx).deliverToGame;
}

void AndroidInputBridge::onUiVisibleChanged(bool visible) {
    mUiVisible.store(visible, std::memory_order_release);
    if (!visible) {
        std::lock_guard lock(mQueueMutex);
        mKeyRouter.releaseEditorKeys();
    }
}

void AndroidInputBridge::onGameInputCapturedChanged(bool captured) {
    if (captured) {
        std::lock_guard lock(mQueueMutex);
        mKeyRouter.releaseEditorKeys();
    }
}

void AndroidInputBridge::clearQueuesAndPointers() {
    {
        std::lock_guard lock(mQueueMutex);
        mTouchQueue.clear();
        mPassthroughTouchQueue.clear();
        mKeyRouter.reset();
        mMouseQueue.clear();
    }
    (void)clearCapturedPointers();
    mGesture.reset();
    mPassthroughGesture.reset();
    mActivePointers.clear();
    mPrimaryPointerId.reset();
    mParkCursorNextFrame = false;
    mHasDrainedMousePos  = false;
    mLastDrainedMouseX   = 0.0f;
    mLastDrainedMouseY   = 0.0f;
    mCtrlLeftDown        = false;
    mCtrlRightDown       = false;
    mShiftLeftDown       = false;
    mShiftRightDown      = false;
    mAltLeftDown         = false;
    mAltRightDown        = false;
}

void AndroidInputBridge::releaseAllForPause() {
    (void)clearCapturedPointers();
    mActiveMouseOverlayButtons.store(0, std::memory_order_release);
    mLastFallbackMouseButtonMask.store(0, std::memory_order_release);
    int const      heldButtons = mOverlayMouseButtonMask.exchange(0, std::memory_order_acq_rel);
    uint64_t const nowMs       = monotonicNowMs();

    mPendingPointerReset.store(true, std::memory_order_release);

    std::lock_guard lock(mQueueMutex);
    mTouchQueue.clear();
    mPassthroughTouchQueue.clear();
    mActivePassthroughPointers.clear();
    playback::editor::input::setGameTouchActive(false);
    mKeyRouter.onFocusLost();
    mMouseQueue.clear();
    for (int btn = 0; btn < 3; ++btn) {
        if ((heldButtons & (1 << btn)) != 0) {
            QueuedMouse rel{};
            rel.hasButton = true;
            rel.button    = btn;
            rel.down      = false;
            rel.timeMs    = nowMs;
            mMouseQueue.push_back(rel);
        }
    }
    QueuedTouch const cancel{kActionCancel, 0, 0.0f, 0.0f, nowMs};
    mTouchQueue.push_back(cancel);
    mPassthroughTouchQueue.push_back(cancel);
}

bool AndroidInputBridge::drainFrameToImGui(
    ImGuiIO& io,
    float    surfaceWidth,
    float    surfaceHeight,
    float    dpiScale,
    uint64_t nowMs
) {
    std::vector<QueuedTouch>  touches;
    std::vector<QueuedTouch>  passthroughTouches;
    core::ui::DrainedKeyFrame keyFrame;
    std::vector<QueuedMouse>  mice;
    {
        std::lock_guard lock(mQueueMutex);
        touches.swap(mTouchQueue);
        passthroughTouches.swap(mPassthroughTouchQueue);
        keyFrame = mKeyRouter.takeFrame([](uint32_t code) {
            return androidKeyCodeToImGuiKey(static_cast<int>(code)) != ImGuiKey_None;
        });
        mice.swap(mMouseQueue);
    }

    if (mPendingPointerReset.exchange(false, std::memory_order_acq_rel)) {
        if (mPrimaryPointerId.has_value()) {
            io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
            io.AddMouseButtonEvent(0, false);
            mPrimaryPointerId.reset();
            mParkCursorNextFrame = true;
        }
        mActivePointers.clear();
        mGesture.reset();
        mPassthroughGesture.reset();
    }

    bool const drainedPointerEvent = !touches.empty() || !passthroughTouches.empty()
                                  || std::any_of(mice.begin(), mice.end(), [](QueuedMouse const& ev) {
                                         return ev.hasButton || ev.scrollX != 0.0f || ev.scrollY != 0.0f;
                                     });

    auto& tracker = core::ui::globalInputModeTracker();
    if (!touches.empty() || !passthroughTouches.empty()) {
        tracker.onTouchEvent(nowMs);
    }
    if (!keyFrame.events.empty()) {
        uint64_t const lastSoftKbMs = mSoftKeyboardLastActiveMs.load(std::memory_order_acquire);
        bool const     softKbGrace  = mSoftKeyboardActive.load(std::memory_order_acquire)
                              || (nowMs >= lastSoftKbMs && (nowMs - lastSoftKbMs) <= 400u);
#if defined(PLAYBACK_ANDROID_PRELOADER)
        bool const uiKeyboardCaptured = playback::editor::input::isUiKeyboardCaptured();
#else
        bool const uiKeyboardCaptured = false;
#endif
        if (!softKbGrace && !uiKeyboardCaptured) {
            tracker.onKeyboardKey(nowMs);
        }
    }
    float const effectiveDpi = dpiScale > 0.25f ? dpiScale : 1.0f;
    for (QueuedMouse const& ev : mice) {
        if (ev.hasPos) {
            if (mHasDrainedMousePos) {
                float const     dxDp        = (ev.x - mLastDrainedMouseX) / effectiveDpi;
                float const     dyDp        = (ev.y - mLastDrainedMouseY) / effectiveDpi;
                constexpr float kDeadzoneSq = core::ui::kMouseMoveDeadzoneDp * core::ui::kMouseMoveDeadzoneDp;
                if ((dxDp * dxDp + dyDp * dyDp) >= kDeadzoneSq) {
                    tracker.onPointerMove(dxDp, dyDp, nowMs);
                    mLastDrainedMouseX = ev.x;
                    mLastDrainedMouseY = ev.y;
                }
            } else {
                mLastDrainedMouseX  = ev.x;
                mLastDrainedMouseY  = ev.y;
                mHasDrainedMousePos = true;
            }
        }
        if (ev.hasButton || ev.scrollX != 0.0f || ev.scrollY != 0.0f) {
            tracker.onMouseButtonOrWheel(nowMs);
        }
    }

    if (mParkCursorNextFrame && mActivePointers.empty() && !mPrimaryPointerId.has_value() && touches.empty()
        && mice.empty()) {
        if (tracker.capabilities().primaryPointer == core::ui::PrimaryPointer::Touch) {
            io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
            io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
        }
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
            if (mPrimaryPointerId.has_value()) {
                io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
                io.AddMouseButtonEvent(0, false);
                mPrimaryPointerId.reset();
            }
            mActivePointers.clear();
            mGesture.onTouchCancel();
            addOrUpdatePointer(ev.pointerId);
            mGesture.onTouchDown(ev.pointerId, ev.x, ev.y, ev.timeMs);
            mPrimaryPointerId    = ev.pointerId;
            mParkCursorNextFrame = false;
            io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
            io.AddMousePosEvent(ev.x, ev.y);
            io.AddMouseButtonEvent(0, true);
            break;
        case kActionPointerDown:
            addOrUpdatePointer(ev.pointerId);
            if (!mPrimaryPointerId.has_value()) {
                mGesture.onTouchDown(ev.pointerId, ev.x, ev.y, ev.timeMs);
                mPrimaryPointerId    = ev.pointerId;
                mParkCursorNextFrame = false;
                io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
                io.AddMousePosEvent(ev.x, ev.y);
                io.AddMouseButtonEvent(0, true);
            } else {
                mGesture.onTouchDown(ev.pointerId, ev.x, ev.y, ev.timeMs);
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
                io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
                if (ev.x != 0.0f || ev.y != 0.0f) {
                    io.AddMousePosEvent(ev.x, ev.y);
                }
                io.AddMouseButtonEvent(0, false);
                mPrimaryPointerId.reset();
            }
            mParkCursorNextFrame = true;
            break;
        default:
            break;
        }
    }

    bool const consumeAll = mOverlayConsumeAll.load(std::memory_order_acquire);
    if (consumeAll) {
        mPassthroughGesture.reset();
    } else {
        for (QueuedTouch const& ev : passthroughTouches) {
            int const masked = ev.action & 0xFF;
            switch (masked) {
            case kActionDown:
                if (mPassthroughGesture.activeTouchCount() == 0) {
                    mPassthroughGesture.onTouchCancel();
                }
                [[fallthrough]];
            case kActionPointerDown:
                mPassthroughGesture.onTouchDown(ev.pointerId, ev.x, ev.y, ev.timeMs);
                break;
            case kActionMove:
                mPassthroughGesture.onTouchMove(ev.pointerId, ev.x, ev.y, ev.timeMs);
                break;
            case kActionUp:
            case kActionPointerUp:
                mPassthroughGesture.onTouchUp(ev.pointerId, ev.timeMs);
                break;
            case kActionCancel:
                mPassthroughGesture.onTouchCancel();
                break;
            default:
                break;
            }
        }
    }

    core::ui::GestureOutput gesture = mGesture.endFrame(nowMs, dpiScale);
    if (!consumeAll) {
        core::ui::GestureOutput const passthrough = mPassthroughGesture.endFrame(nowMs, dpiScale);
        if (!gesture.longPressTriggered && passthrough.longPressTriggered) {
            gesture.longPressTriggered   = true;
            gesture.longPressPassthrough = true;
            gesture.longPressX           = passthrough.longPressX;
            gesture.longPressY           = passthrough.longPressY;
        }
        core::ui::RectF topExcl{};
        {
            std::lock_guard lock(mPointerMutex);
            auto const&     exclRects = mPointerTracker.passthroughExclusionRects();
            if (!exclRects.empty()) {
                topExcl = exclRects.front();
            }
        }
        gesture.passthroughTouchActive       = (mPassthroughGesture.activeTouchCount() > 0);
        gesture.passthroughDirectionalActive = mPassthroughGesture.hasTouchInDirectionalZone(
            surfaceWidth,
            surfaceHeight,
            topExcl.x,
            topExcl.y,
            topExcl.right(),
            topExcl.bottom()
        );
    }
    if (gesture.suppressSinglePointer && mPrimaryPointerId.has_value()) {
        io.AddMouseButtonEvent(0, false);
        mPrimaryPointerId.reset();
        mParkCursorNextFrame = true;
    }
    playback::editor::ui::setCurrentGestureOutput(gesture);

    auto submitAndroidKey = [&](int keyCode, bool down) {
        if (keyCode == kKeyCodeCtrlLeft) mCtrlLeftDown = down;
        if (keyCode == kKeyCodeCtrlRight) mCtrlRightDown = down;
        if (keyCode == kKeyCodeShiftLeft) mShiftLeftDown = down;
        if (keyCode == kKeyCodeShiftRight) mShiftRightDown = down;
        if (keyCode == kKeyCodeAltLeft) mAltLeftDown = down;
        if (keyCode == kKeyCodeAltRight) mAltRightDown = down;

        ImGuiKey const key = androidKeyCodeToImGuiKey(keyCode);
        if (key != ImGuiKey_None) {
            io.AddKeyEvent(key, down);
        }
        if (keyCode == kKeyCodeCtrlLeft || keyCode == kKeyCodeCtrlRight) {
            io.AddKeyEvent(ImGuiMod_Ctrl, mCtrlLeftDown || mCtrlRightDown);
        }
        if (keyCode == kKeyCodeShiftLeft || keyCode == kKeyCodeShiftRight) {
            io.AddKeyEvent(ImGuiMod_Shift, mShiftLeftDown || mShiftRightDown);
        }
        if (keyCode == kKeyCodeAltLeft || keyCode == kKeyCodeAltRight) {
            io.AddKeyEvent(ImGuiMod_Alt, mAltLeftDown || mAltRightDown);
        }
    };

    for (uint32_t const keyCode : keyFrame.pendingReleases) {
        submitAndroidKey(static_cast<int>(keyCode), false);
    }

    for (core::ui::QueuedKeyEvent const& ev : keyFrame.events) {
        submitAndroidKey(static_cast<int>(ev.keyCode), ev.down);
        if (ev.down && ev.unicodeChar >= 0x20u) {
            io.AddInputCharacter(ev.unicodeChar);
        }
    }

    for (QueuedMouse const& ev : mice) {
        io.AddMouseSourceEvent(ImGuiMouseSource_Mouse);
        if (ev.hasPos) {
            io.AddMousePosEvent(ev.x, ev.y);
        }
        if (ev.hasButton) {
            io.AddMouseButtonEvent(ev.button, ev.down);
        }
        if (ev.scrollX != 0.0f || ev.scrollY != 0.0f) {
            io.AddMouseWheelEvent(ev.scrollX, ev.scrollY);
        }
        mParkCursorNextFrame = false;
    }

    return drainedPointerEvent || !mActivePointers.empty() || mPrimaryPointerId.has_value()
        || mPassthroughGesture.activeTouchCount() > 0;
}

} // namespace playback::platform::android

#if defined(PLAYBACK_ANDROID_PRELOADER)

namespace playback::editor::input {

void syncFrame() {}

void setUiVisible(bool visible) {
    detail::storeUiVisible(visible);
    platform::android::AndroidInputBridge::instance().onUiVisibleChanged(visible);
    platform::android::AndroidGameRuntime::instance().setInterruptionInputState(
        isUiVisible(), isGameInputCaptured()
    );
}

void setGameInputCaptured(bool captured) {
    bool const changed = detail::exchangeGameInputCaptured(captured);
    if (captured && changed) {
        platform::android::AndroidInputBridge::instance().onGameInputCapturedChanged(true);
    }
    platform::android::AndroidGameRuntime::instance().setInterruptionInputState(
        isUiVisible(), isGameInputCaptured()
    );
}

bool routeKeyEvent(uint32_t keyCode, bool down, bool forceUi) {
    return platform::android::AndroidInputBridge::instance().routeKeyEvent(keyCode, down, 0u, forceUi);
}

void releaseKeysForFocusLoss() { platform::android::AndroidInputBridge::instance().releaseAllForPause(); }

void resetInputState() {
    detail::resetVisibilityAtomics();
    platform::android::AndroidInputBridge::instance().releaseAllForPause();
    platform::android::AndroidGameRuntime::instance().setInterruptionInputState(false, false);
}

} // namespace playback::editor::input

namespace playback::editor::graphics {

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
    (void)left;
    (void)top;
    (void)right;
    (void)bottom;
}

void setReplayGameViewportExclusion(float left, float top, float right, float bottom) {
    (void)left;
    (void)top;
    (void)right;
    (void)bottom;
}

} // namespace playback::editor::graphics

#endif // defined(PLAYBACK_ANDROID_PRELOADER)
