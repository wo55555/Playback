#pragma once

#include "playback/core/replay/ReplayEnvironmentState.h"

#include <string_view>

namespace playback::core::replay {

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
