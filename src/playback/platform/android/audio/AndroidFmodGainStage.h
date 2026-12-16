#pragma once

#include "playback/core/audio/GainStageLifecycle.h"
#include "playback/ports/GameAudioGainStage.h"

#include <memory>

namespace playback::platform::android {

class AndroidFmodGainStage final : public ports::IGameAudioGainStage {
public:
    void applyGain(float targetGain, bool allowStageChange) override;
    void reset() override;

private:
    bool attach(void* system, uint64_t generation, float targetGain);
    void clear(core::audio::GainStageDecision decision);

    core::audio::GainStageLifecycle             mLifecycle;
    std::shared_ptr<core::audio::GainRampState> mRamp;
    void*                                       mMaster{};
    void*                                       mDsp{};
};

} // namespace playback::platform::android
