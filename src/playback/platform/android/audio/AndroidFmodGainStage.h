#pragma once

#include "playback/ports/GameAudioGainStage.h"

namespace playback::platform::android {

class AndroidFmodGainStage final : public ports::IGameAudioGainStage {
public:
    void applyGain(float targetGain, bool allowStageChange) override;
    void reset() override;

private:
    bool attach(void* system);
    void detach();

    void* mDspSystem{};
    void* mMaster{};
    void* mDsp{};
    bool  mAttachFailed{};
};

} // namespace playback::platform::android
