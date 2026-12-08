#pragma once

#include <array>
#include <cstdint>
#include <optional>

namespace playback::ports {

enum class BlockPickState : uint8_t { Idle, Pending, Hit, Miss };

struct BlockPickResult {
    BlockPickState     state{BlockPickState::Idle};
    std::array<int, 3> blockPos{0, 0, 0};
};

class IWorldPicker {
public:
    virtual ~IWorldPicker() = default;
    [[nodiscard]] virtual std::optional<std::array<int, 3>> pickBlock(
        std::array<float, 3> const& origin,
        std::array<float, 3> const& direction,
        float                       maxDistance
    ) const = 0;
    [[nodiscard]] virtual uint64_t requestBlockPick(
        std::array<float, 3> const& origin,
        std::array<float, 3> const& direction,
        float                       maxDistance
    ) = 0;
    [[nodiscard]] virtual BlockPickResult pollBlockPick(uint64_t token) const = 0;
};

} // namespace playback::ports
