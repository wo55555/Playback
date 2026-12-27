#pragma once
#include "playback/game/System.h"
#include "playback/game/caps/WorldTypes.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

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
    std::int32_t gameType{-1}, localViewSampleRate{};
    std::string worldName, levelId, screenName;
    bool onStartMenu{}, startMenuOnStack{}, screenModelReady{};
    std::int32_t scheduledPopCount{};
};
[[nodiscard]] constexpr bool isNonSpectatorSession(SessionState const& s) noexcept {
    return s.inWorld && s.playerAvailable && s.gameType >= 0 && s.gameType != 6;
}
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
    bool dimensionTransitionPending{};
};
[[nodiscard]] constexpr bool
isNonSpectatorInteractiveSession(SessionState const& s, SimulationMode const& mode) noexcept {
    return !mode.exportTimeline && isNonSpectatorSession(s);
}
[[nodiscard]] inline bool
hasSessionStateChanged(SessionState const& a, SessionState const& b) noexcept {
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
[[nodiscard]] constexpr bool isReturnToStartPoppableScreen(std::string_view screenName) noexcept {
    return screenName == "play_screen" || screenName.starts_with("ui://");
}

class IClientSessionCap {
public:
    virtual ~IClientSessionCap() = default;
    [[nodiscard]] virtual Status setSimulationMode(SimulationMode const&) = 0;
    [[nodiscard]] virtual Result<Ticket> postToGameThread(WorldGuard, std::function<void()> task,
                                                          std::function<void(TaskOutcome)> completion) = 0;
    [[nodiscard]] virtual CapabilityBits capabilityBits() noexcept = 0;
    [[nodiscard]] virtual CapabilitySnapshot capabilities() = 0;
    [[nodiscard]] virtual SessionState sessionState() = 0;
    // Pop only if the current top screen name matches one of the supplied names.
    [[nodiscard]] virtual bool popTopScreenIfExpected(std::span<std::string_view const>) = 0;
};
[[nodiscard]] IClientSessionCap& clientSessionCap(Context&) noexcept;

struct LaunchConfigPayloads {
    std::string startGame;
    std::string itemRegistry;
    std::string resourcePacksInfo;
    std::string resourcePackStack;
    bool        enableServerResourcePacks{};
};

class IWorldSessionCap {
public:
    virtual ~IWorldSessionCap() = default;
    [[nodiscard]] virtual Result<bool> isWorldReady(WorldGuard) = 0;
    [[nodiscard]] virtual Result<DimensionProfile> readDimensionProfile(WorldGuard) = 0;
    [[nodiscard]] virtual Result<std::optional<std::string>> readDimensionDefinitions(WorldGuard) = 0;
    [[nodiscard]] virtual Status installDimensionDefinition(WorldGuard, DimensionProfile const&) = 0;
    [[nodiscard]] virtual Status registerDimension(WorldGuard, DimensionProfile const&) = 0;
    [[nodiscard]] virtual Status prepareReplayLaunchConfig(LaunchConfigPayloads const&) = 0;
    [[nodiscard]] virtual Status clearReplayLaunchConfig() = 0;
    [[nodiscard]] virtual Status launchReplayWorld(LaunchWorldRequest const&) = 0;
    // Cancel only this launch; retain its identity for guarded leave if native entry races cancellation.
    [[nodiscard]] virtual Status cancelPendingReplayLaunch(std::string_view levelId) = 0;
    [[nodiscard]] virtual Result<LaunchStatus> launchStatus() = 0;
    [[nodiscard]] virtual Status leaveReplayWorld(WorldGuard) = 0;
    [[nodiscard]] virtual Status changeDimension(WorldGuard, DimensionChangeRequest const&) = 0;
    [[nodiscard]] virtual Result<DimensionStatus> dimensionStatus() = 0;
    [[nodiscard]] virtual Status deleteReplayWorld(std::string_view levelId) = 0;
    [[nodiscard]] virtual Status retryDimensionChangeAck(WorldGuard) = 0;
};
[[nodiscard]] IWorldSessionCap& worldSessionCap(Context&) noexcept;

namespace client {
[[nodiscard]] inline Status setSimulationMode(Context& ctx, SimulationMode const& mode) { return clientSessionCap(ctx).setSimulationMode(mode); }
[[nodiscard]] inline Result<Ticket> postToGameThread(Context& ctx, WorldGuard guard, std::function<void()> task, std::function<void(TaskOutcome)> completion) { return clientSessionCap(ctx).postToGameThread(guard, std::move(task), std::move(completion)); }
[[nodiscard]] inline CapabilityBits capabilityBits(Context& ctx) noexcept { return clientSessionCap(ctx).capabilityBits(); }
[[nodiscard]] inline CapabilitySnapshot capabilities(Context& ctx) { return clientSessionCap(ctx).capabilities(); }
[[nodiscard]] inline SessionState sessionState(Context& ctx) { return clientSessionCap(ctx).sessionState(); }
[[nodiscard]] inline bool popTopScreenIfExpected(Context& ctx, std::span<std::string_view const> names) {
    return clientSessionCap(ctx).popTopScreenIfExpected(names);
}
}
namespace world {
[[nodiscard]] inline Result<bool> isWorldReady(Context& ctx, WorldGuard guard) { return worldSessionCap(ctx).isWorldReady(guard); }
[[nodiscard]] inline Result<DimensionProfile> readDimensionProfile(Context& ctx, WorldGuard guard) { return worldSessionCap(ctx).readDimensionProfile(guard); }
[[nodiscard]] inline Result<std::optional<std::string>> readDimensionDefinitions(Context& ctx, WorldGuard guard) { return worldSessionCap(ctx).readDimensionDefinitions(guard); }
[[nodiscard]] inline Status installDimensionDefinition(Context& ctx, WorldGuard guard, DimensionProfile const& profile) { return worldSessionCap(ctx).installDimensionDefinition(guard, profile); }
[[nodiscard]] inline Status registerDimension(Context& ctx, WorldGuard guard, DimensionProfile const& profile) { return worldSessionCap(ctx).registerDimension(guard, profile); }
[[nodiscard]] inline Status prepareReplayLaunchConfig(Context& ctx, LaunchConfigPayloads const& payloads) {
    return worldSessionCap(ctx).prepareReplayLaunchConfig(payloads);
}
[[nodiscard]] inline Status clearReplayLaunchConfig(Context& ctx) {
    return worldSessionCap(ctx).clearReplayLaunchConfig();
}
[[nodiscard]] inline Status launchReplayWorld(Context& ctx, LaunchWorldRequest const& request) { return worldSessionCap(ctx).launchReplayWorld(request); }
[[nodiscard]] inline Status cancelPendingReplayLaunch(Context& ctx, std::string_view levelId) {
    return worldSessionCap(ctx).cancelPendingReplayLaunch(levelId);
}
[[nodiscard]] inline Result<LaunchStatus> launchStatus(Context& ctx) { return worldSessionCap(ctx).launchStatus(); }
[[nodiscard]] inline Status leaveReplayWorld(Context& ctx, WorldGuard guard) { return worldSessionCap(ctx).leaveReplayWorld(guard); }
[[nodiscard]] inline Status changeDimension(Context& ctx, WorldGuard guard, DimensionChangeRequest const& request) { return worldSessionCap(ctx).changeDimension(guard, request); }
[[nodiscard]] inline Result<DimensionStatus> dimensionStatus(Context& ctx) { return worldSessionCap(ctx).dimensionStatus(); }
[[nodiscard]] inline Status deleteReplayWorld(Context& ctx, std::string_view levelId) { return worldSessionCap(ctx).deleteReplayWorld(levelId); }
[[nodiscard]] inline Status retryDimensionChangeAck(Context& ctx, WorldGuard guard) { return worldSessionCap(ctx).retryDimensionChangeAck(guard); }
}
}
