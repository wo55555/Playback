#pragma once

#if __has_include("mc/world/level/dimension/DimensionType.h")
#include "mc/world/level/dimension/DimensionType.h"
#else
#include "mc/deps/core/utility/AutomaticID.h"
#endif

#include <cstdint>

namespace playback::game::compat {

template <class DimT = DimensionType>
[[nodiscard]] inline int32_t dimensionIdValue(DimT const& dim) noexcept {
    if constexpr (requires { dim.mValue; }) {
        return static_cast<int32_t>(dim.mValue);
    } else {
        return static_cast<int32_t>(dim.id);
    }
}

} // namespace playback::game::compat
