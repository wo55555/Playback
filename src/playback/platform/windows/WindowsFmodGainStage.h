#pragma once

#include "playback/audio/GainStageLifecycle.h"

#include <memory>

namespace playback::platform::windows {

class WindowsFmodGainStage final {
public:
    [[nodiscard]] bool apply(float gain, bool active) noexcept;
    [[nodiscard]] bool reset() noexcept;

private:
    void forgetStage() noexcept;

    core::audio::GainStageLifecycle             mLifecycle;
    std::shared_ptr<core::audio::GainRampState> mRamp;
    void*                                       mDspSystem{nullptr};
    void*                                       mMaster{nullptr};
    void*                                       mDsp{nullptr};
};

} // namespace playback::platform::windows
