#pragma once

#include <cstdint>

namespace playback::core::model {

enum class CameraKeyframeMode : uint8_t {
    Interpolated = 0,
    FirstPerson  = 1,
    ThirdPerson  = 2,
};

} // namespace playback::core::model
