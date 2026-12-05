#include "playback/core/ui/InputModeTracker.h"

#include <algorithm>

namespace playback::core::ui {

InputModeTracker::InputModeTracker(ports::InputMode initialMode) noexcept
    : mPrimaryPointer(
          initialMode == ports::InputMode::Touch ? ports::PrimaryPointer::Touch : ports::PrimaryPointer::Mouse
      ),
      mHasKeyboard(initialMode == ports::InputMode::MouseKeyboard),
      mHasGamepad(initialMode == ports::InputMode::Gamepad) {}

void InputModeTracker::reset(ports::InputMode initialMode) {
    std::scoped_lock lock(mMutex);
    mPrimaryPointer =
        (initialMode == ports::InputMode::Touch) ? ports::PrimaryPointer::Touch : ports::PrimaryPointer::Mouse;
    mHasKeyboard = (initialMode == ports::InputMode::MouseKeyboard);
    mHasGamepad  = (initialMode == ports::InputMode::Gamepad);
    mSimulated.reset();
    mLastPointerSwitchMs = 0;
    mLastPointerInputMs  = 0;
    mHasPointerSwitched  = false;
    mHasPointerInput     = false;
}

void InputModeTracker::setSimulatedInputMode(std::optional<ports::InputMode> simulated) {
    std::scoped_lock lock(mMutex);
    mSimulated = simulated;
}

std::optional<ports::InputMode> InputModeTracker::simulatedInputMode() const {
    std::scoped_lock lock(mMutex);
    return mSimulated;
}

void InputModeTracker::onTouchEvent(uint64_t nowMs) {
    std::scoped_lock lock(mMutex);
    applyPointerInputLocked(ports::PrimaryPointer::Touch, nowMs);
}

void InputModeTracker::onPointerMove(float dxDp, float dyDp, uint64_t nowMs) {
    constexpr float kDeadzoneSq = kMouseMoveDeadzoneDp * kMouseMoveDeadzoneDp;
    if (!(dxDp * dxDp + dyDp * dyDp >= kDeadzoneSq)) {
        return;
    }
    std::scoped_lock lock(mMutex);
    applyPointerInputLocked(ports::PrimaryPointer::Mouse, nowMs);
}

void InputModeTracker::onMouseButtonOrWheel(uint64_t nowMs) {
    std::scoped_lock lock(mMutex);
    applyPointerInputLocked(ports::PrimaryPointer::Mouse, nowMs);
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

void InputModeTracker::syncEngineInputMode(ports::InputMode engineMode, uint64_t nowMs) {
    std::scoped_lock lock(mMutex);
    if (engineMode == ports::InputMode::Gamepad) {
        mHasGamepad = true;
        return;
    }

    ports::PrimaryPointer const targetPointer =
        (engineMode == ports::InputMode::Touch) ? ports::PrimaryPointer::Touch : ports::PrimaryPointer::Mouse;
    if (targetPointer == mPrimaryPointer) {
        return;
    }
    if (mHasPointerInput && (nowMs < mLastPointerInputMs || (nowMs - mLastPointerInputMs) < kDefaultDebounceMs)) {
        return;
    }
    if (mHasPointerSwitched
        && (nowMs < mLastPointerSwitchMs || (nowMs - mLastPointerSwitchMs) < kDefaultDebounceMs)) {
        return;
    }
    mPrimaryPointer      = targetPointer;
    mLastPointerSwitchMs = nowMs;
    mHasPointerSwitched  = true;
}

ports::InputCapabilities InputModeTracker::capabilities() const {
    std::scoped_lock lock(mMutex);
    if (mSimulated.has_value()) {
        return simulatedCapabilitiesFor(*mSimulated);
    }
    return {mPrimaryPointer, mHasKeyboard, mHasGamepad};
}

ports::InputCapabilities InputModeTracker::detectedCapabilities() const {
    std::scoped_lock lock(mMutex);
    return {mPrimaryPointer, mHasKeyboard, mHasGamepad};
}

ports::InputMode InputModeTracker::activeMode() const {
    std::scoped_lock lock(mMutex);
    if (mSimulated.has_value()) {
        return *mSimulated;
    }
    return (mPrimaryPointer == ports::PrimaryPointer::Mouse) ? ports::InputMode::MouseKeyboard
                                                             : ports::InputMode::Touch;
}

ports::InputMode InputModeTracker::detectedMode() const {
    std::scoped_lock lock(mMutex);
    return (mPrimaryPointer == ports::PrimaryPointer::Mouse) ? ports::InputMode::MouseKeyboard
                                                             : ports::InputMode::Touch;
}

void InputModeTracker::applyPointerInputLocked(ports::PrimaryPointer targetPointer, uint64_t nowMs) noexcept {
    if (targetPointer == mPrimaryPointer) {
        mLastPointerInputMs = mHasPointerInput ? std::max(mLastPointerInputMs, nowMs) : nowMs;
        mHasPointerInput    = true;
        return;
    }

    if (mHasPointerInput && (nowMs < mLastPointerInputMs || (nowMs - mLastPointerInputMs) < kDefaultDebounceMs)) {
        return;
    }
    if (mHasPointerSwitched
        && (nowMs < mLastPointerSwitchMs || (nowMs - mLastPointerSwitchMs) < kDefaultDebounceMs)) {
        return;
    }

    mPrimaryPointer      = targetPointer;
    mLastPointerSwitchMs = nowMs;
    mLastPointerInputMs  = nowMs;
    mHasPointerSwitched  = true;
    mHasPointerInput     = true;
}

ports::InputCapabilities InputModeTracker::simulatedCapabilitiesFor(ports::InputMode mode) noexcept {
    switch (mode) {
    case ports::InputMode::Touch:
        return {ports::PrimaryPointer::Touch, false, false};
    case ports::InputMode::Gamepad:
        return {ports::PrimaryPointer::Touch, false, true};
    case ports::InputMode::MouseKeyboard:
    default:
        return {ports::PrimaryPointer::Mouse, true, false};
    }
}

InputModeTracker& globalInputModeTracker() noexcept {
    static InputModeTracker instance{ports::platformHost().traits().defaultInputMode};
    return instance;
}

} // namespace playback::core::ui
