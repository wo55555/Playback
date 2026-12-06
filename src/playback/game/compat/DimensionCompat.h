#pragma once

#if __has_include("mc/world/level/dimension/DimensionType.h")
#include "mc/world/level/dimension/DimensionType.h"
#else
#include "mc/deps/core/utility/AutomaticID.h"
#endif

#include <cstdint>
#include <type_traits>

namespace playback::game::compat {

template <class DimT = DimensionType>
[[nodiscard]] inline int32_t dimensionIdValue(DimT const& dim) noexcept {
    if constexpr (requires { dim.mValue; }) {
        return static_cast<int32_t>(dim.mValue);
    } else {
        return static_cast<int32_t>(dim.id);
    }
}

template <class DimT = DimensionType>
[[nodiscard]] inline DimT makeDimensionType(int32_t id) noexcept {
    if constexpr (std::is_constructible_v<DimT, int>) {
        return DimT{static_cast<int>(id)};
    } else {
        return DimT{id};
    }
}

} // namespace playback::game::compat
