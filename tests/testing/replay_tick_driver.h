#pragma once

#include "fakes/FakeGame.h"
#include "playback/core/replay/ReplayEngine.h"

#include <cstdint>
#include <stdexcept>

namespace playback::testing {

struct ReplayTestContext {
    game::fake::ScopedFakeContext owner;
    game::Context&                ctx{owner.get()};

    ReplayTestContext() {
        game::fake::setAllCapabilitiesAvailable(ctx, true);
        game::fake::setGameVersion(ctx, "1.26.60");
        game::fake::RecordingInputs inputs;
        inputs.protocolVersion = 944;
        game::fake::setRecordingInputs(ctx, inputs);
        game::StoragePaths paths;
        paths.worldsRoot = "memory/worlds";
        game::fake::setStoragePaths(ctx, paths);
        if (!game::isOk(game::client::probeStartup(ctx))) throw std::runtime_error("Replay startup probe failed");
        auto session            = game::client::sessionState(ctx);
        session.clientAvailable = true;
        session.leaveDone       = true;
        game::fake::setSessionState(ctx, session);
    }
};

inline void makeReadyReplayWorld(game::Context& ctx) {
    auto const launch  = game::fake::replayState(ctx).launchRequest;
    auto       session = game::client::sessionState(ctx);
    ++session.guard.sessionId;
    session.inWorld         = true;
    session.leaveDone       = false;
    session.worldReady      = true;
    session.networkReady    = true;
    session.readyToRender   = true;
    session.playerAvailable = true;
    if (launch) {
        session.levelId     = launch->levelId;
        session.worldName   = launch->worldName;
        session.dimensionId = session.guard.dimensionId = launch->initialDimensionId;
    }
    game::fake::setSessionState(ctx, session);
    game::fake::setLaunchWorldStatus(ctx, {game::world::LaunchWorldOutcome::Ready, {}, session.levelId});
}

inline void makeReadyReplayWorld(core::replay::WorldDriver& driver) {
    makeReadyReplayWorld(driver.context());
    // Settle launch independently of the replay clock.
    driver.tickWorldLifecycle(0.25f);
    driver.tickWorldLifecycle(0.25f);
}

inline void driveUpdate(core::replay::ReplayEngine& engine) {
    auto&      ctx = engine.context();
    auto const now = game::system::steadyNowNs(ctx) + 16'000'000;
    game::fake::setSteadyNowNs(ctx, now);
    engine.onClientUpdate({now, game::client::sessionState(ctx).guard});
}

inline void driveTick(core::replay::ReplayEngine& engine) {
    auto&      ctx = engine.context();
    auto const now = game::system::steadyNowNs(ctx) + 50'000'000;
    game::fake::setSteadyNowNs(ctx, now);
    engine.onClientTick(
        {static_cast<std::uint64_t>(now / 50'000'000), 0.05, now, game::client::sessionState(ctx).guard}
    );
}

inline void driveTicks(core::replay::ReplayEngine& engine, int count) {
    for (int i = 0; i < count; ++i) driveTick(engine);
}

inline void makeReadyReplayWorld(core::replay::ReplayEngine& engine) {
    makeReadyReplayWorld(engine.driver());
    driveUpdate(engine);
    driveTick(engine);
    driveUpdate(engine);
}

} // namespace playback::testing
