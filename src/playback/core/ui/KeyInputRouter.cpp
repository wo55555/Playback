#include "playback/core/ui/KeyInputRouter.h"

namespace playback::core::ui {

void KeyInputRouter::enqueueUiEvent(uint32_t keyCode, bool down, uint32_t unicodeChar) {
    if (mKeyQueue.size() >= kMaxQueuedKeyEvents) {
        releaseEditorKeys();
    }
    mKeyQueue.push_back(
        QueuedKeyEvent{
            .keyCode     = keyCode,
            .down        = down,
            .unicodeChar = down ? unicodeChar : 0u,
        }
    );
    if (down) {
        mRoutedPressedKeys.insert(keyCode);
    } else {
        mRoutedPressedKeys.erase(keyCode);
    }
}

KeyRouteOutcome
KeyInputRouter::routeKey(uint32_t keyCode, bool down, uint32_t unicodeChar, KeyRouteContext const& ctx) {
    bool const gameOwned = mGamePressedKeys.contains(keyCode);
    bool const uiOwned   = mRoutedPressedKeys.contains(keyCode);

    if (down) {
        mPhysicalPressedKeys.insert(keyCode);
    } else {
        mPhysicalPressedKeys.erase(keyCode);
    }

    if (ctx.isEditorOwnedEscape && ctx.uiVisible) {
        if (gameOwned) {
            if (down) {
                return {false, false};
            }
            mGamePressedKeys.erase(keyCode);
            return {true, false};
        }
        enqueueUiEvent(keyCode, down, unicodeChar);
        return {false, true};
    }

    if (!down) {
        if (uiOwned) {
            enqueueUiEvent(keyCode, false, 0u);
        }
        if (gameOwned) {
            mGamePressedKeys.erase(keyCode);
            return {true, uiOwned};
        }
        if (uiOwned) {
            return {false, true};
        }
    }

    if (gameOwned) {
        // Keep game ownership until key-up even when capture suppresses repeats.
        return {!(ctx.forceUi || ctx.uiKeyboardCaptured), false};
    }
    if (uiOwned) {
        enqueueUiEvent(keyCode, true, unicodeChar);
        return {false, true};
    }

    if (ctx.forceUi || ctx.uiKeyboardCaptured) {
        enqueueUiEvent(keyCode, down, unicodeChar);
        return {false, true};
    }

    if (!ctx.uiVisible || ctx.gameInputCaptured || ctx.allowPassthroughKeys) {
        if (down) {
            mGamePressedKeys.insert(keyCode);
        }
        return {true, false};
    }

    enqueueUiEvent(keyCode, down, unicodeChar);
    return {false, true};
}

void KeyInputRouter::releaseEditorKeys() {
    mKeyQueue.clear();
    mPendingUiReleases.insert(mPendingUiReleases.end(), mUiPressedKeys.begin(), mUiPressedKeys.end());
    mUiPressedKeys.clear();
    mRoutedPressedKeys.clear();
}

void KeyInputRouter::onFocusLost() {
    releaseEditorKeys();
    mGamePressedKeys.clear();
    mPhysicalPressedKeys.clear();
}

void KeyInputRouter::reset() {
    mKeyQueue.clear();
    mPendingUiReleases.clear();
    mPhysicalPressedKeys.clear();
    mGamePressedKeys.clear();
    mRoutedPressedKeys.clear();
    mUiPressedKeys.clear();
}

bool KeyInputRouter::isPhysicalKeyDown(uint32_t keyCode) const noexcept {
    return mPhysicalPressedKeys.contains(keyCode);
}

bool KeyInputRouter::hasGamePressedKey(uint32_t keyCode) const noexcept { return mGamePressedKeys.contains(keyCode); }

bool KeyInputRouter::hasUiPressedKey(uint32_t keyCode) const noexcept { return mUiPressedKeys.contains(keyCode); }

size_t KeyInputRouter::queuedCount() const noexcept { return mKeyQueue.size(); }

} // namespace playback::core::ui
