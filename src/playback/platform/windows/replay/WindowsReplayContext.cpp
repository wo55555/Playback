#include "playback/platform/windows/replay/WindowsReplayContext.h"

#include "playback/platform/windows/game/Services.h"
#include "playback/platform/windows/game/compat/ClientLevelCompat.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/dimension/Dimension.h"

#include <utility>

namespace playback::platform::windows::replay {

void WindowsReplayContext::publishObserverRenderState(CoreObserverRenderState state) {
    std::scoped_lock lock(stateMutex);
    observerRenderState = std::move(state);
    followViewActive.store(observerRenderState.followViewActive, std::memory_order_release);
    waitingForScreenClose.store(observerRenderState.waitingForScreenClose, std::memory_order_release);
}

CoreObserverRenderState WindowsReplayContext::snapshotObserverRenderState() const {
    std::scoped_lock lock(stateMutex);
    return observerRenderState;
}

IClientInstance* WindowsReplayContext::clientInstance() const noexcept {
    auto client = game::clientInstance();
    return client ? &client.value() : nullptr;
}

Level* WindowsReplayContext::replayLevel() const noexcept {
    auto level = game::clientLevel();
    return level && matchesReplayLevel(level.value()) ? &level.value() : nullptr;
}

Player* WindowsReplayContext::refreshReplayPlayerAndDimension() {
    auto*   client = clientInstance();
    auto*   level  = replayLevel();
    Player* player = client && level ? client->getLocalPlayer() : nullptr;
    if (player && &player->getLevel() != level) player = nullptr;

    auto const*      dimension = player ? &player->getDimension() : nullptr;
    std::scoped_lock lock(stateMutex);
    replayPlayer = player;
    replayDimension.store(dimension, std::memory_order_release);
    return player;
}

void WindowsReplayContext::captureNetworkContext(LegacyClientNetworkHandler& handler) {
    std::scoped_lock lock(stateMutex);
    networkHandler = &handler;
}

void WindowsReplayContext::clearNetworkContext() {
    std::scoped_lock lock(stateMutex);
    networkHandler = nullptr;
}

bool WindowsReplayContext::isInjectingPacket(Packet const* packet) const noexcept {
    return packet && injectingPacket.load(std::memory_order_acquire) == packet;
}

WindowsReplayContext::InjectionGuard::InjectionGuard(WindowsReplayContext& context, Packet const* packet) noexcept
: mInjectingPacket(context.injectingPacket) {
    mInjectingPacket.store(packet, std::memory_order_release);
}

WindowsReplayContext::InjectionGuard::~InjectionGuard() { mInjectingPacket.store(nullptr, std::memory_order_release); }

bool WindowsReplayContext::isReplayWorldLevelId(std::string_view levelId) const {
    auto const profile = dimensionProfile.load(std::memory_order_acquire);
    return profile && !levelId.empty() && levelId == profile->replayLevelId;
}

bool WindowsReplayContext::matchesReplayLevel(Level const& level) const {
    return (sessionActive.load(std::memory_order_acquire) || cleanupPending.load(std::memory_order_acquire))
        && isReplayWorldLevelId(level.getLevelId());
}

bool WindowsReplayContext::shouldSuppressServerSubTick(Level& level) noexcept {
    if (!isolatingReplayWorld.load(std::memory_order_acquire) || !joined.load(std::memory_order_acquire)
        || dimensionTransitionPending.load(std::memory_order_acquire) || cleanupPending.load(std::memory_order_acquire)
        || !isReplayWorldLevelId(level.getLevelId())) {
        return false;
    }

    int allowed = allowedServerSubTicks.load(std::memory_order_acquire);
    while (allowed > 0) {
        if (allowedServerSubTicks.compare_exchange_weak(allowed, allowed - 1, std::memory_order_acq_rel)) return false;
    }
    return true;
}

void WindowsReplayContext::allowServerSubTicks(int count) noexcept {
    if (count <= 0) return;
    int current = allowedServerSubTicks.load(std::memory_order_acquire);
    while (current < count && !allowedServerSubTicks.compare_exchange_weak(current, count, std::memory_order_acq_rel)) {
    }
}

void WindowsReplayContext::setReplayLevelId(std::string levelId) {
    std::scoped_lock lock(stateMutex);
    if (levelId.empty()) {
        dimensionProfile.store(nullptr, std::memory_order_release);
        return;
    }
    if (isReplayWorldLevelId(levelId)) return;

    // Registrations belong to a single level; a new identity starts with an empty registration set.
    auto profile           = std::make_shared<ReplayDimensionProfile>();
    profile->replayLevelId = std::move(levelId);
    dimensionProfile.store(std::move(profile), std::memory_order_release);
}

std::string WindowsReplayContext::replayLevelId() const {
    auto const profile = dimensionProfile.load(std::memory_order_acquire);
    return profile ? profile->replayLevelId : std::string{};
}

void WindowsReplayContext::resetForSessionEnd() {
    std::scoped_lock lock(stateMutex);
    isolatingReplayWorld       = false;
    sessionActive              = false;
    joined                     = false;
    cleanupPending             = false;
    dimensionTransitionPending = false;
    worldReady                 = false;
    levelSimFrozen             = false;
    paused                     = false;
    exportTimelineActive       = false;
    observerRenderState        = {};
    followViewActive           = false;
    waitingForScreenClose      = false;
    weatherRendererNeedsPrime  = false;
    allowedServerSubTicks      = 0;
    seekFinishCount            = 0;
    replayDimension            = nullptr;
    injectingPacket            = nullptr;
    dimensionProfile.store(nullptr, std::memory_order_release);
    replayPlayer   = nullptr;
    networkHandler = nullptr;
    screenModel.reset();
    recordedLocalPlayerId.reset();
    dirtySnapshotColumns.clear();
    lastPrimedWeatherPos.reset();
    memorySoundSlot          = 0;
    divertFollowedHudItem    = nullptr;
    beforeInjectLevelChunk   = nullptr;
    rollbackInjectLevelChunk = nullptr;
}

} // namespace playback::platform::windows::replay
