#pragma once

namespace playback::ports {

// Narrow game audio gain-stage port keeping shared audio control code free of OS/FMOD APIs.
class IGameAudioGainStage {
public:
    virtual ~IGameAudioGainStage() = default;

    // Return true when the requested state is reached, including an already satisfied request.
    [[nodiscard]] virtual bool apply(float gain, bool active) noexcept = 0;

    [[nodiscard]] virtual bool reset() noexcept = 0;
};

void setGameAudioGainStage(IGameAudioGainStage* stage) noexcept;

[[nodiscard]] bool hasGameAudioGainStage() noexcept;

[[nodiscard]] IGameAudioGainStage* tryGameAudioGainStage() noexcept;

// Both operations return false if the stage is absent or reports failure.
[[nodiscard]] bool applyGameAudioGain(float gain, bool active) noexcept;

[[nodiscard]] bool resetGameAudioGain() noexcept;

} // namespace playback::ports
