#include "playback/platform/windows/runtime/ClientTickHooks.h"
#include "playback/platform/windows/runtime/WindowCloseGuard.h"

#include "playback/audio/PreviewAudio.h"
#include "playback/exporting/ExportActivity.h"
#include "playback/exporting/ExportEcoMode.h"
#include "playback/exporting/OfflineRenderClockHooks.h"
#include "playback/platform/windows/Playback.h"
#include "playback/platform/windows/editor/ReplayUI.h"
#include "playback/platform/windows/game/AdaptiveHook.h"
#include "playback/platform/windows/game/compat/ClientLevelCompat.h"
#include "playback/platform/windows/mc/WindowsProviderBindings.h"
#include "playback/platform/windows/recording/WindowsChunkMutationBarrier.h"
#include "playback/platform/windows/render/WindowsReplayMouseHook.h"
#include "playback/platform/windows/replay/WindowsReplayHookBridge.h"
#include "playback/ports/PlatformHost.h"

#include "ll/api/memory/Hook.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/gui/SceneType.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/client/renderer/game/ItemInHandRenderer.h"
#include "mc/server/ServerLevel.h"
#include "mc/world/level/storage/LevelData.h"

#include <atomic>
#include <chrono>
#include <concepts>
#include <functional>
#include <mutex>
#include <optional>
#include <utility>

namespace playback::runtime {
using namespace playback::replay;

namespace {

namespace mc = platform::windows::mc;

int64_t steadyTimeNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

std::atomic_bool               gClientTickHooksInstalled{false};
std::mutex                     gClientTickLifecycleMutex;
std::mutex                     gOfflineTickGateMutex;
core::runtime::OfflineTickGate gOfflineTickGate;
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

void tickPlayback() {
    switch (playback::Playback::getInstance().getMode()) {
    case playback::PlaybackMode::Record: {
        static thread_local uint64_t tickIndex{};
        auto&                        context = game::activeContext();
        game::TickSample const tickSample{++tickIndex, 0.05, steadyTimeNs(), game::client::sessionState(context).guard};
        mc::dispatchClientTick(context, tickSample);
        break;
    }
    case playback::PlaybackMode::Replay:
        if (auto* bridge = tryActiveReplayHookBridge()) {
            bridge->tick();
        }
        break;
    case playback::PlaybackMode::Unknown:
    default:
        break;
    }
}

core::runtime::OfflineTickClaim claimOfflineTick() {
    std::scoped_lock lock(gOfflineTickGateMutex);
    return gOfflineTickGate.claim();
}

void completeOfflineTick(uint64_t token, int replayTickBefore, int replayTickAfter) {
    std::scoped_lock lock(gOfflineTickGateMutex);
    if (gOfflineTickGate.complete(token, replayTickBefore, replayTickAfter) && gOfflineRealTickHooked) {
        gOfflineRealTicksOwed.fetch_add(1, std::memory_order_acq_rel);
    }
}

bool offlineTickGateActive() {
    std::scoped_lock lock(gOfflineTickGateMutex);
    return gOfflineTickGate.isActive();
}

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
    if (!tOfflineRealTick) {
        gOfflineRealTickTarget.store(this, std::memory_order_release);
        if (offlineTickGateActive()) return;
    }
    origin(nTick, maxTick);
}

void finishClientUpdate(ClientInstance& self, bool isInitFinished) {
    exporting::endOfflineReplayTickGrant();
    // The ticks stay owed until the game has made the call once.
    if (auto* const target = gOfflineRealTickTarget.load(std::memory_order_acquire)) {
        if (int const owed = gOfflineRealTicksOwed.exchange(0, std::memory_order_acq_rel); owed > 0) {
            tOfflineRealTick = true;
            for (int index = 0; index < owed; ++index) {
                // The held item's sway runs on a timer each of those ticks moves by the real time since the last.
                if (auto* const hand = self.getItemInHandRenderer()) {
                    hand->mLastTime = std::chrono::steady_clock::now() - std::chrono::milliseconds{50};
                }
                target->$onTick(index, owed);
            }
            tOfflineRealTick = false;
        }
    }
    if (isInitFinished) exporting::recoverEcoModeAfterInterruptedExport();
    editor::graphics::updateReplayMouseOwnership(self);
    auto* bridge  = tryActiveReplayHookBridge();
    auto* session = tryActiveReplaySession();
    if (bridge) {
        bridge->updateControlPlane();
    }
    auto& context = game::activeContext();
    mc::pumpPendingGameTasks(context);
    game::ClientUpdateSample const updateSample{steadyTimeNs(), game::client::sessionState(context).guard};
    mc::dispatchClientUpdate(context, updateSample);
    audio::preview::update(
        session && session->isActive(),
        session && session->isPaused(),
        session && session->isSeekPending(),
        exporting::isExportActivityActive()
    );
    // Gates the editor overlay, so loading, progress and sign-in screens must clear first.
    bool hudVisible = false;
    if (isInitFinished && session && session->isActive() && session->hasJoinedReplayWorld()) {
        auto const topScene = static_cast<unsigned int>(self.getTopSceneType());
        auto const hudScene = static_cast<unsigned int>(ui::SceneType::HudScene);
        hudVisible          = (topScene & hudScene) != 0 && self.isInWorldAndNotShowingAnyMenuScreens()
                  && !self.isShowingLoadingScreen() && !self.isShowingProgressScreen()
                  && !self.isShowingWorldProgressScreen();
    }
    editor::tickReplayUI(hudVisible);
    editor::tickRecordingDialogs();
    if (bridge) {
        bridge->tryFinalizeWorldCleanup();
    }
    advanceWindowClose();
}

void beforeClientUpdate() {
    editor::tickReplayExportBeforeClientUpdate();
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

    auto const offlineTick = claimOfflineTick();
    if (offlineTick.controlled) {
        if (!offlineTick.token) return;

        auto*     session          = tryActiveReplaySession();
        int const beforeReplayTick = session ? session->getAppliedReplayTick() : -1;
        tickPlayback();
        origin();
        [[maybe_unused]] auto tickBoundary =
            platform::windows::recording::ChunkMutationBarrier::enterTickBoundary(*this);
        int const afterReplayTick = session ? session->getAppliedReplayTick() : -1;
        completeOfflineTick(*offlineTick.token, beforeReplayTick, afterReplayTick);
        return;
    }

    origin();
    [[maybe_unused]] auto tickBoundary = platform::windows::recording::ChunkMutationBarrier::enterTickBoundary(*this);
    // Level::tick bumps the tick counter after _subTick; actors such as lingering clouds time their particles by it.
    NativeLevelTickScope nativeTick([this] {
        origin();
        game::compat::incrementLevelTick(getLevelData());
    });
    tickPlayback();
}

LL_TYPE_INSTANCE_HOOK(
    PlaybackServerLevelSubTickHook,
    ll::memory::HookPriority::Highest,
    ServerLevel,
    &ServerLevel::$_subTick,
    void
) {
    if (auto* bridge = tryActiveReplayHookBridge(); bridge && bridge->shouldSuppressServerSubTick(*this)) {
        return;
    }
    origin();
}

bool runNativeLevelTick() {
    if (!gNativeLevelTick) return false;
    gNativeLevelTick();
    return true;
}

bool isClientTickHookInstalled() noexcept { return gClientTickHooksInstalled.load(std::memory_order_acquire); }

namespace {

// Called with the lifecycle lock held. Never hold the gate lock across a native unhook.
[[nodiscard]] bool endOfflineReplayTickGateLocked() {
    {
        std::scoped_lock lock(gOfflineTickGateMutex);
        gOfflineTickGate.end();
    }
    gOfflineRealTicksOwed.store(0, std::memory_order_release);
    bool const removed = !gOfflineRealTickHooked || PlaybackClientRealTickHook::unhook();
    gOfflineRealTickHooked.store(!removed, std::memory_order_release);
    gOfflineRealTickTarget.store(nullptr, std::memory_order_release);
    if (!removed) ports::logError("Unable to remove PlaybackClientRealTickHook; real-time tick hook remains installed");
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
        ports::logError(
            "Unable to install client tick hooks (update={}, levelTick={}, serverSubTick={}, rollback={})",
            state.update,
            state.levelTick,
            state.serverSubTick,
            removed
        );
        return false;
    }

    bool const wasInstalled = gClientTickHooksInstalled.exchange(false, std::memory_order_acq_rel);
    if (!endOfflineReplayTickGateLocked()) {
        gClientTickHooksInstalled.store(wasInstalled, std::memory_order_release);
        return false;
    }
    if (noneInstalled() || removeAll()) return true;

    bool const restored = wasInstalled && installAll();
    if (wasInstalled && !restored) removeAll();
    gClientTickHooksInstalled.store(restored, std::memory_order_release);
    ports::logError(
        "Unable to remove client tick hooks (update={}, levelTick={}, serverSubTick={}, restoration={})",
        state.update,
        state.levelTick,
        state.serverSubTick,
        restored
    );
    return false;
}

bool beginOfflineReplayTickGate() {
    std::scoped_lock lifecycleLock(gClientTickLifecycleMutex);
    if (!isClientTickHookInstalled()) return false;

    if (!gOfflineRealTickHooked) {
        gOfflineRealTickHooked = PlaybackClientRealTickHook::hook() == 0;
        if (!gOfflineRealTickHooked) {
            ports::logWarn(
                "Unable to drive the client's real-time tick from the export; particles, held item and HUD timers "
                "follow the wall clock"
            );
        }
    }

    std::scoped_lock lock(gOfflineTickGateMutex);
    if (!gClientTickHooksInstalled.load(std::memory_order_relaxed) || !gOfflineTickGate.begin()) return false;

    gOfflineRealTicksOwed.store(0, std::memory_order_release);
    gOfflineRealTickTarget.store(nullptr, std::memory_order_release);
    return true;
}

void endOfflineReplayTickGate() {
    std::scoped_lock lock(gClientTickLifecycleMutex);
    (void)endOfflineReplayTickGateLocked();
}

OfflineReplayTickRequestResult requestOfflineReplayTick(OfflineReplayTickToken& token) {
    token = {};
    if (!isClientTickHookInstalled()) {
        return OfflineReplayTickRequestResult::Unavailable;
    }

    std::scoped_lock lock(gOfflineTickGateMutex);
    if (!gClientTickHooksInstalled.load(std::memory_order_relaxed)) {
        return OfflineReplayTickRequestResult::Unavailable;
    }
    return gOfflineTickGate.request(token);
}

bool wasOfflineReplayTickCompleted(OfflineReplayTickToken token) {
    if (!token) return false;

    std::scoped_lock lock(gOfflineTickGateMutex);
    return gOfflineTickGate.wasCompleted(token);
}

std::optional<OfflineReplayTickCompletion> getOfflineReplayTickCompletion(OfflineReplayTickToken token) {
    if (!token) return std::nullopt;

    std::scoped_lock lock(gOfflineTickGateMutex);
    return gOfflineTickGate.completion(token);
}

bool hasPendingOfflineReplayTick() {
    std::scoped_lock lock(gOfflineTickGateMutex);
    return gOfflineTickGate.hasPending();
}

OfflineReplayTickPacing takeOfflineReplayTickPacing() {
    std::scoped_lock lock(gOfflineTickGateMutex);
    return gOfflineTickGate.takePacing();
}

} // namespace playback::runtime
