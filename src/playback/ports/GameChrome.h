#pragma once

#include <cstdint>

namespace playback::ports {

enum class RecordingOverlayState : uint8_t {
    Idle,
    Recording,
    Paused,
};

class IGameChrome {
public:
    virtual ~IGameChrome() = default;

    virtual void setMainMenuEntryVisible(bool visible)                 = 0;
    virtual void setRecordingOverlayState(RecordingOverlayState state) = 0;
    virtual void openReplayLibrary()                                   = 0;
};

void setGameChrome(IGameChrome* chrome) noexcept;

[[nodiscard]] IGameChrome* tryGameChrome() noexcept;

} // namespace playback::ports
