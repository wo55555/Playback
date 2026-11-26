#include "playback/core/ui/InputModeTracker.h"

#include <algorithm>

namespace playback::core::ui {

InputModeTracker::InputModeTracker(ports::InputMode initialMode) noexcept : mActiveMode(initialMode) {}

void InputModeTracker::reset(ports::InputMode initialMode) {
    std::scoped_lock lock(mMutex);
    mActiveMode = initialMode;
    mSimulated.reset();
    mLastSwitchMs     = 0;
    mLastLocalInputMs = 0;
    mHasSwitched      = false;
    mHasLocalInput    = false;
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
    applyLocalInputLocked(ports::InputMode::Touch, nowMs);
}

void InputModeTracker::onPointerMove(float dxDp, float dyDp, uint64_t nowMs) {
    constexpr float kDeadzoneSq = kMouseMoveDeadzoneDp * kMouseMoveDeadzoneDp;
    if (dxDp * dxDp + dyDp * dyDp < kDeadzoneSq) {
        return;
    }
    std::scoped_lock lock(mMutex);
    applyLocalInputLocked(ports::InputMode::MouseKeyboard, nowMs);
}

void InputModeTracker::onMouseButtonOrWheel(uint64_t nowMs) {
    std::scoped_lock lock(mMutex);
    applyLocalInputLocked(ports::InputMode::MouseKeyboard, nowMs);
}

void InputModeTracker::onKeyboardKey(uint64_t nowMs) {
    std::scoped_lock lock(mMutex);
    applyLocalInputLocked(ports::InputMode::MouseKeyboard, nowMs);
}

void InputModeTracker::onGamepadInput(uint64_t nowMs) {
    std::scoped_lock lock(mMutex);
    applyLocalInputLocked(ports::InputMode::Gamepad, nowMs);
}

void InputModeTracker::syncEngineInputMode(ports::InputMode engineMode, uint64_t nowMs) {
    std::scoped_lock lock(mMutex);
    if (engineMode == mActiveMode) {
        return;
    }
    if (mHasLocalInput && (nowMs < mLastLocalInputMs || (nowMs - mLastLocalInputMs) < kDefaultDebounceMs)) {
        return;
    }
    if (mHasSwitched && (nowMs < mLastSwitchMs || (nowMs - mLastSwitchMs) < kDefaultDebounceMs)) {
        return;
    }
    mActiveMode   = engineMode;
    mLastSwitchMs = nowMs;
    mHasSwitched  = true;
}

ports::InputMode InputModeTracker::activeMode() const {
    std::scoped_lock lock(mMutex);
    return mSimulated.has_value() ? *mSimulated : mActiveMode;
}

ports::InputMode InputModeTracker::detectedMode() const {
    std::scoped_lock lock(mMutex);
    return mActiveMode;
}

void InputModeTracker::applyLocalInputLocked(ports::InputMode targetMode, uint64_t nowMs) noexcept {
    if (targetMode == mActiveMode) {
        mLastLocalInputMs = mHasLocalInput ? std::max(mLastLocalInputMs, nowMs) : nowMs;
        mHasLocalInput    = true;
        return;
    }

    if (mHasLocalInput && (nowMs < mLastLocalInputMs || (nowMs - mLastLocalInputMs) < kDefaultDebounceMs)) {
        return;
    }
    if (mHasSwitched && (nowMs < mLastSwitchMs || (nowMs - mLastSwitchMs) < kDefaultDebounceMs)) {
        return;
    }

    mActiveMode       = targetMode;
    mLastSwitchMs     = nowMs;
    mLastLocalInputMs = nowMs;
    mHasSwitched      = true;
    mHasLocalInput    = true;
}

InputModeTracker& globalInputModeTracker() noexcept {
    static InputModeTracker instance{ports::platformHost().traits().defaultInputMode};
    return instance;
}

} // namespace playback::core::ui
