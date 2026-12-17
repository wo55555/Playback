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

#include <atomic>
#include <cmath>
#include <memory>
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

bool writeWeather(Player& player, float rain, float lightning, float fog, bool writeFog) {
    auto& dimension = player.getDimension();
    if (!dimension.mHasWeather || !dimension.mWeather) return false;

    auto& weather                 = *dimension.mWeather.get();
    weather.mRainLevel            = rain;
    weather.mOldRainLevel         = rain;
    weather.mTargetRainLevel      = rain;
    weather.mLightningLevel       = lightning;
    weather.mOldLightningLevel    = lightning;
    weather.mTargetLightningLevel = lightning;
    if (writeFog && std::isfinite(fog) && fog >= 0.0f) weather.mFogLevel = fog;
    return true;
}

bool lockDaylight(Player& player, bool stopped) {
    // Replay worlds never resume the native daylight cycle.
    if (!stopped) return false;
    player.getLevel().getLevelData().setDaylightCycle(DaylightCycle::LockTime);
    return true;
}

struct EnvSettlement {
    WindowsGameRuntime::EnvApplyCallback callback;
    std::atomic_flag                     settled{};

    explicit EnvSettlement(WindowsGameRuntime::EnvApplyCallback& source) noexcept { callback.swap(source); }
    ~EnvSettlement() { settle(false); }

    void settle(bool applied) noexcept {
        if (settled.test_and_set() || !callback) return;
        try {
            callback(applied);
        } catch (...) {
            // Completion may also run from a discarded task's destructor.
        }
    }
};

struct EnvQueue {
    WindowsGameRuntime&                              runtime;
    std::mutex&                                      mutex;
    std::vector<WindowsGameRuntime::GameThreadTask>& tasks;

    void post(WindowsGameRuntime::GameThreadTask task) const {
        // Unlike generic recording tasks, env writes require an attached replay.
        // Serialize admission with setReplayContext(nullptr), including reentrant posts.
        std::lock_guard lock(mutex);
        if (runtime.replayContext()) tasks.push_back(std::move(task));
    }
};

template <typename Write>
void postToGameThread(
    EnvQueue                             queue,
    ports::WorldWriteGuard const&        requestedGuard,
    WindowsGameRuntime::EnvApplyCallback onComplete,
    Write                                write
) noexcept {
    try {
        auto  completion = std::make_shared<EnvSettlement>(onComplete);
        auto& runtime    = queue.runtime;
        auto  guard      = requestedGuard;
        if (!guard.expectedWorldSessionId) guard.expectedWorldSessionId = runtime.worldSessionId();
        auto task = [&runtime, guard = std::move(guard), completion, write] {
            auto const apply = [&]() -> bool {
                if (guard.expectedWorldSessionId != runtime.worldSessionId()) return false;
                auto* player = environmentPlayer(runtime.replayContext());
                if (!player) return false;
                auto& level = player->getLevel();
                if (!guard.expectedLevelId.empty() && level.getLevelId() != guard.expectedLevelId) return false;
                if (!guard.expectedWorldName.empty()
                    && level.getLevelData().mLevelName.get() != guard.expectedWorldName) {
                    return false;
                }
                return write(*player);
            };
            try {
                completion->settle(apply());
            } catch (...) {
                completion->settle(false);
            }
        };
        if (runtime.isOnGameThread()) task();
        else queue.post(std::move(task));
    } catch (...) {
        // Only allocation failure leaves the original callback here; otherwise RAII settled it.
        EnvSettlement fallback(onComplete);
    }
}

} // namespace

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
    postToGameThread({*this, mTaskMutex, mTasks}, guard, std::move(onComplete), [timeTicks](Player& player) {
        return writeTime(player, timeTicks);
    });
}

void WindowsGameRuntime::pinWeatherAsync(
    float                         rain,
    float                         lightning,
    float                         fog,
    bool                          writeFog,
    EnvApplyCallback              onComplete,
    ports::WorldWriteGuard const& guard
) {
    postToGameThread(
        {*this, mTaskMutex, mTasks},
        guard,
        std::move(onComplete),
        [rain, lightning, fog, writeFog](Player& player) {
            return writeWeather(player, rain, lightning, fog, writeFog);
        }
    );
}

void WindowsGameRuntime::setDaylightCycleStoppedAsync(
    bool                          stopped,
    EnvApplyCallback              onComplete,
    ports::WorldWriteGuard const& guard
) {
    postToGameThread({*this, mTaskMutex, mTasks}, guard, std::move(onComplete), [stopped](Player& player) {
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
