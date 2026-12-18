#include "playback/core/ui/InputModeTracker.h"

#include "playback/ui/HostUi.h"

#include <algorithm>

namespace playback::core::ui {

InputModeTracker::InputModeTracker(InputMode initialMode) noexcept
: mPrimaryPointer(initialMode == InputMode::Touch ? PrimaryPointer::Touch : PrimaryPointer::Mouse),
  mHasKeyboard(initialMode == InputMode::MouseKeyboard),
  mHasGamepad(initialMode == InputMode::Gamepad) {}

void InputModeTracker::reset(InputMode initialMode) {
    std::scoped_lock lock(mMutex);
    mPrimaryPointer = (initialMode == InputMode::Touch) ? PrimaryPointer::Touch : PrimaryPointer::Mouse;
    mHasKeyboard    = (initialMode == InputMode::MouseKeyboard);
    mHasGamepad     = (initialMode == InputMode::Gamepad);
    mSimulated.reset();
    mLastPointerSwitchMs = 0;
    mLastPointerInputMs  = 0;
    mHasPointerSwitched  = false;
    mHasPointerInput     = false;
}

void InputModeTracker::setSimulatedInputMode(std::optional<InputMode> simulated) {
    std::scoped_lock lock(mMutex);
    mSimulated = simulated;
}

std::optional<InputMode> InputModeTracker::simulatedInputMode() const {
    std::scoped_lock lock(mMutex);
    return mSimulated;
}

void InputModeTracker::onTouchEvent(uint64_t nowMs) {
    std::scoped_lock lock(mMutex);
    applyPointerInputLocked(PrimaryPointer::Touch, nowMs);
}

void InputModeTracker::onPointerMove(float dxDp, float dyDp, uint64_t nowMs) {
    constexpr float kDeadzoneSq = kMouseMoveDeadzoneDp * kMouseMoveDeadzoneDp;
    if (!(dxDp * dxDp + dyDp * dyDp >= kDeadzoneSq)) {
        return;
    }
    std::scoped_lock lock(mMutex);
    applyPointerInputLocked(PrimaryPointer::Mouse, nowMs);
}

void InputModeTracker::onMouseButtonOrWheel(uint64_t nowMs) {
    std::scoped_lock lock(mMutex);
    applyPointerInputLocked(PrimaryPointer::Mouse, nowMs);
}

void InputModeTracker::onKeyboardKey(uint64_t nowMs) {
    (void)nowMs;
    std::scoped_lock lock(mMutex);
    mHasKeyboard = true;
}

void InputModeTracker::onGamepadInput(uint64_t nowMs) {
    (void)nowMs;
    std::scoped_lock lock(mMutex);
    mHasGamepad = true;
}

void InputModeTracker::setHasKeyboard(bool hasKeyboard) {
    std::scoped_lock lock(mMutex);
    mHasKeyboard = hasKeyboard;
}

void InputModeTracker::setHasGamepad(bool hasGamepad) {
    std::scoped_lock lock(mMutex);
    mHasGamepad = hasGamepad;
}

void InputModeTracker::syncEngineInputMode(InputMode engineMode, uint64_t nowMs) {
    std::scoped_lock lock(mMutex);
    if (engineMode == InputMode::Gamepad) {
        mHasGamepad = true;
        return;
    }

    PrimaryPointer const targetPointer =
        (engineMode == InputMode::Touch) ? PrimaryPointer::Touch : PrimaryPointer::Mouse;
    if (targetPointer == mPrimaryPointer) {
        return;
    }
    if (mHasPointerInput && (nowMs < mLastPointerInputMs || (nowMs - mLastPointerInputMs) < kDefaultDebounceMs)) {
        return;
    }
    if (mHasPointerSwitched && (nowMs < mLastPointerSwitchMs || (nowMs - mLastPointerSwitchMs) < kDefaultDebounceMs)) {
        return;
    }
    mPrimaryPointer      = targetPointer;
    mLastPointerSwitchMs = nowMs;
    mHasPointerSwitched  = true;
}

InputCapabilities InputModeTracker::capabilities() const {
    std::scoped_lock lock(mMutex);
    if (mSimulated.has_value()) {
        return simulatedCapabilitiesFor(*mSimulated);
    }
    return {mPrimaryPointer, mHasKeyboard, mHasGamepad};
}

InputCapabilities InputModeTracker::detectedCapabilities() const {
    std::scoped_lock lock(mMutex);
    return {mPrimaryPointer, mHasKeyboard, mHasGamepad};
}

InputMode InputModeTracker::activeMode() const {
    std::scoped_lock lock(mMutex);
    if (mSimulated.has_value()) {
        return *mSimulated;
    }
    return (mPrimaryPointer == PrimaryPointer::Mouse) ? InputMode::MouseKeyboard : InputMode::Touch;
}

InputMode InputModeTracker::detectedMode() const {
    std::scoped_lock lock(mMutex);
    return (mPrimaryPointer == PrimaryPointer::Mouse) ? InputMode::MouseKeyboard : InputMode::Touch;
}

void InputModeTracker::applyPointerInputLocked(PrimaryPointer targetPointer, uint64_t nowMs) noexcept {
    if (targetPointer == mPrimaryPointer) {
        mLastPointerInputMs = mHasPointerInput ? std::max(mLastPointerInputMs, nowMs) : nowMs;
        mHasPointerInput    = true;
        return;
    }

    if (mHasPointerInput && (nowMs < mLastPointerInputMs || (nowMs - mLastPointerInputMs) < kDefaultDebounceMs)) {
        return;
    }
    if (mHasPointerSwitched && (nowMs < mLastPointerSwitchMs || (nowMs - mLastPointerSwitchMs) < kDefaultDebounceMs)) {
        return;
    }

    mPrimaryPointer      = targetPointer;
    mLastPointerSwitchMs = nowMs;
    mLastPointerInputMs  = nowMs;
    mHasPointerSwitched  = true;
    mHasPointerInput     = true;
}

InputCapabilities InputModeTracker::simulatedCapabilitiesFor(InputMode mode) noexcept {
    switch (mode) {
    case InputMode::Touch:
        return {PrimaryPointer::Touch, false, false};
    case InputMode::Gamepad:
        return {PrimaryPointer::Touch, false, true};
    case InputMode::MouseKeyboard:
    default:
        return {PrimaryPointer::Mouse, true, false};
    }
}

InputModeTracker& globalInputModeTracker() noexcept {
    static InputModeTracker instance{playback::ui::traits().defaultInputMode};
    return instance;
}

} // namespace playback::core::ui
