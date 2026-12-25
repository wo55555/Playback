#pragma once

#include "playback/core/model/Vec3.h"
#include "playback/core/recording/CaptureValues.h"
#include "playback/core/recording/RecordingTypes.h"

#include <cstdint>
#include <optional>

namespace playback::core::recording {

class RecordingCameraSampler {
public:
    [[nodiscard]] std::optional<RecordingCameraSample> sample(
        std::optional<core::model::Vec3> rawEye,
        std::optional<float>             rawFov,
        CameraPose const&                livePose,
        CameraPose const*                pinnedPose    = nullptr,
        CameraPose const*                sleepingView  = nullptr,
        bool                             foreignCamera = false
    ) noexcept;
    void resetCache() noexcept { mLast.reset(); }

private:
    std::optional<RecordingCameraSample> mLast;
};

} // namespace playback::core::recording
