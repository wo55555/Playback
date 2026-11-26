#include "playback/platform/android/AndroidGameChrome.h"

#include "playback/ports/PlatformHost.h"

#include <string_view>

namespace playback::platform::android {

namespace {

[[nodiscard]] std::string_view recordingStateName(ports::RecordingOverlayState state) noexcept {
    switch (state) {
    case ports::RecordingOverlayState::Idle:
        return "idle";
    case ports::RecordingOverlayState::Recording:
        return "recording";
    case ports::RecordingOverlayState::Paused:
        return "paused";
    }
    return "unknown";
}

} // namespace

void AndroidGameChrome::setMainMenuEntryVisible(bool visible) {
    mMainMenuEntryVisible.store(visible, std::memory_order_release);
    // TODO(android-phase4): wire Android ModMenu / floating entry visibility hook.
    ports::logDebug("TODO(android-phase4): AndroidGameChrome::setMainMenuEntryVisible({})", visible);
}

void AndroidGameChrome::setRecordingOverlayState(ports::RecordingOverlayState state) {
    mRecordingState.store(state, std::memory_order_release);
    // TODO(android-phase4): update Android touch recording HUD pill / floating indicator.
    ports::logDebug(
        "TODO(android-phase4): AndroidGameChrome::setRecordingOverlayState({})",
        recordingStateName(state)
    );
}

void AndroidGameChrome::openReplayLibrary() {
    // TODO(android-phase4): open Android touch-friendly replay library overlay or ScreenController.
    ports::logWarn("TODO(android-phase4): AndroidGameChrome::openReplayLibrary is not implemented yet");
}

bool AndroidGameChrome::mainMenuEntryVisible() const noexcept {
    return mMainMenuEntryVisible.load(std::memory_order_acquire);
}

ports::RecordingOverlayState AndroidGameChrome::recordingOverlayState() const noexcept {
    return mRecordingState.load(std::memory_order_acquire);
}

} // namespace playback::platform::android
