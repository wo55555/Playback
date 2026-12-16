#pragma once

#include "playback/core/audio/GainStageLifecycle.h"
#include "playback/ports/GameAudioGainStage.h"

#include <memory>

namespace playback::platform::windows {

class WindowsFmodGainStage final : public ports::IGameAudioGainStage {
public:
    ~WindowsFmodGainStage() override = default;

    void applyGain(float targetGain, bool allowStageChange) override;

    void reset() override;

private:
    void clearStage(core::audio::GainStageDecision decision);

    core::audio::GainStageLifecycle             mLifecycle;
    std::shared_ptr<core::audio::GainRampState> mRamp;
    void*                                       mDspSystem{nullptr};
    void*                                       mMaster{nullptr};
    void*                                       mDsp{nullptr};
};

} // namespace playback::platform::windows
