#pragma once

#include "fakes/FakeGame.h"
#include "playback/core/protocol/PacketModels.h"
#include "playback/core/replay/ReplayTypes.h"
#include "playback/game/caps/CameraPresentationCap.h"
#include "playback/game/caps/WorldTypes.h"

#include <optional>
#include <utility>

namespace playback::testing::fakes {

struct FakeWorldEnvironment {
    game::Context& ctx;

    void setWorld(game::WorldSample sample) const {
        auto inputs  = game::fake::recordingInputs(ctx);
        inputs.world = std::move(sample);
        game::fake::setRecordingInputs(ctx, std::move(inputs));
    }

    void setStartGame(
        core::protocol::StartGameEnvironmentValues const& values,
        core::protocol::SetTimePacketView                time
    ) const {
        auto  inputs         = game::fake::recordingInputs(ctx);
        auto& world          = inputs.world;
        world.timeOfDay      = time.time;
        world.rainLevel      = values.rainLevel;
        world.lightningLevel = values.lightningLevel;
        world.daylightCycle  = values.gameRuleDoDaylightCycle && !values.daylightLocked;
        world.weatherCycle   = values.gameRuleDoWeatherCycle;
        game::fake::setRecordingInputs(ctx, std::move(inputs));
    }

    [[nodiscard]] std::optional<game::EnvironmentState> applied() const {
        return game::fake::activeWorldEnvironment(ctx);
    }
};

} // namespace playback::testing::fakes
