#include "playback/platform/windows/runtime/WindowsGameRuntime.h"

#include "playback/core/replay/ReplayScreenPreviewState.h"
#include "playback/platform/windows/audio/MemorySoundHooks.h"
#include "playback/platform/windows/replay/WindowsReplayContext.h"
#include "playback/visuals/ReplayContainerKeepOpenHook.h"
#include "playback/visuals/ReplayHudVisibility.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/gui/screens/interfaces/ISceneStack.h"
#include "mc/client/particle/ParticleEngine.h"
#include "mc/client/particlesystem/particle/ParticleSystemEngine.h"
#include "mc/client/renderer/game/LevelRenderer.h"
#include "mc/client/sound/SoundEngine.h"
#include "mc/deps/core/file/Path.h"
#include "mc/legacy/ActorUniqueID.h"
#include "mc/world/actor/player/Player.h"
#include "mc/world/level/BlockSource.h"
#include "mc/world/level/Level.h"

#include <chrono>
#include <format>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace playback::platform::windows {

void WindowsGameRuntime::setSimulationPaused(bool paused) {
    if (mReplayContext) mReplayContext->paused.store(paused, std::memory_order_release);
}

void WindowsGameRuntime::setLevelSimPaused(bool paused) {
    if (!mReplayContext) return;
    mReplayContext->levelSimFrozen.store(paused, std::memory_order_release);
    if (auto* player = mReplayContext->refreshReplayPlayerAndDimension()) {
        player->getLevel().setSimPaused(paused);
    }
}

void WindowsGameRuntime::setSimulationTimeScale(float) {
    // Windows packet replay controls tick cadence and keeps the native time scale at 1.0.
}

void WindowsGameRuntime::setHudHidden(bool hidden) { visuals::setHudHiddenForExport(hidden); }

void WindowsGameRuntime::setExportTimelineActive(bool active) {
    if (mReplayContext) mReplayContext->exportTimelineActive.store(active, std::memory_order_release);
}

void WindowsGameRuntime::clearReplayParticles() {
    auto* client   = mReplayContext ? mReplayContext->clientInstance() : nullptr;
    auto* renderer = client ? client->getLevelRenderer() : nullptr;
    if (!renderer) return;

    auto particles = renderer->mParticleEngine.get();
    if (particles) particles->clear();
    if (auto systems = renderer->mParticleSystemEngine.get()) systems->clear();
    // Legacy engines cache emitters that are no longer valid after clearing the systems.
    if (particles) {
        [](auto& engine) {
            if constexpr (requires { engine.onDimensionChanged(); }) {
                engine.onDimensionChanged();
            }
        }(*particles);
    }
}

void WindowsGameRuntime::ageReplayParticles() {
    auto* client   = mReplayContext ? mReplayContext->clientInstance() : nullptr;
    auto* renderer = client ? client->getLevelRenderer() : nullptr;
    if (!renderer) return;
    auto systems = renderer->mParticleSystemEngine.get();
    if (!systems) return;

    systems->mLastTickTime      = std::chrono::steady_clock::now() - std::chrono::milliseconds(50);
    systems->mLastTickTimeValid = true;
    systems->tick(1.0f, false);
}

bool WindowsGameRuntime::popTopScreenIfExpected(std::string_view expected) {
    auto* client = mReplayContext ? mReplayContext->clientInstance() : nullptr;
    if (!client) return false;
    auto const name = client->getTopScreenName();
    if (name != expected || !core::replay::isReplayPoppableScreen(name)) return false;

    auto         sceneStackHolder = client->getCurrentSceneStack();
    ISceneStack* sceneStack       = sceneStackHolder.get();
    if (!sceneStack || sceneStack->getScheduledPopCount() != 0) return false;
    sceneStack->schedulePopScreenWithExpectedNames(std::vector<std::string>{name});
    return true;
}

bool WindowsGameRuntime::setContainerKeepOpen(bool enabled) { return visuals::setReplayContainerKeepOpen(enabled); }

uint64_t WindowsGameRuntime::containerKeepOpenOverrides() const noexcept {
    return visuals::replayContainerKeepOpenOverrides();
}

bool WindowsGameRuntime::hasEntity(int64_t rawActorUniqueId) const {
    auto* level = mReplayContext ? mReplayContext->replayLevel() : nullptr;
    return level && level->fetchEntity(ActorUniqueID{rawActorUniqueId}, false) != nullptr;
}

bool WindowsGameRuntime::hasBlockEntity(int32_t x, int32_t y, int32_t z) const {
    auto* player = mReplayContext ? mReplayContext->refreshReplayPlayerAndDimension() : nullptr;
    return player && player->getDimensionBlockSource().getBlockEntity(BlockPos{x, y, z}) != nullptr;
}

bool WindowsGameRuntime::playMemorySound(ports::RuntimeMemorySoundRequest const& request) {
    if (!mReplayContext || !request.data || request.size == 0) return false;
    auto* client = mReplayContext->clientInstance();
    if (!client) return false;
    auto const soundEngine = client->getSoundEngine().get();
    if (!soundEngine) return false;

    uint8_t slot;
    {
        std::scoped_lock lock(mReplayContext->stateMutex);
        slot                            = mReplayContext->memorySoundSlot;
        mReplayContext->memorySoundSlot = static_cast<uint8_t>((slot + 1) & 7);
    }
    auto const alias = std::format("playback_mem/{:016x}#{}", request.contentHash, slot);

    audio::MemorySoundReplayScope const replayScope;
    auto const                          handle = audio::playMemorySound(
        *soundEngine,
        Core::Path(alias),
        reinterpret_cast<char const*>(request.data),
        static_cast<uint64_t>(request.size),
        request.is3D,
        request.minDistance,
        request.maxDistance,
        request.volume,
        request.pitch,
        request.useLegacyMaxDistance,
        request.isTTS
    );
    return handle != static_cast<uint64_t>(-1);
}

void WindowsGameRuntime::clearMemorySoundCache() {
    if (!mReplayContext) return;
    std::scoped_lock lock(mReplayContext->stateMutex);
    mReplayContext->memorySoundSlot = 0;
}

} // namespace playback::platform::windows
