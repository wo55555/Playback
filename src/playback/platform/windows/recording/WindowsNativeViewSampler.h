#pragma once

#include "playback/ports/NativeRecordingPorts.h"

namespace playback::platform::windows::recording {

class WindowsNativeViewSampler final : public ports::INativeViewSampler {
public:
    static void                publishRenderedFov(float fov) noexcept;
    [[nodiscard]] static float latestRenderedFov() noexcept;

    [[nodiscard]] ports::RecordingViewRotation readLocalViewRotation() const override;
    [[nodiscard]] int                          localViewSampleRate() const noexcept override;
    [[nodiscard]] std::optional<ports::RecordingCameraSample>
         captureCameraSample(ports::LivePose const* pinnedPose) const override;
    void resetCameraSampleCache() override {}
};

} // namespace playback::platform::windows::recording
