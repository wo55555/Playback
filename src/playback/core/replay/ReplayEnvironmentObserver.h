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

// Reads the five StartGame environment values the PC session copies out of
// LevelSettings (ReplaySession.cpp:272-295) and applies them to state.
//
// The PC session reads the decoded LevelSettings object. A recorded payload is
// the manual StartGame body, so this walks that body: player identity, the
// LevelSettings prefix through rain and lightning, then the game-rule array.
// A missing or truncated payload applies the same defaults the session uses
// when no StartGame was recorded.
//
// Daylight lock follows the wire "Day Cycle Stop Time" field. The unlocked
// sentinel is -1; any other value is the frozen time of day, which the PC
// client surfaces as DaylightCycle::AlwaysDay or DaylightCycle::LockTime.
// AlwaysDay and LockTime are not separate values on the wire.
void applyStartGameEnvironment(ReplayEnvironmentState& state, std::string_view startGamePayload) noexcept;

} // namespace playback::core::replay
