#pragma once

#include "playback/core/replay/ReplayEnvironmentState.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace playback::core::replay {

// Disposition of one recorded payload. consumed means the packet must not be forwarded.
// rewritten is set only when the original bytes must be replaced before forwarding.
struct ObserveResult {
    bool                       consumed{false};
    bool                       weatherEventChanged{false};
    bool                       cycleRuleFiltered{false};
    std::optional<std::string> rewritten{};
};

// Maps recorded environment packets onto ReplayEnvironmentState the same way the PC
// session does. Daylight swallow flags are session state, so the caller passes them in.
class ReplayEnvironmentObserver {
public:
    explicit ReplayEnvironmentObserver(ReplayEnvironmentState& state) noexcept;

    [[nodiscard]] ObserveResult observe(
        uint16_t         packetId,
        std::string_view payload,
        bool             processingSnapshot      = false,
        bool             chunkInjectionPending   = false,
        bool             timelineChunksStreaming = false
    );

private:
    ReplayEnvironmentState& mState;
};

} // namespace playback::core::replay
