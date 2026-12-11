#pragma once

#include "playback/ports/GameAudioGainStage.h"

namespace playback::platform::windows {

class WindowsFmodGainStage final : public ports::IGameAudioGainStage {
public:
    ~WindowsFmodGainStage() override = default;

    void applyGain(float targetGain, bool allowStageChange) override;

    void reset() override;

private:
    void* mDspSystem{nullptr};
    void* mMaster{nullptr};
    void* mDsp{nullptr};
    bool  mAttachFailed{false};
};

} // namespace playback::platform::windows
