#pragma once

#include <cstdint>

namespace playback::core::replay {

enum class ReplayWeatherMode : uint8_t {
    Recorded = 0,
    Clear    = 1,
    Overcast = 2,
    Rain     = 3,
    Snow     = 4,
    Thunder  = 5,
};

} // namespace playback::core::replay
