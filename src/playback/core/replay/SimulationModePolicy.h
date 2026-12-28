#pragma once

#include "playback/game/caps/SessionCap.h"

#include <cmath>
#include <cstdint>
#include <optional>

namespace playback::core::replay {

enum class SimulationModeDecision : std::uint8_t { Accept, Invalid, Busy };

struct SimulationModeTransition {
    SimulationModeDecision       decision{SimulationModeDecision::Accept};
    game::SimulationMode         nextMode{};
    std::optional<std::uint64_t> nextClaimedGrant{};
    std::optional<std::uint64_t> nextConsumedGrant{};
    bool                         simPausedChanged{false};
    bool                         levelPausedChanged{false};
    bool                         startingSession{false};
    bool                         clearSeekPending{};
};

[[nodiscard]] inline SimulationModeTransition planSimulationModeTransition(
    game::SimulationMode const&  previous,
    game::SimulationMode const&  requested,
    std::optional<std::uint64_t> claimedGrant,
    std::optional<std::uint64_t> consumedGrant,
    bool                         allowZeroGrantTick = true
) noexcept {
    SimulationModeTransition plan{SimulationModeDecision::Accept, previous, claimedGrant, consumedGrant};
    if (!std::isfinite(requested.timeScale) || requested.timeScale <= 0.f
        || (!requested.gateClientTicks && requested.grantTick)
        || (!allowZeroGrantTick && requested.grantTick && *requested.grantTick == 0u)) {
        plan.decision = SimulationModeDecision::Invalid;
        return plan;
    }
    if (requested.grantTick && previous.grantTick && requested.grantTick != previous.grantTick) {
        plan.decision = SimulationModeDecision::Busy;
        return plan;
    }

    plan.nextMode = requested;
    plan.startingSession = (!previous.isolated || !previous.joined) && requested.isolated && requested.joined;
    if (!requested.gateClientTicks || plan.startingSession) {
        plan.nextClaimedGrant.reset();
        plan.nextConsumedGrant.reset();
    }
    if (requested.grantTick
        && (requested.grantTick == plan.nextClaimedGrant || requested.grantTick == plan.nextConsumedGrant)) {
        plan.nextMode.grantTick.reset();
    }
    plan.simPausedChanged   = previous.paused != requested.paused;
    plan.levelPausedChanged = previous.levelPaused != requested.levelPaused;
    plan.clearSeekPending   = !requested.isolated || !requested.joined;
    return plan;
}

} // namespace playback::core::replay
