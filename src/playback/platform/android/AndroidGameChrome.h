#pragma once

#include "playback/ports/GameChrome.h"

#include <atomic>

namespace playback::platform::android {

class AndroidGameChrome final : public ports::IGameChrome {
public:
    AndroidGameChrome()           = default;
    ~AndroidGameChrome() override = default;

    void setMainMenuEntryVisible(bool visible) override;
    void setRecordingOverlayState(ports::RecordingOverlayState state) override;
    void openReplayLibrary() override;

    [[nodiscard]] bool                         mainMenuEntryVisible() const noexcept;
    [[nodiscard]] ports::RecordingOverlayState recordingOverlayState() const noexcept;

private:
    std::atomic<bool>                         mMainMenuEntryVisible{false};
    std::atomic<ports::RecordingOverlayState> mRecordingState{ports::RecordingOverlayState::Idle};
};

} // namespace playback::platform::android
