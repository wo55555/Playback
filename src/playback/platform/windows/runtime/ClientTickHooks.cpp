#include "playback/platform/windows/runtime/ClientTickHooks.h"
#include "playback/platform/windows/runtime/WindowCloseGuard.h"

#include "playback/core/replay/OfflineTickGate.h"
#include "playback/exporting/ExportEcoMode.h"
#include "playback/exporting/OfflineRenderClockHooks.h"
#include "playback/platform/windows/game/AdaptiveHook.h"
#include "playback/platform/windows/game/compat/ClientLevelCompat.h"
#include "playback/platform/windows/mc/Context.h"
#include "playback/platform/windows/recording/WindowsChunkMutationBarrier.h"
#include "playback/platform/windows/render/WindowsReplayMouseHook.h"
#include "playback/utils/Log.h"

#include "ll/api/memory/Hook.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/client/renderer/game/ItemInHandRenderer.h"
#include "mc/server/ServerLevel.h"
#include "mc/world/level/storage/LevelData.h"

#include <atomic>
#include <chrono>
#include <concepts>
#include <functional>
#include <mutex>
#include <utility>

namespace playback::game::native {
bool allowServerSubTick(Context& c, Level const* level);
}

namespace playback::runtime {

namespace {

namespace mc = platform::windows::mc;

int64_t steadyTimeNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

std::atomic_bool gClientTickHooksInstalled{false};
std::mutex       gClientTickLifecycleMutex;
// Replay ticks an export has run that still owe the tick the game pairs with each tick of its real-time timer.
std::atomic<int>  gOfflineRealTicksOwed{0};
std::atomic_bool  gOfflineRealTickHooked{false};
thread_local bool tOfflineRealTick{false};
// The game makes that call on the client's GameCallbacks base, not on the client itself, so the export makes its own
// calls on the pointer the game last used.
std::atomic<ClientInstance*> gOfflineRealTickTarget{nullptr};

// Set while the replay tick runs after the native level tick, so a seek can tick the level in step with its ticks.
thread_local std::function<void()> gNativeLevelTick;

struct NativeLevelTickScope {
    explicit NativeLevelTickScope(std::function<void()> tick) { gNativeLevelTick = std::move(tick); }
    ~NativeLevelTickScope() { gNativeLevelTick = nullptr; }
    NativeLevelTickScope(NativeLevelTickScope const&)            = delete;
    NativeLevelTickScope& operator=(NativeLevelTickScope const&) = delete;
};

} // namespace

// The game ticks its renderers, its particles and the HUD timers from here: the held item's equip animation, the FOV
// and sky colour transitions, clouds, rain, block particles, item name and title timers. It does so once per tick of
// its real-time timer, which runs at 20 Hz however fast an export goes, so an export drops those calls and makes one
// for every replay tick it runs instead.
LL_TYPE_INSTANCE_HOOK(
    PlaybackClientRealTickHook,
    ll::memory::HookPriority::Normal,
    ClientInstance,
    &ClientInstance::$onTick,
    void,
    int nTick,
    int maxTick
) {
    if (!tOfflineRealTick && mc::simulationMode().gateClientTicks) {
        gOfflineRealTickTarget.store(this, std::memory_order_release);
        return;
    }
    origin(nTick, maxTick);
}

void finishClientUpdate(ClientInstance& self, bool isInitFinished) {
    auto& context = game::activeContext();
    if (!context.onOwner()) return;
    exporting::endOfflineReplayTickGrant();
    // The ticks stay owed until the game has made the call once.
    if (auto* const target = gOfflineRealTickTarget.load(std::memory_order_acquire)) {
        if (int const owed = gOfflineRealTicksOwed.exchange(0, std::memory_order_acq_rel); owed > 0) {
            tOfflineRealTick = true;
            for (int index = 0; index < owed; ++index) {
                // The held item's sway runs on a timer each of those ticks moves by the real time since the last.
                if (auto* const hand = self.getItemInHandRenderer();
                    hand && core::runtime::shouldStepOfflineHandClock(tOfflineRealTick)) {
                    hand->mLastTime = core::runtime::offlineHandClockLastTime(std::chrono::steady_clock::now());
                }
                target->$onTick(index, owed);
            }
            tOfflineRealTick = false;
        }
    }
    if (isInitFinished) exporting::recoverEcoModeAfterInterruptedExport();
    editor::graphics::updateReplayMouseOwnership(self);
    game::native::pump(context);
    game::ClientUpdateSample const updateSample{steadyTimeNs(), game::client::sessionState(context).guard};
    mc::dispatchClientUpdate(context, updateSample);
    advanceWindowClose();
}

void beforeClientUpdate() {
    if (!game::activeContext().onOwner()) return;
    if (!mc::simulationMode().gateClientTicks) {
        gOfflineRealTickTarget.store(nullptr, std::memory_order_release);
        gOfflineRealTicksOwed.store(0, std::memory_order_release);
        return;
    }
    exporting::grantPendingOfflineReplayTick();
}

template <typename T>
concept Has2ArgClientUpdate = requires(T& client, bool isInitFinished, bool allowGameUpdate) {
    { client.$update(isInitFinished, allowGameUpdate) } -> std::same_as<bool>;
};

template <typename T = ::ClientInstance>
struct PlaybackClientUpdate1ArgHook
: game::MemberHookBase<PlaybackClientUpdate1ArgHook<T>, T, ll::memory::HookPriority::Normal, bool(bool)> {
    using Base = game::MemberHookBase<PlaybackClientUpdate1ArgHook<T>, T, ll::memory::HookPriority::Normal, bool(bool)>;

    static constexpr typename Base::OriginFn identifier() noexcept { return &T::$update; }

    bool detour(bool isInitFinished) {
        beforeClientUpdate();
        auto const result = this->origin(isInitFinished);
        finishClientUpdate(*this, isInitFinished);
        return result;
    }
};

template <typename T = ::ClientInstance>
struct PlaybackClientUpdate2ArgHook
: game::MemberHookBase<PlaybackClientUpdate2ArgHook<T>, T, ll::memory::HookPriority::Normal, bool(bool, bool)> {
    using Base =
        game::MemberHookBase<PlaybackClientUpdate2ArgHook<T>, T, ll::memory::HookPriority::Normal, bool(bool, bool)>;

    static constexpr typename Base::OriginFn identifier() noexcept { return &T::$update; }

    bool detour(bool isInitFinished, bool allowGameUpdate) {
        beforeClientUpdate();
        auto const result = this->origin(isInitFinished, allowGameUpdate);
        finishClientUpdate(*this, isInitFinished);
        return result;
    }
};

template <typename T = ::ClientInstance>
bool hookClientUpdate(bool enable) {
    if constexpr (Has2ArgClientUpdate<T>) {
        return enable ? PlaybackClientUpdate2ArgHook<T>::hook() == 0 : PlaybackClientUpdate2ArgHook<T>::unhook();
    } else {
        return enable ? PlaybackClientUpdate1ArgHook<T>::hook() == 0 : PlaybackClientUpdate1ArgHook<T>::unhook();
    }
}

LL_TYPE_INSTANCE_HOOK(
    PlaybackClientLevelTickHook,
    ll::memory::HookPriority::High,
    game::compat::ClientLevelT,
    &game::compat::ClientLevelT::$_subTick,
    void
) {
    platform::windows::recording::ChunkMutationBarrier::setActiveLevel(this);

    auto& context = game::activeContext();
    if (!context.onOwner()) return origin();
    game::TickSample sample{};
    if (!game::native::beginTick(context, sample)) return;
    static thread_local uint64_t tickIndex{};
    sample.tickIndex    = ++tickIndex;
    sample.deltaSeconds = 0.05;
    if (sample.offlineTick) {
        sample.steadyTimeNs = steadyTimeNs();
        game::native::dispatchTick(context, sample);
        origin();
        [[maybe_unused]] auto tickBoundary =
            platform::windows::recording::ChunkMutationBarrier::enterTickBoundary(*this);
        if (gOfflineRealTickHooked) gOfflineRealTicksOwed.fetch_add(1, std::memory_order_acq_rel);
        return;
    }

    origin();
    [[maybe_unused]] auto tickBoundary = platform::windows::recording::ChunkMutationBarrier::enterTickBoundary(*this);
    // Level::tick bumps the tick counter after _subTick; actors such as lingering clouds time their particles by it.
    NativeLevelTickScope nativeTick([this] {
        origin();
        game::compat::incrementLevelTick(getLevelData());
    });
    sample.steadyTimeNs = steadyTimeNs();
    game::native::dispatchTick(context, sample);
}

LL_TYPE_INSTANCE_HOOK(
    PlaybackServerLevelSubTickHook,
    ll::memory::HookPriority::Highest,
    ServerLevel,
    &ServerLevel::$_subTick,
    void
) {
    if (!game::native::allowServerSubTick(game::activeContext(), this)) return;
    origin();
}

bool runNativeLevelTick() {
    if (!gNativeLevelTick) return false;
    gNativeLevelTick();
    return true;
}

bool isClientTickHookInstalled() noexcept { return gClientTickHooksInstalled.load(std::memory_order_acquire); }

namespace {

[[nodiscard]] bool removeRealTickHook() {
    gOfflineRealTicksOwed.store(0, std::memory_order_release);
    bool const removed = !gOfflineRealTickHooked || PlaybackClientRealTickHook::unhook();
    gOfflineRealTickHooked.store(!removed, std::memory_order_release);
    gOfflineRealTickTarget.store(nullptr, std::memory_order_release);
    if (!removed) playback::log::error(game::activeContext(), "Unable to remove PlaybackClientRealTickHook");
    return removed;
}

} // namespace

bool hookClientTick(bool enable) {
    std::scoped_lock lock(gClientTickLifecycleMutex);

    struct HookState {
        bool update{};
        bool levelTick{};
        bool serverSubTick{};
    };
    static HookState state;

    auto allInstalled  = [&] { return state.update && state.levelTick && state.serverSubTick; };
    auto noneInstalled = [&] { return !state.update && !state.levelTick && !state.serverSubTick; };
    auto installAll    = [&] {
        if (!state.update) state.update = hookClientUpdate(true);
        if (!state.update) return false;
        if (!state.levelTick) state.levelTick = PlaybackClientLevelTickHook::hook() == 0;
        if (!state.levelTick) return false;
        if (!state.serverSubTick) state.serverSubTick = PlaybackServerLevelSubTickHook::hook() == 0;
        if (state.serverSubTick && !gOfflineRealTickHooked) {
            gOfflineRealTickHooked = PlaybackClientRealTickHook::hook() == 0;
            if (!gOfflineRealTickHooked)
                playback::log::warn(game::activeContext(), "Real-time tick unavailable; export HUD follows wall time");
        }
        return state.serverSubTick;
    };
    auto removeAll = [&] {
        if (state.serverSubTick && PlaybackServerLevelSubTickHook::unhook()) state.serverSubTick = false;
        if (state.levelTick && PlaybackClientLevelTickHook::unhook()) state.levelTick = false;
        if (state.update && hookClientUpdate(false)) state.update = false;
        return noneInstalled();
    };

    if (enable) {
        if (allInstalled() || installAll()) {
            gClientTickHooksInstalled.store(true, std::memory_order_release);
            return true;
        }

        bool removed = removeAll();
        gClientTickHooksInstalled.store(false, std::memory_order_release);
        playback::log::error(
            game::activeContext(),
            "Unable to install client tick hooks (update={}, levelTick={}, serverSubTick={}, rollback={})",
            state.update,
            state.levelTick,
            state.serverSubTick,
            removed
        );
        return false;
    }

    bool const wasInstalled = gClientTickHooksInstalled.exchange(false, std::memory_order_acq_rel);
    if (!removeRealTickHook()) {
        gClientTickHooksInstalled.store(wasInstalled, std::memory_order_release);
        return false;
    }
    if (noneInstalled() || removeAll()) return true;

    bool const restored = wasInstalled && installAll();
    if (wasInstalled && !restored) {
        (void)removeRealTickHook();
        removeAll();
    }
    gClientTickHooksInstalled.store(restored, std::memory_order_release);
    playback::log::error(
        game::activeContext(),
        "Unable to remove client tick hooks (update={}, levelTick={}, serverSubTick={}, restoration={})",
        state.update,
        state.levelTick,
        state.serverSubTick,
        restored
    );
    return false;
}

bool hasPendingOfflineReplayTick() {
    auto const mode = mc::simulationMode();
    return mode.gateClientTicks && mode.grantTick.has_value();
}

} // namespace playback::runtime
