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
    auto* stage = tryGameAudioGainStage();
    return stage != nullptr && stage->apply(gain, active);
}

bool resetGameAudioGain() noexcept {
    auto* stage = tryGameAudioGainStage();
    return stage != nullptr && stage->reset();
}

} // namespace playback::ports
