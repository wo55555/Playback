#pragma once
#include "playback/game/System.h"
#include "playback/game/caps/WorldTypes.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace playback::game {
struct SessionState {
    WorldGuard guard{};
    bool inWorld{}, worldReady{}, networkReady{}, inServer{};
    bool loadingScreenVisible{}, waitingForDimensionAck{}, playerAvailable{}, clientAvailable{};
    bool readyToRender{}, leaveDone{}, localIdentityTrusted{}, screenOpen{}, replayPreview{};
    std::uint64_t connectionId{};
    std::int64_t localActorId{};
    std::uint64_t localRuntimeId{};
    std::optional<UuidBytes> localPlayerUuid;
    std::int32_t gameType{}, localViewSampleRate{};
    std::string worldName, levelId, screenName;
};
struct TickSample {
    std::uint64_t tickIndex{};
    double deltaSeconds{};
    std::int64_t steadyTimeNs{};
    WorldGuard guard{};
    std::optional<std::uint64_t> offlineTick;
};
struct ClientUpdateSample { std::int64_t steadyTimeNs{}; WorldGuard guard{}; };
struct SimulationMode {
    bool isolated{}, joined{}, suppressServerSubTick{}, paused{}, levelPaused{};
    bool exportTimeline{}, gateClientTicks{};
    float timeScale{1.f};
    std::optional<std::uint64_t> grantTick;
};
namespace client {
[[nodiscard]] Status setSimulationMode(Context&, SimulationMode const&);
[[nodiscard]] Result<Ticket> postToGameThread(Context&, WorldGuard, std::function<void()> task,
                                              std::function<void(TaskOutcome)> completion);
[[nodiscard]] CapabilityBits capabilityBits(Context&) noexcept;
[[nodiscard]] CapabilitySnapshot capabilities(Context&);
[[nodiscard]] SessionState sessionState(Context&);
}
namespace world {
[[nodiscard]] Result<bool> isWorldReady(Context&, WorldGuard);
[[nodiscard]] Result<DimensionProfile> readDimensionProfile(Context&, WorldGuard);
[[nodiscard]] Result<std::optional<std::string>> readDimensionDefinitions(Context&, WorldGuard);
[[nodiscard]] Status installDimensionDefinition(Context&, WorldGuard, DimensionProfile const&);
[[nodiscard]] Status registerDimension(Context&, WorldGuard, DimensionProfile const&);
[[nodiscard]] Status launchReplayWorld(Context&, LaunchWorldRequest const&);
[[nodiscard]] Result<LaunchStatus> launchStatus(Context&);
[[nodiscard]] Status leaveReplayWorld(Context&, WorldGuard);
[[nodiscard]] Status changeDimension(Context&, WorldGuard, DimensionChangeRequest const&);
[[nodiscard]] Result<DimensionStatus> dimensionStatus(Context&);
[[nodiscard]] Status deleteReplayWorld(Context&, std::string_view levelId);
[[nodiscard]] Status retryDimensionChangeAck(Context&, WorldGuard);
}
}
