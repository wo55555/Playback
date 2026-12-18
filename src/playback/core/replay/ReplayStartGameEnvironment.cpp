#include "playback/core/replay/ReplayStartGameEnvironment.h"

#include "playback/core/protocol/PacketCodec.h"

namespace playback::core::replay {

void applyStartGameEnvironment(ReplayEnvironmentState& state, std::string_view startGamePayload) noexcept {
    // ReplaySession.cpp:272-276. These are the values applied when StartGame is absent.
    protocol::StartGameEnvironmentValues values;
    if (!startGamePayload.empty()) {
        protocol::StartGameEnvironmentValues parsed;
        if (protocol::parseStartGameEnvironment(startGamePayload, parsed)) {
            values = parsed;
        }
    }
    // ReplaySession.cpp:277-295. A locked cycle forces the applied daylight rule
    // false inside ReplayEnvironmentState::applyStartGame, matching the session
    // leaving gameRuleDoDaylightCycle at its default when daylightLocked is set.
    state.applyStartGame(
        values.daylightLocked,
        values.gameRuleDoDaylightCycle,
        values.gameRuleDoWeatherCycle,
        values.rainLevel,
        values.lightningLevel
    );
}

} // namespace playback::core::replay
