#pragma once

#include "playback/audio/GainStageLifecycle.h"

#include <memory>

namespace playback::platform::android {

class AndroidFmodGainStage final {
public:
    [[nodiscard]] bool apply(float gain, bool active) noexcept;
    [[nodiscard]] bool reset() noexcept;

private:
    bool attach(void* system, uint64_t generation, float targetGain);
    void forgetStage() noexcept;

    core::audio::GainStageLifecycle             mLifecycle;
    std::shared_ptr<core::audio::GainRampState> mRamp;
    void*                                       mMaster{};
    void*                                       mDsp{};
};

} // namespace playback::platform::android
