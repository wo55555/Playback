#include "WindowsGameRuntime.h"

#include "playback/core/protocol/PacketIds.h"
#include "playback/game/Services.h"
#include "playback/game/compat/DimensionCompat.h"
#include "playback/packet/PacketLifecycle.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/game/IMinecraftGame.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/entity/components/LocalPlayerDimensionWaitComponent.h"
#include "mc/legacy/ActorRuntimeID.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/dimension/Dimension.h"
#include "mc/world/level/storage/LevelData.h"

#include <bit>

namespace playback::platform::windows {

ports::RuntimeCapabilities WindowsGameRuntime::capabilities() const noexcept {
    return {.packetCapture = true, .packetCodec = true, .clientTick = true, .nativeSpatialAudio = true};
}

void WindowsGameRuntime::setFovProvider(FovProvider provider) {
    std::lock_guard lock(mCallbackMutex);
    mFovProvider.swap(provider);
}

void WindowsGameRuntime::markGameThread() noexcept { mGameThreadId.store(std::this_thread::get_id()); }

bool WindowsGameRuntime::isOnGameThread() const noexcept { return mGameThreadId.load() == std::this_thread::get_id(); }

void WindowsGameRuntime::enqueueGameThread(GameThreadTask task) {
    if (!task) return;
    std::lock_guard lock(mTaskMutex);
    mTasks.push_back(std::move(task));
}

void WindowsGameRuntime::drainGameThreadTasks() {
    std::vector<GameThreadTask> tasks;
    {
        std::lock_guard lock(mTaskMutex);
        tasks.swap(mTasks);
    }
    for (auto& task : tasks) task();
}

uint64_t WindowsGameRuntime::worldSessionId() const noexcept { return mWorldSessionId.load(); }

uint64_t WindowsGameRuntime::bumpWorldSession() noexcept { return ++mWorldSessionId; }

void WindowsGameRuntime::setWorldSessionId(uint64_t id) noexcept { mWorldSessionId.store(id); }

void WindowsGameRuntime::setInboundPacketObserver(InboundPacketObserver observer) {
    std::lock_guard lock(mCallbackMutex);
    mInboundPacketObserver.swap(observer);
}

void WindowsGameRuntime::emitObservedInboundPacket(ports::ObservedInboundPacket packet) {
    bool const preWorldPassive = packet::describePacketLifecycle(packet.packetId).isConfiguration()
                              || packet.packetId == core::protocol::PacketIds::ChangeDimension
                              || packet.packetId == core::protocol::PacketIds::SetTime
                              || packet.packetId == core::protocol::PacketIds::PlayerList
                              || packet.packetId == core::protocol::PacketIds::PlayerSkin;
    if (!isPacketCaptureEnabled() && !preWorldPassive) return;
    InboundPacketObserver observer;
    {
        std::lock_guard lock(mCallbackMutex);
        observer = mInboundPacketObserver;
    }
    if (observer) observer(std::move(packet));
}

void WindowsGameRuntime::setPacketCaptureEnabled(bool active) { mPacketCaptureEnabled.store(active); }

bool WindowsGameRuntime::isPacketCaptureEnabled() const noexcept { return mPacketCaptureEnabled.load(); }

bool WindowsGameRuntime::isInWorld() const noexcept {
    auto const client = game::clientInstance();
    return client && client->getLocalPlayer() != nullptr;
}

bool WindowsGameRuntime::isInServer() const noexcept {
    auto const client = game::clientInstance();
    return client && client->getMinecraftGame_DEPRECATED().isInServer();
}

ports::LocalIdentitySnapshot WindowsGameRuntime::readLocalIdentity() const {
    ports::LocalIdentitySnapshot identity;
    auto const                   client = game::clientInstance();
    auto*                        player = client ? client->getLocalPlayer() : nullptr;
    if (!player) return identity;

    identity.worldSessionId  = worldSessionId();
    identity.uniqueId        = player->getOrCreateUniqueID().rawID;
    identity.runtimeId       = player->getRuntimeID().rawID;
    identity.uuid            = std::bit_cast<std::array<uint8_t, 16>>(player->getUuid());
    identity.name            = player->getRealName();
    identity.playerAvailable = true;
    return identity;
}

ports::LivePose WindowsGameRuntime::readLivePose() const {
    ports::LivePose pose;
    auto const      client = game::clientInstance();
    auto*           player = client ? client->getLocalPlayer() : nullptr;
    if (!player) return pose;

    auto const position = player->getPosition();
    auto const rotation = player->getRotation();
    pose.x              = position.x;
    pose.y              = position.y;
    pose.z              = position.z;
    pose.yaw            = rotation.y;
    pose.pitch          = rotation.x;
    pose.onGround       = player->isOnGround();

    FovProvider provider;
    {
        std::lock_guard lock(mCallbackMutex);
        provider = mFovProvider;
    }
    pose.fov         = provider ? provider() : 70.0f;
    pose.valid       = true;
    pose.hasPosition = true;
    pose.hasRotation = true;
    pose.hasFov      = pose.fov > 1.0f && pose.fov < 179.0f;
    pose.hasGrounded = true;
    return pose;
}

ports::ActiveWorldIdentity WindowsGameRuntime::activeWorldIdentity() const {
    ports::ActiveWorldIdentity identity{
        .worldSessionId = worldSessionId(),
        .isRemoteServer = isInServer(),
    };
    if (!isInWorld()) return identity;
    if (auto const level = game::clientLevel()) {
        identity.levelId   = level->getLevelId();
        identity.worldName = level->getLevelData().mLevelName;
    }
    return identity;
}

std::string WindowsGameRuntime::topScreenName() const {
    auto const client = game::clientInstance();
    return client ? client->getTopScreenName() : "";
}

ports::DimensionTransitionSnapshot WindowsGameRuntime::readDimensionTransitionSnapshot() const noexcept {
    ports::DimensionTransitionSnapshot snapshot;
    auto const                         client = game::clientInstance();
    if (!client) return snapshot;

    snapshot.clientAvailable = true;
    snapshot.loadingScreenVisible =
        client->isShowingLoadingScreen() || client->isShowingProgressScreen() || client->isShowingWorldProgressScreen();
    snapshot.readyToRender = client->isReadyToRender();

    auto* player = client->getLocalPlayer();
    if (!player) return snapshot;
    snapshot.playerAvailable  = true;
    snapshot.localDimensionId = game::compat::dimensionIdValue(player->getDimensionId());
    auto const wait           = player->getEntityContext().tryGetComponent<LocalPlayerDimensionWaitComponent>();
    snapshot.waitingForAck    = wait && wait->mWaitingForServerDimensionChangeAcknowledgment;
    if (game::clientLevel()) {
        auto& dim                   = player->getDimension();
        snapshot.dimensionMinHeight = static_cast<int32_t>(dim.mHeightRange->mMin);
        snapshot.dimensionMaxHeight = static_cast<int32_t>(dim.mHeightRange->mMax);
        snapshot.dimensionName      = *dim.mName;
    }
    return snapshot;
}

void WindowsGameRuntime::requestDimensionTeleport(ports::DimensionTeleportRequest request, Completion onComplete) {
    if (onComplete) onComplete({request.generation, ports::DimensionTeleportStatus::Failed});
}

void WindowsGameRuntime::launchWorldAsync(std::string, core::replay::ReplayWorldSpec, LaunchWorldCallback onResult) {
    if (onResult) onResult(false, "Replay runtime not wired yet");
}

void WindowsGameRuntime::applyWorldTimeAsync(int32_t, EnvApplyCallback onComplete, ports::WorldWriteGuard const&) {
    if (onComplete) onComplete(false);
}

void WindowsGameRuntime::pinWeatherAsync(
    float,
    float,
    float,
    EnvApplyCallback onComplete,
    ports::WorldWriteGuard const&
) {
    if (onComplete) onComplete(false);
}

void WindowsGameRuntime::setDaylightCycleStoppedAsync(
    bool,
    EnvApplyCallback onComplete,
    ports::WorldWriteGuard const&
) {
    if (onComplete) onComplete(false);
}

} // namespace playback::platform::windows
