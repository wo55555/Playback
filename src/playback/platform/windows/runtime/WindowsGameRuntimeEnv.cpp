#include "playback/platform/windows/runtime/WindowsGameRuntime.h"

#include "playback/platform/windows/replay/WindowsReplayContext.h"
#include "playback/visuals/ReplayWorldEnvHooks.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/renderer/game/LevelRenderer.h"
#include "mc/client/renderer/game/LevelRendererPlayer.h"
#include "mc/world/actor/player/Player.h"
#include "mc/world/level/DaylightCycle.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/Weather.h"
#include "mc/world/level/dimension/Dimension.h"
#include "mc/world/level/storage/LevelData.h"

#include <cmath>
#include <utility>

namespace playback::platform::windows {
namespace {

Player* environmentPlayer(replay::WindowsReplayContext* context) {
    if (!context || !context->sessionActive || context->dimensionTransitionPending || context->cleanupPending) {
        return nullptr;
    }
    return context->refreshReplayPlayerAndDimension();
}

bool writeTime(Player& player, int32_t ticks) {
    player.getLevel().setTime(ticks);
    return true;
}

bool writeWeather(Player& player, float rain, float lightning, float fog) {
    auto& dimension = player.getDimension();
    if (!dimension.mHasWeather || !dimension.mWeather) return false;

    auto& weather                 = *dimension.mWeather.get();
    weather.mRainLevel            = rain;
    weather.mOldRainLevel         = rain;
    weather.mTargetRainLevel      = rain;
    weather.mLightningLevel       = lightning;
    weather.mOldLightningLevel    = lightning;
    weather.mTargetLightningLevel = lightning;
    // The runtime backend already substitutes rain when recorded fog is unavailable.
    if (std::isfinite(fog) && fog >= 0.0f) weather.mFogLevel = fog;
    return true;
}

bool lockDaylight(Player& player, bool stopped) {
    // Replay worlds never resume the native daylight cycle.
    if (!stopped) return false;
    player.getLevel().getLevelData().setDaylightCycle(DaylightCycle::LockTime);
    return true;
}

template <typename Write>
void postToGameThread(
    WindowsGameRuntime&                  runtime,
    ports::WorldWriteGuard               guard,
    WindowsGameRuntime::EnvApplyCallback onComplete,
    Write                                write
) {
    if (!guard.expectedWorldSessionId) guard.expectedWorldSessionId = runtime.worldSessionId();
    auto task = [&runtime, guard = std::move(guard), onComplete = std::move(onComplete), write] {
        auto const apply = [&]() -> bool {
            if (guard.expectedWorldSessionId != runtime.worldSessionId()) return false;
            auto* player = environmentPlayer(runtime.replayContext());
            if (!player) return false;
            auto& level = player->getLevel();
            if (!guard.expectedLevelId.empty() && level.getLevelId() != guard.expectedLevelId) return false;
            if (!guard.expectedWorldName.empty() && level.getLevelData().mLevelName.get() != guard.expectedWorldName) {
                return false;
            }
            return write(*player);
        };
        bool const applied = apply();
        if (onComplete) onComplete(applied);
    };
    if (runtime.isOnGameThread()) task();
    else runtime.enqueueGameThread(std::move(task));
}

} // namespace

void WindowsGameRuntime::applyWorldTime(int32_t timeTicks) {
    if (auto* player = environmentPlayer(mReplayContext)) writeTime(*player, timeTicks);
}

void WindowsGameRuntime::pinWeather(float rainLevel, float lightningLevel, float fogLevel) {
    if (auto* player = environmentPlayer(mReplayContext)) writeWeather(*player, rainLevel, lightningLevel, fogLevel);
}

void WindowsGameRuntime::setDaylightCycleStopped(bool stopped) {
    if (auto* player = environmentPlayer(mReplayContext)) lockDaylight(*player, stopped);
}

void WindowsGameRuntime::primeWeatherRendererIfNeeded() {
    auto* context = mReplayContext;
    if (!context || !context->sessionActive || !context->worldReady || context->dimensionTransitionPending
        || context->cleanupPending) {
        return;
    }
    auto* client   = context->clientInstance();
    auto* renderer = client ? client->getLevelRenderer() : nullptr;
    if (!renderer) return;
    auto* playerRenderer = renderer->mLevelRendererPlayer.get();
    if (!playerRenderer) return;
    auto const&           raw = playerRenderer->mWorldSpaceCamera->mPosition.get();
    ::Vec3 const          pos{raw.x, raw.y, raw.z};
    std::optional<::Vec3> last;
    {
        std::scoped_lock lock(context->stateMutex);
        last = context->lastPrimedWeatherPos;
    }
    bool const forcePrime = context->weatherRendererNeedsPrime.exchange(false) || !last;
    if (!forcePrime && (!context->paused || pos.distanceToSqr(*last) <= 64.0f)) return;

    playerRenderer->tickRain();
    if (forcePrime) playerRenderer->tickRain();
    std::scoped_lock lock(context->stateMutex);
    context->lastPrimedWeatherPos = pos;
}

void WindowsGameRuntime::applyWorldTimeAsync(
    int32_t                       timeTicks,
    EnvApplyCallback              onComplete,
    ports::WorldWriteGuard const& guard
) {
    postToGameThread(*this, guard, std::move(onComplete), [timeTicks](Player& player) {
        return writeTime(player, timeTicks);
    });
}

void WindowsGameRuntime::pinWeatherAsync(
    float                         rainLevel,
    float                         lightningLevel,
    float                         fogLevel,
    EnvApplyCallback              onComplete,
    ports::WorldWriteGuard const& guard
) {
    postToGameThread(*this, guard, std::move(onComplete), [rainLevel, lightningLevel, fogLevel](Player& player) {
        return writeWeather(player, rainLevel, lightningLevel, fogLevel);
    });
}

void WindowsGameRuntime::setDaylightCycleStoppedAsync(
    bool                          stopped,
    EnvApplyCallback              onComplete,
    ports::WorldWriteGuard const& guard
) {
    postToGameThread(*this, guard, std::move(onComplete), [stopped](Player& player) {
        return lockDaylight(player, stopped);
    });
}

void WindowsGameRuntime::setWorldEnvActive(bool active) { visuals::setReplayWorldEnvActive(active); }

void WindowsGameRuntime::publishWorldTimeState(int recordedTicks, bool daylightRunning, float partialTick) {
    visuals::setReplayWorldTimeState(recordedTicks, daylightRunning, partialTick);
}

void WindowsGameRuntime::publishWorldTimeOverride(std::optional<double> ticks) {
    visuals::setReplayWorldTimeOverride(ticks);
}

void WindowsGameRuntime::publishWeatherOverride(core::replay::ReplayWeatherMode mode) {
    visuals::setReplayWeatherOverride(mode);
}

} // namespace playback::platform::windows
