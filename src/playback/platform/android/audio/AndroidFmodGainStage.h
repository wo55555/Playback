#pragma once

#include "playback/core/audio/GainStageLifecycle.h"
#include "playback/ports/GameAudioGainStage.h"

#include <memory>

namespace playback::platform::android {

class AndroidFmodGainStage final : public ports::IGameAudioGainStage {
public:
    [[nodiscard]] bool apply(float gain, bool active) noexcept override;
    [[nodiscard]] bool reset() noexcept override;

private:
    bool attach(void* system, uint64_t generation, float targetGain);
    void forgetStage() noexcept;

    core::audio::GainStageLifecycle             mLifecycle;
    std::shared_ptr<core::audio::GainRampState> mRamp;
    void*                                       mMaster{};
    void*                                       mDsp{};
};

} // namespace playback::platform::android
