#pragma once

#include "playback/game/caps/SessionCap.h"

#include <cmath>
#include <cstdint>
#include <optional>

namespace playback::core::replay {

[[nodiscard]] constexpr bool isNonSpectatorSession(game::SessionState const& s) noexcept {
    return s.inWorld && s.playerAvailable && s.gameType >= 0 && s.gameType != 6;
}

[[nodiscard]] constexpr bool
isNonSpectatorInteractiveSession(game::SessionState const& s, game::SimulationMode const& mode) noexcept {
    return !mode.exportTimeline && isNonSpectatorSession(s);
}

[[nodiscard]] inline bool
hasSessionStateChanged(game::SessionState const& a, game::SessionState const& b) noexcept {
    return a.guard != b.guard || a.networkReady != b.networkReady || a.inWorld != b.inWorld
        || a.inServer != b.inServer || a.playerAvailable != b.playerAvailable || a.worldReady != b.worldReady
        || a.screenOpen != b.screenOpen || a.screenName != b.screenName
        || a.onStartMenu != b.onStartMenu || a.startMenuOnStack != b.startMenuOnStack
        || a.screenModelReady != b.screenModelReady || a.scheduledPopCount != b.scheduledPopCount
        || a.loadingScreenVisible != b.loadingScreenVisible
        || a.waitingForDimensionAck != b.waitingForDimensionAck || a.leaveDone != b.leaveDone
        || a.localRuntimeId != b.localRuntimeId || a.gameType != b.gameType
        || a.replayPreview != b.replayPreview || a.levelId != b.levelId || a.worldName != b.worldName;
}

/// Canonical allowZeroGrantTick setting for live platform ClientSessionDriver
/// implementations. Offline render tick tokens start at 1 and skip 0 (see
/// OfflineRenderClockState), so both Windows and Android drivers reject
/// grantTick == 0. planSimulationModeTransition keeps default true for existing
/// policy unit tests that assert default-parameter acceptance of grantTick == 0.
inline constexpr bool kPlatformAllowZeroGrantTick = false;

/// Outcome of applying a platform's native Level::setSimPaused transition.
enum class LevelSimPauseApplyResult : std::uint8_t { Applied, NoLevel, Failed };

/// Two-phase atomic commit contract for ClientSessionDriver::setSimulationMode:
///   1. Plan under the context mutex via planSimulationModeTransition without
///      mutating c.simulation, claimedGrant, consumedGrant, seekPending, or
///      observerPulse.
///   2. Apply native side effects (offline tick gate, Level::setSimPaused,
///      isolation, timeScale, sim pause) BEFORE committing any state. Commit
///      only when shouldCommitLevelSimPause(result, next.levelPaused) holds:
///      either Applied, or NoLevel && !next.levelPaused (teardown reset must
///      commit so levelPaused cannot leak into the next normal world). On
///      failure, roll back partial native side effects and return
///      ErrorCode::Failed with zero state committed so the next tick retries.
///   3. Under the context mutex, commit c.simulation, claimedGrant (if tracked),
///      consumedGrant, observerPulse reset (Windows), and clearSeekPending
///      (Android).
[[nodiscard]] constexpr bool
shouldCommitLevelSimPause(LevelSimPauseApplyResult result, bool requestedLevelPaused) noexcept {
    return result == LevelSimPauseApplyResult::Applied
        || (result == LevelSimPauseApplyResult::NoLevel && !requestedLevelPaused);
}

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
