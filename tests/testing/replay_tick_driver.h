#pragma once

#include "fakes/FakeGame.h"
#include "playback/core/replay/Replayer.h"

#include <chrono>
#include <cstdint>
#include <stdexcept>
#include <thread>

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
    session.inServer        = false;
    session.leaveDone       = false;
    session.worldReady      = true;
    session.networkReady    = true;
    session.readyToRender   = true;
    session.playerAvailable = true;
    session.gameType        = 6;
    if (launch) {
        session.levelId           = launch->levelId;
        session.worldName         = launch->worldName;
        session.guard.dimensionId = launch->initialDimensionId;
    }
    game::fake::setSessionState(ctx, session);
    game::fake::setLaunchWorldStatus(ctx, {game::NativeProgress::Ready, session.levelId, {}});
}

inline void makeReadyReplayWorld(core::replay::WorldDriver& driver) {
    makeReadyReplayWorld(driver.context());
    // Settle launch independently of the replay clock.
    driver.tickWorldLifecycle(0.25f);
    driver.tickWorldLifecycle(0.25f);
}

inline void driveUpdate(core::replay::Replayer& replayer) {
    auto&      ctx = replayer.context();
    auto const now = game::system::steadyNowNs(ctx) + 16'000'000;
    game::fake::setSteadyNowNs(ctx, now);
    replayer.onClientUpdate({now, game::client::sessionState(ctx).guard});
}

inline void driveTick(core::replay::Replayer& replayer) {
    auto&      ctx = replayer.context();
    auto const now = game::system::steadyNowNs(ctx) + 50'000'000;
    game::fake::setSteadyNowNs(ctx, now);
    replayer.onTick({static_cast<std::uint64_t>(now / 50'000'000), 0.05, now, game::client::sessionState(ctx).guard, {}});
}

inline void driveTicks(core::replay::Replayer& replayer, int count) {
    for (int i = 0; i < count; ++i) driveTick(replayer);
}

inline void makeReadyReplayWorld(core::replay::Replayer& replayer) {
    auto& ctx = replayer.context();
    makeReadyReplayWorld(ctx);
    replayer.onSessionChanged(game::client::sessionState(ctx));
    // Lifecycle updates measure real elapsed time and cap each step at 250 ms.
    driveUpdate(replayer);
    for (int i = 0; i < 4 && replayer.isActive() && !replayer.hasJoinedReplayWorld(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        driveUpdate(replayer);
    }
    if (!replayer.hasJoinedReplayWorld()) throw std::runtime_error("Replay world did not settle");
    driveTick(replayer);
    driveUpdate(replayer);
}

} // namespace playback::testing
