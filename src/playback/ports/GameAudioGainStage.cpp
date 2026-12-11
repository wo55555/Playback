#include "playback/ports/GameAudioGainStage.h"

#include <atomic>

namespace playback::ports {

namespace {

class NullGameAudioGainStage final : public IGameAudioGainStage {
public:
    void applyGain(float, bool) override {}

    void reset() override {}
};

std::atomic<IGameAudioGainStage*> gGameAudioGainStage{nullptr};

} // namespace

void setGameAudioGainStage(IGameAudioGainStage* stage) noexcept {
    gGameAudioGainStage.store(stage, std::memory_order_release);
}

bool hasGameAudioGainStage() noexcept { return gGameAudioGainStage.load(std::memory_order_acquire) != nullptr; }

IGameAudioGainStage* tryGameAudioGainStage() noexcept { return gGameAudioGainStage.load(std::memory_order_acquire); }

IGameAudioGainStage& gameAudioGainStage() noexcept {
    if (auto* stage = gGameAudioGainStage.load(std::memory_order_acquire)) {
        return *stage;
    }
    static NullGameAudioGainStage fallback;
    return fallback;
}

} // namespace playback::ports
