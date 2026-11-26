#include "playback/platform/android/AndroidOverlayBackend.h"

#include "playback/core/ui/InputModeTracker.h"
#include "playback/ports/PlatformHost.h"

namespace playback::platform::android {

void AndroidOverlayBackend::onSurfaceLost() {
    mSurfaceReady.store(false, std::memory_order_release);
    {
        std::scoped_lock lock(mMutex);
        mGestureRecognizer.reset();
    }
    // TODO(android-phase4): tear down ImGui OpenGL ES / EGL surface resources on EGLSurface loss.
    ports::logDebug("TODO(android-phase4): AndroidOverlayBackend::onSurfaceLost");
}

void AndroidOverlayBackend::onSurfaceRecreated() {
    mSurfaceReady.store(true, std::memory_order_release);
    // TODO(android-phase4): recreate ImGui OpenGL ES / EGL fonts and GPU objects after surface recreation.
    ports::logDebug("TODO(android-phase4): AndroidOverlayBackend::onSurfaceRecreated");
}

ports::DisplayMetrics AndroidOverlayBackend::displayMetrics() const {
    std::scoped_lock lock(mMutex);
    return mDisplayMetrics;
}

void AndroidOverlayBackend::setCursorVisible(bool visible) {
    (void)visible;
    // TODO(android-phase4): update Android PointerIcon visibility when external mouse input is active.
}

void AndroidOverlayBackend::setCursorShape(ports::CursorShape shape) {
    (void)shape;
    // TODO(android-phase4): map CursorShape to Android PointerIcon when external mouse input is active.
}

void AndroidOverlayBackend::setSoftKeyboardVisible(bool visible) {
    mSoftKeyboardVisible.store(visible, std::memory_order_release);
    // TODO(android-phase4): bridge soft keyboard visibility to InputMethodManager / GameActivity via JNI.
    ports::logDebug("TODO(android-phase4): AndroidOverlayBackend::setSoftKeyboardVisible({})", visible);
}

void AndroidOverlayBackend::requestFrameCapture() {
    mFrameCaptureRequested.store(true, std::memory_order_release);
    // TODO(android-phase4): schedule GLES FBO / glReadPixels or AHardwareBuffer frame readback.
    ports::logDebug("TODO(android-phase4): AndroidOverlayBackend::requestFrameCapture");
}

void AndroidOverlayBackend::updateDisplayMetrics(ports::DisplayMetrics const& metrics) {
    std::scoped_lock lock(mMutex);
    mDisplayMetrics = metrics;
}

void AndroidOverlayBackend::onTouchDown(int32_t pointerId, float x, float y, uint64_t nowMs) {
    core::ui::globalInputModeTracker().onTouchEvent(nowMs);
    std::scoped_lock lock(mMutex);
    mGestureRecognizer.onTouchDown(pointerId, x, y, nowMs);
}

void AndroidOverlayBackend::onTouchMove(int32_t pointerId, float x, float y, uint64_t nowMs) {
    core::ui::globalInputModeTracker().onTouchEvent(nowMs);
    std::scoped_lock lock(mMutex);
    mGestureRecognizer.onTouchMove(pointerId, x, y, nowMs);
}

void AndroidOverlayBackend::onTouchUp(int32_t pointerId, uint64_t nowMs) {
    core::ui::globalInputModeTracker().onTouchEvent(nowMs);
    std::scoped_lock lock(mMutex);
    mGestureRecognizer.onTouchUp(pointerId, nowMs);
}

void AndroidOverlayBackend::onTouchCancel() {
    std::scoped_lock lock(mMutex);
    mGestureRecognizer.onTouchCancel();
}

void AndroidOverlayBackend::onKeyEvent(uint64_t nowMs) {
    core::ui::globalInputModeTracker().onKeyboardKey(nowMs);
}

void AndroidOverlayBackend::onMouseEvent(float dxDp, float dyDp, bool buttonOrWheel, uint64_t nowMs) {
    auto& tracker = core::ui::globalInputModeTracker();
    if (buttonOrWheel) {
        tracker.onMouseButtonOrWheel(nowMs);
    }
    tracker.onPointerMove(dxDp, dyDp, nowMs);
}

core::ui::GestureOutput AndroidOverlayBackend::consumeGestureOutput(uint64_t nowMs) {
    std::scoped_lock lock(mMutex);
    return mGestureRecognizer.endFrame(nowMs, mDisplayMetrics.dpiScale);
}

bool AndroidOverlayBackend::isSurfaceReady() const noexcept { return mSurfaceReady.load(std::memory_order_acquire); }

bool AndroidOverlayBackend::isSoftKeyboardVisible() const noexcept {
    return mSoftKeyboardVisible.load(std::memory_order_acquire);
}

bool AndroidOverlayBackend::consumeFrameCaptureRequest() noexcept {
    return mFrameCaptureRequested.exchange(false, std::memory_order_acq_rel);
}

} // namespace playback::platform::android
