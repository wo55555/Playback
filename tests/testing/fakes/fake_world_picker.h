#pragma once

#include "playback/ports/IWorldPicker.h"

#include <array>
#include <cstdint>
#include <optional>
#include <unordered_map>

namespace playback::testing::fakes {

class FakeWorldPicker final : public ports::IWorldPicker {
public:
    [[nodiscard]] std::optional<std::array<int, 3>> pickBlock(
        std::array<float, 3> const& origin,
        std::array<float, 3> const& direction,
        float                       maxDistance
    ) const override {
        lastOrigin      = origin;
        lastDirection   = direction;
        lastMaxDistance = maxDistance;
        ++pickRequests;
        return syncResult;
    }

    [[nodiscard]] uint64_t requestBlockPick(
        std::array<float, 3> const& origin,
        std::array<float, 3> const& direction,
        float                       maxDistance
    ) override {
        lastOrigin      = origin;
        lastDirection   = direction;
        lastMaxDistance = maxDistance;
        ++pickRequests;
        return nextToken++;
    }

    [[nodiscard]] ports::BlockPickResult pollBlockPick(uint64_t token) const override {
        if (auto const it = asyncResults.find(token); it != asyncResults.end()) {
            return it->second;
        }
        return defaultAsyncResult;
    }

    std::optional<std::array<int, 3>>                    syncResult;
    std::unordered_map<uint64_t, ports::BlockPickResult> asyncResults;
    ports::BlockPickResult                               defaultAsyncResult;
    uint64_t                                             nextToken{1};

    mutable int                  pickRequests{0};
    mutable std::array<float, 3> lastOrigin{0.0f, 0.0f, 0.0f};
    mutable std::array<float, 3> lastDirection{0.0f, 0.0f, 1.0f};
    mutable float                lastMaxDistance{0.0f};
};

} // namespace playback::testing::fakes
