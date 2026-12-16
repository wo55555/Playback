#pragma once

namespace playback::ports {

// Narrow game audio gain-stage port keeping shared audio control code free of OS/FMOD APIs.
class IGameAudioGainStage {
public:
    virtual ~IGameAudioGainStage() = default;

    virtual void applyGain(float targetGain, bool allowStageChange) = 0;

    virtual void reset() = 0;
};

void setGameAudioGainStage(IGameAudioGainStage* stage) noexcept;

[[nodiscard]] bool hasGameAudioGainStage() noexcept;

[[nodiscard]] IGameAudioGainStage* tryGameAudioGainStage() noexcept;

// Both operations return false when no gain stage is registered.
[[nodiscard]] bool applyGameAudioGain(float gain, bool active) noexcept;

[[nodiscard]] bool resetGameAudioGain() noexcept;

} // namespace playback::ports
