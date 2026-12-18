#include "WindowsReplayHost.h"

#include "WindowsNativeChunkInjection.h"
#include "WindowsNativeEntityView.h"
#include "WindowsNativeObserverCamera.h"
#include "WindowsNativeWorldLaunch.h"
#include "WindowsReplayContext.h"
#include "playback/core/replay/ReplayEngine.h"
#include "playback/platform/windows/game/compat/DimensionCompat.h"
#include "playback/platform/windows/runtime/WindowsGameRuntime.h"

#include "mc/world/actor/player/Player.h"

#include <atomic>

namespace playback::platform::windows::replay {

void WindowsReplayHost::onLevelStartJoin() {
    mRuntime->bumpWorldSession();
    mWorldLaunch->onLevelStartJoin();
}

void WindowsReplayHost::onLevelJoinCancelled() { mWorldLaunch->onLevelJoinCancelled(); }

void WindowsReplayHost::onLevelJoined(Player& player) { mWorldLaunch->onLevelJoined(player); }

void WindowsReplayHost::onLevelExit() {
    mRuntime->bumpWorldSession();
    mWorldLaunch->onLevelExit();
    mContext->clearNetworkContext();
    mChunkInjection->attachToContext();
    mEntityView->attachToContext();
}

bool WindowsReplayHost::matchesReplayLevel(Level const& level) const { return mContext->matchesReplayLevel(level); }

void WindowsReplayHost::stop() { requestStop(); }

// The legacy bridge methods only service native work. Unified ingress owns engine advancement.
void WindowsReplayHost::tick() {
    updateControlPlane();
    mObserverCamera->processPendingBlockPicks();
}

void WindowsReplayHost::updateControlPlane() {
    mRuntime->markGameThread();
    mRuntime->drainGameThreadTasks();
}

void WindowsReplayHost::onClientTick(game::TickSample const& sample) {
    tick();
    mEngine->onClientTick(sample);
    syncObserverRenderStateToContext();
}

void WindowsReplayHost::onClientUpdate(game::ClientUpdateSample const& sample) {
    updateControlPlane();
    mEngine->onClientUpdate(sample);
    syncObserverRenderStateToContext();
}

void WindowsReplayHost::onSessionChanged(game::SessionState const& session) {
    // Re-enable can reuse a recording runtime whose session counter has already advanced.
    mRuntime->setWorldSessionId(session.guard.sessionId);
    mEngine->onSessionChanged(session);
}

void WindowsReplayHost::tryFinalizeWorldCleanup() { mWorldLaunch->tryFinalizeWorldCleanup(); }

bool WindowsReplayHost::shouldSuppressServerSubTick(Level& level) noexcept {
    return mContext->shouldSuppressServerSubTick(level);
}

bool WindowsReplayHost::isIsolatingReplayWorld() const noexcept {
    return mContext->isolatingReplayWorld.load(std::memory_order_acquire);
}

bool WindowsReplayHost::isReplayWorldCleanupPending() const noexcept {
    return mWorldLaunch->isReplayWorldCleanupPending();
}

void WindowsReplayHost::allowServerSubTicks(int count) noexcept { mContext->allowServerSubTicks(count); }

bool WindowsReplayHost::hasPendingObserverServerSync() const noexcept {
    return mObserverCamera->hasPendingObserverServerSync();
}

IClientInstance* WindowsReplayHost::getExportClientInstance() const noexcept { return mContext->clientInstance(); }

std::optional<int> WindowsReplayHost::getObserverDimensionId() const noexcept {
    auto* player = getReplayPlayer();
    if (!player) return std::nullopt;
    return game::compat::dimensionIdValue(player->getDimensionId());
}

bool WindowsReplayHost::isInjectingPacket(Packet const* packet) const { return mContext->isInjectingPacket(packet); }

std::shared_ptr<ResourcePacksInfoPacket const> WindowsReplayHost::getReplayResourcePacksInfo() const {
    return mWorldLaunch->getReplayResourcePacksInfo();
}

std::shared_ptr<ResourcePackStackPacket const> WindowsReplayHost::getReplayResourcePackStack() const {
    return mWorldLaunch->getReplayResourcePackStack();
}

void WindowsReplayHost::applyRecordedBlockRegistry() { mWorldLaunch->applyRecordedBlockRegistry(); }

bool WindowsReplayHost::hasRecordedItemRegistry() const { return mWorldLaunch->hasRecordedItemRegistry(); }

std::shared_ptr<ItemRegistryPacket const> WindowsReplayHost::takeRecordedItemRegistry() {
    return mWorldLaunch->takeRecordedItemRegistry();
}

void WindowsReplayHost::logRecordedItemRegistryApplied(ItemRegistryPacket const& packet) const {
    mWorldLaunch->logRecordedItemRegistryApplied(packet);
}

void WindowsReplayHost::onLevelChunkHandled(ChunkPos const& pos, Dimension const& dimension) {
    mChunkInjection->onLevelChunkHandled(pos, dimension);
}

void WindowsReplayHost::configureReplayDimension(DimensionArguments& args) const {
    mWorldLaunch->configureReplayDimension(args);
}

bool WindowsReplayHost::isReplayWorldLevelId(std::string_view levelId) const {
    return mContext->isReplayWorldLevelId(levelId);
}

bool WindowsReplayHost::shouldIsolateChunkPackets() const { return mChunkInjection->shouldIsolateChunkPackets(); }

void WindowsReplayHost::captureNetworkContext(LegacyClientNetworkHandler& handler) {
    mContext->captureNetworkContext(handler);
}

bool WindowsReplayHost::shouldSuppressNativeChunk(ChunkPos const& pos, DimensionType dimId) const {
    return mChunkInjection->shouldSuppressNativeChunk(pos, dimId);
}

Player* WindowsReplayHost::getReplayPlayer() const noexcept { return mContext->refreshReplayPlayerAndDimension(); }

uint64_t WindowsReplayHost::seekFinishCount() const noexcept { return mEngine->seekFinishCount(); }

bool WindowsReplayHost::isFollowViewActive() const noexcept { return mObserverCamera->isFollowViewActive(); }

std::unique_ptr<visuals::ScopedReplayEntityPose>
WindowsReplayHost::createReplayEntityRenderScope(core::replay::ReplaySampleTime const& sampleTime) {
    return mEntityView->createTypedReplayEntityRenderScope(sampleTime);
}

std::optional<keyframe::CameraRenderState>
WindowsReplayHost::pinFollowObserverForRender(std::optional<core::replay::ReplaySampleTime> sampleTime) {
    syncObserverRenderStateToContext();
    return mObserverCamera->pinFollowObserverForRender(sampleTime);
}

void WindowsReplayHost::syncFollowedPlayerHud() { mEntityView->syncFollowedPlayerHudFromContext(); }

bool WindowsReplayHost::isWaitingForScreenClose() const noexcept {
    return mContext->waitingForScreenClose.load(std::memory_order_acquire);
}

void WindowsReplayHost::setMinecraftScreenModel(std::shared_ptr<MinecraftScreenModel> const& model) {
    mWorldLaunch->setMinecraftScreenModel(model);
}

void WindowsReplayHost::updateObserverPreview() {
    syncObserverRenderStateToContext();
    mObserverCamera->updateObserverPreview();
}

std::optional<std::array<int, 3>> WindowsReplayHost::pickBlock(
    state::editing::model::Vec3 const& origin,
    state::editing::model::Vec3 const& direction,
    float                              maxDistance
) const {
    return mObserverCamera
        ->pickBlock({origin.x, origin.y, origin.z}, {direction.x, direction.y, direction.z}, maxDistance);
}

uint64_t WindowsReplayHost::requestBlockPick(
    state::editing::model::Vec3 const& origin,
    state::editing::model::Vec3 const& direction,
    float                              maxDistance
) {
    return mObserverCamera
        ->requestBlockPick({origin.x, origin.y, origin.z}, {direction.x, direction.y, direction.z}, maxDistance);
}

ports::BlockPickResult WindowsReplayHost::pollBlockPickPort(uint64_t requestId) const {
    return mObserverCamera->pollBlockPickPort(requestId);
}

} // namespace playback::platform::windows::replay
