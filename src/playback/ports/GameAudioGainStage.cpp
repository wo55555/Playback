#include "playback/ports/GameAudioGainStage.h"

#include <atomic>

namespace playback::ports {

namespace {

std::atomic<IGameAudioGainStage*> gGameAudioGainStage{nullptr};

} // namespace

void setGameAudioGainStage(IGameAudioGainStage* stage) noexcept {
    gGameAudioGainStage.store(stage, std::memory_order_release);
}

bool hasGameAudioGainStage() noexcept { return gGameAudioGainStage.load(std::memory_order_acquire) != nullptr; }

IGameAudioGainStage* tryGameAudioGainStage() noexcept { return gGameAudioGainStage.load(std::memory_order_acquire); }

bool applyGameAudioGain(float gain, bool active) noexcept {
    if (auto* stage = tryGameAudioGainStage()) {
        stage->applyGain(gain, active);
        return true;
    }
    return false;
}

bool resetGameAudioGain() noexcept {
    if (auto* stage = tryGameAudioGainStage()) {
        stage->reset();
        return true;
    }
    return false;
}

} // namespace playback::ports
