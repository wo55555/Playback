#include "playback/platform/android/mc/ClientInternal.h"

#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/replay/ObserverReadbackPolicy.h"
#include "playback/core/replay/ObserverSync.h"
#include "playback/core/replay/ReplayScreenPreviewState.h"
#include "playback/core/model/ReplayWorldSpec.h"
#include "playback/core/ui/RecordingHudModel.h"
#include "playback/exporting/ExportActivity.h"
#include "playback/platform/android/mc/AddressNorm.h"
#include "playback/platform/android/mc/Context.h"
#include "playback/platform/android/renderer/AndroidEglOverlay.h"
#include "playback/utils/Log.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace playback::platform::android {

void refreshHudOverlayScreenSuppression(
    bool             inWorld,
    std::string_view topScreen,
    bool             screenOpen,
    int32_t          scheduledPopCount,
    uint64_t         sessionId
);

using namespace detail;

bool detail::hudTouchControlsVisibleDetour(void* self) {
    return AndroidGameRuntime::instance().onHudTouchControlsVisible(self);
}

bool AndroidGameRuntime::onHudTouchControlsVisible(void* self) {
    DetourDepthGuard depthGuard(mActiveDetours);
    if (!isStopping()) {
        bool const exportingNow = exporting::isExportActivityActive() || exporting::isOfflineRenderActivityActive();
        if (exportingNow) return false;
        std::function<NativeUiSnapshot()> query;
        {
            std::lock_guard lock(mNativeUiCallbacksMutex);
            query = mNativeUiCallbacks.querySnapshot;
        }
        if (query && query().touchMovementHidden && !isStopping()) return false;
    }
    auto orig = reinterpret_cast<decltype(&hudTouchControlsVisibleDetour)>(loadOrigPtr(mOrigHudTouchControlsVisible));
    return orig && orig(self);
}

namespace {
// Protected by mDimensionMutex. Keep the token after callback delivery so a subsequent
// restore can revoke the remaining tick even after Context::observerCancel was cleared.
struct ObserverPulse {
    core::replay::ServerSubTickAllowance ticks;
    game::WorldGuard                    guard{};
    void*                               level{};
    std::shared_ptr<std::atomic_bool>    cancel;

    bool current(void* server) const {
        return cancel && !cancel->load() && level == server && guard == game::currentGuard(game::activeContext());
    }
};
ObserverPulse observerPulse;

struct ActiveSceneStackSample {
    void*       stack{nullptr};
    std::string topScreenName;
};

[[nodiscard]] uintptr_t resolveSceneStackVtableFn(
    AndroidGameAnchors const& a,
    int                       slot,
    uintptr_t                 fallback
) noexcept {
    if (slot >= 0 && slot < a.sceneStackSlotCount && isSaneAddr(a.vtableSceneStack)) {
        auto const* vt = reinterpret_cast<void const*>(mc::stripTag(a.vtableSceneStack));
        auto const  fn = readField<uintptr_t>(vt, slot * 8);
        if (isCodePtrInImage(fn, a)) return mc::stripTag(fn);
    }
    return isCodePtrInImage(fallback, a) ? mc::stripTag(fallback) : uintptr_t{};
}

[[nodiscard]] int32_t readStackScheduledPopCount(AndroidGameAnchors const& a, void* stack) noexcept {
    if (!isSanePtr(stack)) {
        return -1;
    }
    uintptr_t const fn =
        resolveSceneStackVtableFn(a, a.sceneStackGetScheduledPopCountSlot, a.sceneStackGetScheduledPopCountVa);
    if (!fn) {
        return -1;
    }
    return static_cast<int32_t>(reinterpret_cast<uint32_t (*)(void*)>(fn)(stack));
}

[[nodiscard]] std::optional<bool> querySceneStack(
    AndroidGameAnchors const& a,
    void*                     stack,
    uint32_t                  sceneTypeMask
) noexcept {
    if (!stack || !isCodePtrInImage(a.sceneStackIsOnSceneStackVa, a)) return std::nullopt;
    using IsOnSceneStackFn = bool (*)(void*, uint32_t);
    return reinterpret_cast<IsOnSceneStackFn>(mc::stripTag(a.sceneStackIsOnSceneStackVa))(stack, sceneTypeMask);
}

[[nodiscard]] ActiveSceneStackSample readActiveSceneStack(
    void*                     ci,
    AndroidGameAnchors const& a,
    int32_t                   ciOff,
    int32_t                   mgMainOff,
    void*                     deleteFn,
    bool                      inGame
) {
    if (!isSanePtr(ci) || !isCodePtrInImage(a.sceneStackGetTopScreenNameVa, a) || !isSaneAddr(a.vtableSceneStack)) {
        return {};
    }
    if (ciOff < 0 && mgMainOff < 0) {
        return {};
    }

    uintptr_t const expectedVt = mc::stripTag(a.vtableSceneStack);
    auto const      getTopName =
        reinterpret_cast<SceneStackGetTopScreenNameFn>(mc::stripTag(a.sceneStackGetTopScreenNameVa));

    auto const tryReadStack = [&](void* ss, std::string& outName) -> bool {
        if (!isSanePtr(ss)) return false;
        uintptr_t const ssVt = readField<uintptr_t>(ss, 0);
        if (mc::stripTag(ssVt) != expectedVt) return false;
        McLibcxxString raw    = getTopName(ss);
        bool const     isLong = (raw.words[0] & 1ULL) != 0ULL;
        size_t const   rawLen = isLong ? static_cast<size_t>(raw.words[1]) : 0u;
        uintptr_t const rawPtr = isLong ? static_cast<uintptr_t>(raw.words[2]) : 0u;
        outName               = decodeAndFreeMcString(raw, deleteFn);
        if (isLong && !inGame) {
            static std::atomic<int64_t> lastLogMs{0};
            auto const nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()
            ).count();
            int64_t prev = lastLogMs.load(std::memory_order_relaxed);
            if ((prev == 0 || (nowMs - prev) >= 2000)
                && lastLogMs.compare_exchange_strong(prev, nowMs, std::memory_order_relaxed)) {
                playback::log::warn(
                    game::activeContext(),
                    "SceneStack: freed long topScreen string while !inGame len={} ptr=0x{:x} deleteFn=0x{:x} name='{}'",
                    rawLen,
                    rawPtr,
                    reinterpret_cast<uintptr_t>(deleteFn),
                    outName
                );
            }
        }
        return true;
    };

    void*       clientSs   = (ciOff >= 0) ? readField<void*>(ci, ciOff) : nullptr;
    std::string clientName;
    bool const  clientValid = tryReadStack(clientSs, clientName);
    if (clientValid && !clientName.empty()) {
        return {clientSs, std::move(clientName)};
    }

    // After world exit the client stack can be empty while the main stack hosts Start or OreUI.
    void*       mainSs = nullptr;
    std::string mainName;
    bool        mainValid = false;
    if (mgMainOff >= 0) {
        void* const mg = getMinecraftGamePtr(ci, a);
        if (isSanePtr(mg)) {
            mainSs    = readField<void*>(mg, mgMainOff);
            mainValid = tryReadStack(mainSs, mainName);
        }
    }

    if (mainValid && !mainName.empty()) {
        return {mainSs, std::move(mainName)};
    }
    if (!clientValid && !mainValid) {
        return {};
    }
    return {mainValid ? mainSs : clientSs, {}};
}
} // namespace

void resetObserverPulse() noexcept {
    observerPulse.ticks.reset();
    observerPulse.level = nullptr;
    observerPulse.cancel.reset();
}

void bindObserverPulse(void* server, std::shared_ptr<std::atomic_bool> const& cancel) {
    observerPulse.guard  = game::currentGuard(game::activeContext());
    observerPulse.level  = server;
    observerPulse.cancel = cancel;
    observerPulse.ticks.allowAtLeast(core::replay::kReplayObserverPulseTicks);
}

bool AndroidGameRuntime::isInWorld() const noexcept { return mInWorld.load(std::memory_order_acquire); }

// Session, identity and screen state

bool AndroidGameRuntime::isInServer() const noexcept { return mInServer.load(std::memory_order_acquire); }

uint64_t AndroidGameRuntime::worldSessionId() const noexcept { return mWorldSessionId.load(std::memory_order_acquire); }

uint64_t AndroidGameRuntime::ensureConnectionId() noexcept {
    auto id = connectionId();
    while (!id) {
        auto const next = mConnectionCounter.fetch_add(1, std::memory_order_relaxed) + 1;
        if (next && mConnectionId.compare_exchange_strong(id, next, std::memory_order_acq_rel)) return next;
    }
    return id;
}

auto AndroidGameRuntime::activeWorldIdentity() const
    -> decltype(std::declval<AndroidGameRuntime const&>().activeWorldIdentity()) {
    std::lock_guard lock(mDimensionMutex);
    return {worldSessionId(), mObservedLevelId, mObservedWorldName, mInServer.load(std::memory_order_acquire)};
}

auto AndroidGameRuntime::readLocalIdentity() const
    -> decltype(std::declval<AndroidGameRuntime const&>().readLocalIdentity()) {
    std::lock_guard               lock(mDimensionMutex);
    decltype(readLocalIdentity()) snapshot{};
    snapshot.worldSessionId = worldSessionId();
    if (!snapshot.worldSessionId || snapshot.worldSessionId != mLocalIdentityWorldSessionId) return snapshot;
    snapshot.playerAvailable = mLocalPlayerAvailable;
    if (snapshot.playerAvailable) snapshot.gameType = mLocalGameType.load(std::memory_order_acquire);
    snapshot.uniqueId        = mLocalPlayerUniqueId;
    if (mLocalPlayerRuntimeId != 0) snapshot.runtimeId = mLocalPlayerRuntimeId;
    if (mLocalPlayerUuid[0] != 0 || mLocalPlayerUuid[1] != 0) {
        auto& uuid = snapshot.uuid.emplace();
        std::memcpy(uuid.data(), mLocalPlayerUuid.data(), uuid.size());
    }
    return snapshot;
}

bool AndroidGameRuntime::isClientTickReady() const noexcept {
    return !mStopping.load(std::memory_order_acquire) && mLevelTickHooked.load(std::memory_order_acquire)
        && mUpdateHooked.load(std::memory_order_acquire);
}

std::string AndroidGameRuntime::currentTopScreen() const {
    std::lock_guard lock(mScreenMutex);
    return mTopScreen;
}

bool AndroidGameRuntime::isOnGameThread() const noexcept {
    return std::this_thread::get_id() == mGameThreadId.load(std::memory_order_acquire);
}

bool AndroidGameRuntime::hasScreenPreviewHooks() const noexcept {
    return !mStopping.load() && mUpdateHooked.load() && (mCiSceneStackOff >= 0 || mgMainSceneStackOff() >= 0)
        && mDetourAnchors.hasScreenPreviewHooks();
}

bool AndroidGameRuntime::popTopScreenIfExpected(std::string_view expected) {
    if (expected.empty() || mStopping.load() || !mUpdateHooked.load()
        || (mCiSceneStackOff < 0 && mgMainSceneStackOff() < 0) || !mDetourAnchors.hasSceneStackHooks())
        return false;
    if (!isOnGameThread()) {
        enqueueGameThreadCallback([this, name = std::string(expected)] { (void)popTopScreenIfExpected(name); });
        return true;
    }
    void* const stack = pollTopScreenName(mClientInstance.load());
    if (!stack) return false;
    auto const name = currentTopScreen();
    if (name != expected) return false;

    auto const& a     = mDetourAnchors;
    auto const  count = resolveSceneStackVtableFn(a, a.sceneStackGetScheduledPopCountSlot, a.sceneStackGetScheduledPopCountVa);
    auto const  pop   = resolveSceneStackVtableFn(a, a.sceneStackSchedulePopSlot, a.sceneStackSchedulePopVa);
    if (!count || !pop || reinterpret_cast<uint32_t (*)(void*)>(count)(stack) != 0) return false;

    // schedulePop borrows the vector; long strings point into the live, nul-terminated name.
    McLibcxxString entry{};
    if (name.size() <= 22) {
        entry.words[0] = name.size() << 1;
        std::memcpy(reinterpret_cast<char*>(entry.words) + 1, name.data(), name.size());
    } else {
        entry.words[0] = (name.capacity() + 1u) | 1u;
        entry.words[1] = name.size();
        entry.words[2] = reinterpret_cast<uintptr_t>(name.data());
    }
    RawOpaqueVector screens;
    screens.begin = &entry;
    screens.end = screens.cap = &entry + 1;
    reinterpret_cast<void (*)(void*, RawOpaqueVector const&)>(pop)(stack, screens);
    return true;
}

std::string AndroidGameRuntime::currentMajorLine() const {
    std::lock_guard lock(mLifecycleMutex);
    return mAnchors.majorLine;
}

// Game-thread queue and synchronization

void AndroidGameRuntime::enqueueGameThreadCallback(std::function<void()> fn) {
    if (!fn) {
        return;
    }
    enqueueGameTask([cb = std::move(fn)](void*) mutable {
        if (cb) {
            cb();
        }
    });
}

bool AndroidGameRuntime::flushGameThreadTasks(uint32_t timeoutMs) {
    void*             ci;
    bool              inlineDrain;
    std::future<bool> result;
    {
        std::unique_lock lock(mTaskMutex);
        auto const       gameThread = mGameThreadId.load(std::memory_order_acquire);
        inlineDrain                 = gameThread == std::this_thread::get_id();
        ci                          = mClientInstance.load(std::memory_order_acquire);
        if (mGameTasks.empty() && (inlineDrain || !mRunningGameTasks)) return !hasPendingExportViewportRestore();
        // Both markers persist until shutdown. Before the first update there is no game state to restore.
        if (!ci && gameThread == std::thread::id{} && !mRunningGameTasks && !hasPendingExportViewportRestore()) {
            std::queue<GameTask> discarded;
            discarded.swap(mGameTasks);
            lock.unlock();
            while (!discarded.empty()) {
                discarded.front().discard();
                discarded.pop();
            }
            return !hasPendingExportViewportRestore();
        }
        if (mStopping.load() || !mUpdateHooked.load() || !isSanePtr(ci) || gameThread == std::thread::id{}) {
            return false;
        }
        if (!inlineDrain) {
            // A fence must never evict the very work it is waiting for.
            if (mGameTasks.size() >= kMaxCleanupGameTasks) return false;
            auto fence = std::make_shared<std::promise<bool>>();
            result     = fence->get_future();
            mGameTasks.push({[fence](void* client) { fence->set_value(client != nullptr); }, true, ++mLastTaskSerial});
        }
        mProtectedThrough = mLastTaskSerial;
    }
    if (inlineDrain) {
        drainGameTasks(ci);
        return !hasPendingExportViewportRestore();
    }
    return result.wait_for(std::chrono::milliseconds(timeoutMs)) == std::future_status::ready && result.get()
        && !hasPendingExportViewportRestore();
}

void AndroidGameRuntime::enqueueGameTask(std::function<void(void* ci)> fn, bool notifyOnDiscard, bool protect) {
    if (!fn) return;
    GameTask task{std::move(fn), notifyOnDiscard};
    GameTask discarded;
    {
        std::lock_guard lock(mTaskMutex);
        bool const      full = mGameTasks.size() >= kMaxQueuedGameTasks;
        if (mStopping.load(std::memory_order_acquire) || !mUpdateHooked.load(std::memory_order_acquire)
            || mGameTasks.size() >= kMaxCleanupGameTasks
            || (full && !protect && mGameTasks.front().serial <= mProtectedThrough)) {
            discarded = std::move(task);
        } else {
            task.serial = ++mLastTaskSerial;
            mGameTasks.push(std::move(task));
            if (protect) mProtectedThrough = mLastTaskSerial;
            if (full && mGameTasks.front().serial > mProtectedThrough) {
                discarded = std::move(mGameTasks.front());
                mGameTasks.pop();
            }
        }
    }
    discarded.discard();
}

void AndroidGameRuntime::drainGameTasks(void* ci) {
    // Coalesce cross-thread requests outside the bounded task queue so a restore cannot be evicted.
    applyExportThrottling(ci);
    uint64_t through;
    {
        std::lock_guard lock(mTaskMutex);
        through = mLastTaskSerial;
    }
    // Leave the tail visible to a reentrant inline flush, but defer new work to the next update.
    for (;;) {
        {
            GameTask task;
            {
                std::lock_guard lock(mTaskMutex);
                if (mGameTasks.empty() || mGameTasks.front().serial > through) return;
                task = std::move(mGameTasks.front());
                mGameTasks.pop();
                ++mRunningGameTasks;
            }
            if (mStopping.load(std::memory_order_acquire)) {
                task.discard();
            } else {
                try {
                    task.run(ci);
                } catch (...) {
                    playback::log::warn(game::activeContext(), "AndroidGameRuntime: game-thread task threw");
                }
            }
        }
        std::lock_guard lock(mTaskMutex);
        --mRunningGameTasks;
    }
}

bool AndroidGameRuntime::runOnGameThreadSync(std::function<bool()> fn) {
    if (!fn) {
        return false;
    }
    if (std::this_thread::get_id() == mGameThreadId.load(std::memory_order_acquire)) {
        return fn();
    }
    if (mStopping.load(std::memory_order_acquire) || !mUpdateHooked.load(std::memory_order_acquire)) {
        return false;
    }

    struct SyncGate {
        std::mutex              mutex;
        std::condition_variable cv;
        std::atomic<bool>       claimed{false};
        bool                    done{false};
        bool                    ok{false};
    };

    auto gate = std::make_shared<SyncGate>();
    enqueueGameTask(
        [fn = std::move(fn), gate](void* ci) mutable {
            if (gate->claimed.exchange(true, std::memory_order_acq_rel)) {
                return;
            }
            bool ok = false;
            try {
                ok = ci && fn();
            } catch (...) {
                // Always notify once claimed, even when a native operation fails.
            }
            {
                std::lock_guard lk(gate->mutex);
                gate->ok   = ok;
                gate->done = true;
            }
            gate->cv.notify_all();
        },
        /*notifyOnDiscard=*/true
    );

    std::unique_lock lk(gate->mutex);
    if (!gate->cv.wait_for(lk, std::chrono::seconds(2), [&] {
            return gate->done || mStopping.load(std::memory_order_acquire);
        })) {
        if (!gate->claimed.exchange(true, std::memory_order_acq_rel)) {
            return false;
        }
        gate->cv.wait(lk, [&] { return gate->done; });
    } else if (!gate->done && !gate->claimed.exchange(true, std::memory_order_acq_rel)) {
        return false;
    } else if (!gate->done) {
        gate->cv.wait(lk, [&] { return gate->done; });
    }
    return gate->done && gate->ok;
}

// GUI scale and screen polling

float AndroidGameRuntime::gameGuiScale() const noexcept { return mGameGuiScale.load(std::memory_order_relaxed); }

void AndroidGameRuntime::refreshGameGuiScale(void* ci) noexcept {
    auto const& a = mDetourAnchors;
    if (!isSanePtr(ci) || a.ciGuiDataOff < 0 || a.guiDataScaleOff < 0) return;

    uintptr_t       guiData = 0;
    uintptr_t const field   = mc::stripTag(reinterpret_cast<uintptr_t>(ci)) + static_cast<uintptr_t>(a.ciGuiDataOff);
    if (!readProcessMemory(field, sizeof(guiData), &guiData) || !isSaneAddr(guiData)) return;

    float scales[2]{};
    if (!readProcessMemory(mc::stripTag(guiData) + static_cast<uintptr_t>(a.guiDataScaleOff), sizeof(scales), scales))
        return;
    auto const [scale, invScale] = scales;
    if (!std::isfinite(scale) || !std::isfinite(invScale) || scale < 0.5f || scale > 12.0f
        || std::abs(scale * invScale - 1.0f) >= 0.05f) {
        return;
    }
    float const previous = mGameGuiScale.exchange(scale, std::memory_order_relaxed);
    if (std::abs(scale - previous) > 0.01f) {
        playback::log::info(
            game::activeContext(),
            "AndroidGameRuntime: GUI scale changed from {} to {}",
            previous,
            scale
        );
    }
}

void* AndroidGameRuntime::pollTopScreenName(void* ci) {
    auto sample = readActiveSceneStack(
        ci,
        mDetourAnchors,
        mCiSceneStackOff,
        mgMainSceneStackOff(),
        mMcDeleteFn.load(std::memory_order_acquire),
        isInWorld()
    );
    if (!sample.stack) {
        mTopScreenFlags.fetch_and(static_cast<uint8_t>(~kTopScreenFlagStartMenuOnStack), std::memory_order_release);
        return nullptr;
    }

    std::string&  name      = sample.topScreenName;
    uint8_t const prevFlags = mTopScreenFlags.load(std::memory_order_acquire);
    uint8_t       flags     = 0;
    // Publish only the result with the screen flags; worker threads must never touch the stack.
    if (isOnGameThread() && !isStopping() && mDetourAnchors.hasSceneStackHooks()
        && querySceneStack(mDetourAnchors, sample.stack, kStartMenuScene).value_or(false)) {
        flags |= kTopScreenFlagStartMenuOnStack;
    }
    if (!name.empty()) {
        flags |= kTopScreenFlagNonEmpty;
        if (name == "pause_screen") flags |= kTopScreenFlagPause;
        if (name != "hud_screen" && name != "start_screen") flags |= kTopScreenFlagNonHud;
        if (core::replay::isReplayPoppableScreen(name)) flags |= kTopScreenFlagReplayPoppable;
    } else {
        bool holdNonHud = (prevFlags & kTopScreenFlagNonHud) != 0;
        if (!holdNonHud && isOnGameThread()) {
            holdNonHud = readStackScheduledPopCount(mDetourAnchors, sample.stack) > 0;
        }
        if (holdNonHud) {
            flags |= kTopScreenFlagNonHud;
        }
    }

    std::lock_guard lock(mScreenMutex);
    if (mTopScreen != name) {
        mTopScreen = std::move(name);
    }
    if (mTopScreenFlags.load(std::memory_order_relaxed) != flags) {
        mTopScreenFlags.store(flags, std::memory_order_release);
    }
    return sample.stack;
}

std::optional<bool> AndroidGameRuntime::isOnSceneStack(uint32_t sceneTypeMask) const noexcept {
    if (!isOnGameThread() || isStopping() || !mDetourAnchors.hasSceneStackHooks()) return std::nullopt;
    auto const sample = readActiveSceneStack(
        mClientInstance.load(std::memory_order_acquire),
        mDetourAnchors,
        mCiSceneStackOff,
        mgMainSceneStackOff(),
        mcDeleteFn(),
        isInWorld()
    );
    return querySceneStack(mDetourAnchors, sample.stack, sceneTypeMask);
}

int32_t detail::readScheduledPopCount(AndroidGameRuntime const& rt, void* ci) {
    if (!rt.isOnGameThread() || rt.isStopping() || !isSanePtr(ci)) {
        return -1;
    }
    auto const& a = rt.anchors();
    if (!a.hasSceneStackHooks()) return -1;
    auto const  sample =
        readActiveSceneStack(ci, a, cachedCiSceneStackOff(), mgMainSceneStackOff(), rt.mcDeleteFn(), rt.isInWorld());
    if (!sample.stack) {
        return -1;
    }
    return readStackScheduledPopCount(a, sample.stack);
}

// Client and server ticks

bool AndroidGameRuntime::onClientInstanceUpdate(void* ci, bool a, bool b) {
    uint64_t const nativeUpdateSeq = mNativeUpdateSeq.fetch_add(1, std::memory_order_acq_rel) + 1;
    DetourDepthGuard depthGuard(mActiveDetours);
    struct ClientInstanceUpdateScope {
        std::atomic<bool>& flag;
        bool               prev;
        explicit ClientInstanceUpdateScope(std::atomic<bool>& f)
        : flag(f),
          prev(f.exchange(true, std::memory_order_acq_rel)) {}
        ~ClientInstanceUpdateScope() { flag.store(prev, std::memory_order_release); }
    } const gameUpdateScope(mInGameUpdate);

    if (!isSanePtr(ci) || ci != mClientInstance.load(std::memory_order_acquire)) {
        mResourcePackRepoReady.store(false, std::memory_order_release);
        mTopScreenFlags.fetch_and(static_cast<uint8_t>(~kTopScreenFlagStartMenuOnStack), std::memory_order_release);
    }
    if (isSanePtr(ci)) {
        mClientInstance.store(ci, std::memory_order_release);
        game::activeContext().clientInstance.store(ci);
    }
    mGameThreadId.store(std::this_thread::get_id(), std::memory_order_release);

    AndroidGameAnchors const& anchors = mDetourAnchors;
    if (!mStopping.load(std::memory_order_acquire) && isSanePtr(ci)) {
        captureItemRegistryOnGameThread();
        std::function<void()> update;
        {
            std::lock_guard lock(mTickCallbackMutex);
            update = mClientUpdateCallback;
        }
        if (update) update();
        if (mExportRenderRestorePending.load(std::memory_order_acquire) && hasPendingExportViewportRestore()) {
            applyExportViewport(ci, 0, 0);
        } else {
            reapplyExportViewportOnGameThread(ci);
        }
    }

    if (isExportClockHooksInstalled()) {
        grantPendingOfflineReplayTick();
    }
    auto orig = reinterpret_cast<CiUpdateFn>(loadOrigPtr(mOrigUpdate));
    bool ret  = orig ? orig(ci, a, b) : false;
    if (isExportClockHooksInstalled()) {
        endOfflineReplayTickGrant();
    }

    if (mStopping.load(std::memory_order_acquire) || !isSanePtr(ci)) {
        return ret;
    }

    ClientInstanceUpdateScope const ciUpdateScope(mInClientInstanceUpdate);

    uint64_t const tick = mUpdateTicks.fetch_add(1u, std::memory_order_relaxed) + 1u;
    // Capability queries also run on EGL and packet threads. Only the game thread may probe the repository.
    mResourcePackRepoReady.store(getResourcePackRepositoryOnGameThread() != nullptr, std::memory_order_release);
    refreshGameGuiScale(ci);
    drainGameTasks(ci);

    bool const prevInWorld  = mInWorld.load(std::memory_order_relaxed);
    bool const prevInServer = mInServer.load(std::memory_order_relaxed);

    // Use localPlayer presence rather than ciIsInGameVa (isInWorldAndNotShowingAnyMenuScreens),
    // which returns false whenever a menu screen such as pause_screen is open and would falsely trigger world exit.
    void* localPlayer = nullptr;
    if (isCodePtrInImage(anchors.ciGetLocalPlayerVa, anchors)) {
        localPlayer = reinterpret_cast<CiGetLocalPlayerFn>(mc::stripTag(anchors.ciGetLocalPlayerVa))(ci);
    }
    bool inGame = isSanePtr(localPlayer);
    if (!isCodePtrInImage(anchors.ciGetLocalPlayerVa, anchors) && isCodePtrInImage(anchors.ciIsInGameVa, anchors)) {
        inGame = reinterpret_cast<CiBoolFn>(mc::stripTag(anchors.ciIsInGameVa))(ci);
    }
    mInWorld.store(inGame, std::memory_order_release);
    if (prevInWorld && !inGame) {
        game::restorePresentation(game::activeContext());
        // The next world has not published an id yet, so dimension reads are unsupported again.
        mLocalDimensionReadLatch.reset();
        mLoggedDimensionId.store(false, std::memory_order_release);
        mLoggedDimensionProbe.store(false, std::memory_order_release);
        mLoggedDimensionProbeBase = false;
        mDimensionProbeLogTick    = 0;
    }

    void*      mg       = getMinecraftGamePtr(ci, anchors);
    bool const inServer = isRemoteServerActive(mg, anchors);
    mInServer.store(inServer, std::memory_order_release);

    bool const prevLeaveDone = mIsLeaveGameDone.load(std::memory_order_relaxed);
    bool       leaveDoneNow  = prevLeaveDone;
    if (isCodePtrInImage(anchors.ciIsLeaveGameDoneVa, anchors)) {
        leaveDoneNow = reinterpret_cast<CiBoolFn>(mc::stripTag(anchors.ciIsLeaveGameDoneVa))(ci);
        mIsLeaveGameDone.store(leaveDoneNow, std::memory_order_release);
    }

    bool const wasActive           = prevInWorld || prevInServer;
    bool const active              = inGame || inServer;
    bool const exitedWorldOrServer = wasActive && !active;
    // Leave completion can lag the client exit that already cleared this session.
    bool const leaveFinishedEdge = !prevLeaveDone && leaveDoneNow && !active && worldSessionId() != 0;
    void*      clientLevel       = nullptr;
    if (inGame && isCodePtrInImage(anchors.ciGetLevelVa, anchors) && anchors.ciGetLevelSlot >= 0) {
        uintptr_t       getLevel = anchors.ciGetLevelVa;
        uintptr_t const ciVt     = readField<uintptr_t>(ci, 0);
        if (isSaneAddr(ciVt) && mc::stripTag(ciVt) == mc::stripTag(anchors.vtableClientInstance)) {
            uintptr_t const slotFn =
                readField<uintptr_t>(reinterpret_cast<void const*>(mc::stripTag(ciVt)), anchors.ciGetLevelSlot * 8);
            if (isCodePtrInImage(slotFn, anchors)) getLevel = slotFn;
        }
        clientLevel = reinterpret_cast<CiPtrFn>(mc::stripTag(getLevel))(ci);
    }
    {
        std::lock_guard lock(mTickDedupMutex);
        if (mStopping.load(std::memory_order_acquire)) return ret;
        if (active && (!wasActive || worldSessionId() == 0)) {
            setLevelDefaultGameType(-1);
            mLocalGameType.store(-1, std::memory_order_release);
            (void)ensureConnectionId();
            auto const session = mWorldSessionCounter.fetch_add(1, std::memory_order_relaxed) + 1;
            mWorldSessionId.store(session, std::memory_order_release);
        }
        auto* nextLevel = isSanePtr(clientLevel) ? clientLevel : nullptr;
        if (mClientLevel.load() != nextLevel) {
            std::lock_guard dimensionLock(mDimensionMutex);
            resetObserverPulse();
        }
        mClientLevel.store(nextLevel, std::memory_order_release);
        game::publishLevel(mClientLevel.load(), mClientNetworkHandler.load(), worldSessionId());
    }
    bool const endSession = exitedWorldOrServer || leaveFinishedEdge;
    if ((prevInWorld && !inGame) || endSession) {
        resetWorldEnvFrameCaches();
        clearDimensionRuntime(endSession);
    }
    // Restoration and readback must use this update's dimension, including transition frames.
    updateLocalDimensionSnapshot(ci);
    if (presentationHooks.restorePending) game::retryPendingPresentation(game::activeContext());
    if (endSession) {
        mConnectionId.store(0, std::memory_order_release);
        {
            std::lock_guard lock(mMemorySoundRecordMutex);
            mPendingMemorySounds.clear();
        }
        if (exitedWorldOrServer) clearCapturedNetworkState();
        playback::log::info(
            game::activeContext(),
            "AndroidGameRuntime: detected world exit (prevInWorld={} prevInServer={})",
            prevInWorld ? 1 : 0,
            prevInServer ? 1 : 0
        );
        WorldExitCallback exitCb;
        {
            std::lock_guard lock(mWorldExitCallbackMutex);
            exitCb = mWorldExitCallback;
        }
        if (exitCb) {
            exitCb();
        }
    }

    if (!mWorldsPathCaptured.load(std::memory_order_acquire) && (tick % 15u) == 1u && isSanePtr(mg)) {
        captureWorldsBasePath(mg, anchors);
    }

    // Live pose must reflect the native observer. Camera overrides are scoped to rendering.
    if (!mCameraOverrideActive.load(std::memory_order_acquire)) resetTurnTrackingState();

    void* lp = nullptr;
    if (inGame && isCodePtrInImage(anchors.ciGetLocalPlayerVa, anchors)) {
        lp = reinterpret_cast<CiGetLocalPlayerFn>(mc::stripTag(anchors.ciGetLocalPlayerVa))(ci);
    }

    // Sample on the game thread; sessionState may be queried from other threads.
    if (isSanePtr(clientLevel) && anchors.levelGetDefaultGameTypeSlot >= 0) {
        if (auto const fn = resolveInstanceVtableFn(clientLevel, anchors.levelGetDefaultGameTypeSlot, 0, anchors)) {
            int const rawLevelDefaultGameType = reinterpret_cast<int (*)(void*)>(fn)(clientLevel);
            if (core::protocol::isExplicitPlayerGameType(rawLevelDefaultGameType)) {
                setLevelDefaultGameType(rawLevelDefaultGameType);
            }
        }
    }
    auto const dimId     = readLocalDimensionId();
    auto const runtimeId = isSanePtr(lp) ? observerRuntimeId(lp) : 0;
    core::replay::ObserverOwnerIdentity const current{worldSessionId(), dimId, runtimeId, mc::stripTag(lp)};
    auto const baseline = isSanePtr(lp) ? observerBaselineGameType(current) : std::nullopt;
    int rawPlayerGameType = -1;
    if (!baseline.has_value() && isSanePtr(lp) && isCodePtrInImage(anchors.playerGetGameTypeVa, anchors)) {
        rawPlayerGameType = reinterpret_cast<int (*)(void*)>(mc::stripTag(anchors.playerGetGameTypeVa))(lp);
    }
    auto const resolved = core::replay::resolveLogicalObserverGameType({
        .leaseActive           = baseline.has_value(),
        .identityMatches       = baseline.has_value(),
        .leaseBaselineGameType = baseline,
        .rawNativeGameType     = rawPlayerGameType,
        .worldDefaultGameType  = inGame && current.sessionId ? levelDefaultGameType() : -1,
    });
    mLocalGameType.store(resolved.logicalGameType, std::memory_order_release);
    if (inGame && isSanePtr(lp)) {
        void* svc = (anchors.actorStateVectorOff >= 0) ? readField<void*>(lp, anchors.actorStateVectorOff) : nullptr;
        void* rotComp = (anchors.actorRotationOff >= 0) ? readField<void*>(lp, anchors.actorRotationOff) : nullptr;

        float liveFov        = 70.0f;
        bool  overrideActive = mCameraOverrideActive.load(std::memory_order_acquire);
        if (overrideActive) {
            std::lock_guard lock(mOverrideMutex);
            overrideActive = mCameraOverride.active;
            if (overrideActive) {
                liveFov = mCameraOverride.fov;
            }
        }

        AndroidLivePose pose{};
        if (isSanePtr(svc)) {
            Vec3Data const pos = readField<Vec3Data>(svc, 0);
            pose.hasPosition   = std::isfinite(pos.x) && std::isfinite(pos.y) && std::isfinite(pos.z);
            if (pose.hasPosition) {
                pose.x = pos.x;
                pose.y = pos.y;
                pose.z = pos.z;
            }
        }
        if (isSanePtr(rotComp)) {
            ActorRotationData const rot = readField<ActorRotationData>(rotComp, 0);
            pose.hasRotation            = std::isfinite(rot.pitch) && std::isfinite(rot.yaw);
            if (pose.hasRotation) {
                pose.pitch = rot.pitch;
                pose.yaw   = rot.yaw;
            }
        }
        pose.hasFov      = overrideActive && std::isfinite(liveFov) && liveFov > 1.0f && liveFov < 179.0f;
        pose.hasGrounded = false;
        pose.valid       = pose.hasPosition && pose.hasRotation;
        if (pose.hasFov) pose.fov = liveFov;

        if (!gActiveRenderPoseScope || gActiveRenderPoseScope->committed()) {
            std::lock_guard poseLock(mPoseMutex);
            if (!mLivePoseAwaitingNative || nativeUpdateSeq > mLivePoseRefreshAfterSeq) {
                mLivePose               = pose;
                mLivePoseAwaitingNative = false;
            }
        }
    } else {
        std::lock_guard poseLock(mPoseMutex);
        mLivePose = AndroidLivePose{};
    }

    // Menu transitions must reach overlay input routing on the next in-world update.
    // Also poll every frame while leaving a world or sitting on a non-start screen outside world.
    bool shouldPollScreen = inGame || mReplayIsolationActive.load(std::memory_order_acquire)
                         || !mIsLeaveGameDone.load(std::memory_order_acquire) || (tick % 15u) == 1u;
    if (!shouldPollScreen) {
        std::lock_guard lock(mScreenMutex);
        shouldPollScreen = !mTopScreen.empty() && mTopScreen != "start_screen" && mTopScreen != "toast_screen";
    }
    if (shouldPollScreen) {
        std::string prevTopScreen;
        uint8_t     prevTopFlags = 0;
        {
            std::lock_guard lock(mScreenMutex);
            prevTopScreen = mTopScreen;
            prevTopFlags  = mTopScreenFlags.load(std::memory_order_relaxed);
        }
        if (void* const stack = pollTopScreenName(ci)) {
            std::string curTopScreen;
            uint8_t     curTopFlags = 0;
            {
                std::lock_guard lock(mScreenMutex);
                curTopScreen = mTopScreen;
                curTopFlags  = mTopScreenFlags.load(std::memory_order_relaxed);
            }
            if (curTopScreen != prevTopScreen || curTopFlags != prevTopFlags) {
                int32_t const popCount = readStackScheduledPopCount(anchors, stack);
                bool const    screenOpen = popCount > 0 || (curTopFlags & kTopScreenFlagNonHud) != 0;
                refreshHudOverlayScreenSuppression(inGame, curTopScreen, screenOpen, popCount, worldSessionId());
            }
        }
    }
    if (!mStopping.load(std::memory_order_acquire) && isSanePtr(ci)) {
        recoverEcoModeAfterInterruptedExport();
        flushPendingNativePauseMenu(ci);
    }
    processPendingCameraRay();
    processPendingBlockPick();

    return ret;
}

void AndroidGameRuntime::onLevelTick(void* level) {
    DetourDepthGuard depthGuard(mActiveDetours);

    auto orig = reinterpret_cast<LevelTickFn>(loadOrigPtr(mOrigLevelTick));
    if (orig) {
        orig(level);
    }

    if (mStopping.load(std::memory_order_acquire)) {
        return;
    }

    {
        std::lock_guard lock(mTickDedupMutex);
        if (!mClientTickDeduplicator.shouldAccept(
                level,
                mClientLevel.load(std::memory_order_acquire),
                mServerLevelAtomic.load(std::memory_order_acquire),
                isOnGameThread()
            )) {
            return;
        }
    }
    // Joined replay uses the client clock exclusively, including during seeks.
    if (mReplayWorldJoined.load(std::memory_order_acquire) && hasIndependentClientTick()) return;
    // The offline gate owns all ticks, including any nested or worker Level::tick.
    {
        std::lock_guard lock(mOfflineTickGateMutex);
        if (mOfflineTickGate.isActive()) return;
    }
    if (!isOnGameThread() || !mInGameUpdate.load(std::memory_order_acquire)) {
        enqueueGameThreadCallback([this, id = worldSessionId()] {
            if (id != worldSessionId()) return;
            if (mReplayWorldJoined.load(std::memory_order_acquire) && hasIndependentClientTick()) return;
            emitClientTick(false);
        });
        return;
    }
    emitClientTick(false);
}

bool AndroidGameRuntime::emitClientTick(bool authorized) {
    if (mStopping.load(std::memory_order_acquire) || !isOnGameThread()) return false;
    // Recheck deferred level ticks at delivery. Never hold the gate across ingress.
    {
        std::lock_guard lock(mOfflineTickGateMutex);
        if (mOfflineTickGate.isActive() != authorized) return false;
    }
    TickCallback cb;
    {
        std::lock_guard lock(mTickCallbackMutex);
        cb = mTickCallback;
    }
    if (!cb) return false;
    mLevelTicks.fetch_add(1u, std::memory_order_relaxed);
    return cb(1, mPacketsSinceTick.exchange(0u, std::memory_order_acq_rel));
}

void AndroidGameRuntime::onServerLevelSubTick(void* serverLevel) {
    DetourDepthGuard depthGuard(mActiveDetours);
    auto const orig = reinterpret_cast<ServerLevelSubTickFn>(loadOrigPtr(mOrigServerLevelSubTick));
    if (mStopping.load() || !mReplayIsolationActive.load() || !isSanePtr(serverLevel)) {
        if (orig) orig(serverLevel);
        return;
    }

    auto& progress = *game::activeContext().progress;
    auto const session = worldSessionId();
    auto const matchesLaunch = [&] {
        return session && session == worldSessionId() && !mStopping.load() && mReplayIsolationActive.load()
            && (progress.launch.progress == game::NativeProgress::Pending
                || progress.launch.progress == game::NativeProgress::Ready)
            && core::replay::isReplayWorldId(mObservedLevelId) && mObservedLevelId == progress.launch.levelId
            && (!mServerLevel || mServerLevel == serverLevel)
            && (!mPendingDimensionTeleport || mPendingDimensionTeleport->serverLevel == serverLevel);
    };
    std::optional<PendingDimensionTeleport> pending;
    auto const bindLevel = [&] {
        auto const& a = mDetourAnchors;
        if (a.levelGetLevelIdSlot >= 0 || a.levelGetLevelIdVa || a.levelIdOff >= 0) {
            // The verified getter copies the inline libc++ string into x8 sret storage.
            // Borrow the field on the server thread only after validating the live getter.
            if (a.levelIdOff < 0 || a.levelGetLevelIdSlot < 0 || a.levelGetLevelIdSlot >= a.levelSlotCount
                || !isCodePtrInImage(a.levelGetLevelIdVa, a)
                || resolveInstanceVtableFn(serverLevel, a.levelGetLevelIdSlot, 0, a) != mc::stripTag(a.levelGetLevelIdVa))
                return false;
            auto const id = viewMcLibcxxString(static_cast<uint8_t const*>(serverLevel) + a.levelIdOff);
            std::scoped_lock lock(mDimensionMutex, progress.mutex);
            if (!matchesLaunch() || id.empty() || id != progress.launch.levelId) return false;
            if (!mServerLevel) {
                resetObserverPulse();
                mServerLevel = serverLevel;
                mServerLevelAtomic.store(serverLevel, std::memory_order_release);
            }
            pending.swap(mPendingDimensionTeleport);
            return true;
        }
        // Only profiles without level identity anchors may bind by player identity.
        std::array<uint64_t, 2> uuid{};
        uint64_t runtimeId{};
        {
            std::scoped_lock lock(mDimensionMutex, progress.mutex);
            if (!matchesLaunch()) return false;
            if (mServerLevel == serverLevel) {
                pending.swap(mPendingDimensionTeleport);
                return true;
            }
            if (mLocalIdentityWorldSessionId != session || !mLocalPlayerAvailable) return false;
            uuid = mLocalPlayerUuid;
            runtimeId = mLocalPlayerRuntimeId;
        }
        // StartGame identifies the client world. Bind its server only when both player lookups agree.
        if ((!uuid[0] && !uuid[1]) || !runtimeId) return false;
        using ByUuid = void* (*)(void*, uint64_t const*);
        using ByRuntimeId = void* (*)(void*, uint64_t, bool);
        auto const byUuid = reinterpret_cast<ByUuid>(
            resolveInstanceVtableFn(serverLevel, a.serverLevelGetPlayerByUuidSlot, 0, a)
        );
        auto const byRuntimeId = reinterpret_cast<ByRuntimeId>(
            resolveInstanceVtableFn(serverLevel, a.levelGetRuntimeEntitySlot, 0, a)
        );
        if (!byUuid || !byRuntimeId) return false;
        void* const player = byUuid(serverLevel, uuid.data());
        if (!isSanePtr(player) || byRuntimeId(serverLevel, runtimeId, false) != player) return false;
        {
            std::scoped_lock lock(mDimensionMutex, progress.mutex);
            if (!matchesLaunch() || mLocalIdentityWorldSessionId != session || mLocalPlayerUuid != uuid
                || mLocalPlayerRuntimeId != runtimeId || !mLocalPlayerAvailable) return false;
            resetObserverPulse();
            mServerLevel = serverLevel;
            mServerLevelAtomic.store(serverLevel, std::memory_order_release);
            pending.swap(mPendingDimensionTeleport);
        }
        return true;
    };
    if (!bindLevel()) {
        if (orig) orig(serverLevel);
        return;
    }
    if (pending) {
        using Status          = game::Teleport::Outcome;
        auto const& request   = pending->request;
        bool const  sameLevel = pending->serverLevel == serverLevel;
        bool const  success   = sameLevel && executeDimensionTeleport(serverLevel, *pending);
        auto        status    = success ? Status::Succeeded : Status::Failed;
        if (!sameLevel || mStopping.load() || request.cancellation.isCancelled()) status = Status::Cancelled;
        if (request.relocateWithinDimension && request.cancellation.state) {
            std::scoped_lock lock(mDimensionMutex, progress.mutex);
            if (matchesLaunch() && mServerLevel == serverLevel && observerPulse.cancel == request.cancellation.state) {
                if (status == Status::Succeeded && observerPulse.current(serverLevel) && !mStopping.load()
                    && mReplayIsolationActive.load() && mSuppressServerSubTick.load())
                    observerPulse.ticks.allowAtLeast(core::replay::kReplayObserverPulseTicks);
                else resetObserverPulse();
            }
        }
        if (pending->completion) pending->completion({request.generation, status});
    }

    {
        std::scoped_lock lock(mDimensionMutex, progress.mutex);
        if (matchesLaunch() && mServerLevel == serverLevel) {
            bool const suppress = mReplayWorldJoined.load() && mSuppressServerSubTick.load();
            if (!suppress || !observerPulse.current(serverLevel)) resetObserverPulse();
            if (suppress && !observerPulse.ticks.tryConsume()) return;
        }
    }

    if (orig) {
        orig(serverLevel);
    }
}

// Native screen controllers and bindings

void AndroidGameRuntime::captureScreenModelFromController(void* ctrl, char const* source) noexcept {
    if (mStopping.load(std::memory_order_acquire) || !isSanePtr(ctrl)) {
        return;
    }
    int32_t const off = mDetourAnchors.mscScreenModelOff;
    if (off < 0) {
        return;
    }
    void* msm = readField<void*>(ctrl, off);
    if (!isSanePtr(msm)) {
        return;
    }
    void* prev = mScreenModel.exchange(msm, std::memory_order_release);
    if (prev == nullptr) {
        playback::log::info(
            game::activeContext(),
            "AndroidGameRuntime: captured ScreenModel via {}",
            source ? source : "unknown"
        );
    }
}

uint32_t AndroidGameRuntime::onMinecraftScreenControllerTick(void* controller) {
    DetourDepthGuard depthGuard(mActiveDetours);

    captureScreenModelFromController(controller, "mscTick");

    auto orig = reinterpret_cast<MscTickFn>(loadOrigPtr(mOrigMscTick));
    return orig ? orig(controller) : 0u;
}

uint32_t AndroidGameRuntime::onStartMenuScreenControllerTick(void* controller) {
    DetourDepthGuard depthGuard(mActiveDetours);

    captureScreenModelFromController(controller, "smscTick");

    auto orig = reinterpret_cast<MscTickFn>(loadOrigPtr(mOrigSmscTick));
    return orig ? orig(controller) : 0u;
}

void AndroidGameRuntime::leavePauseScreen(void* ctrl) noexcept {
    AndroidGameAnchors const& a = mDetourAnchors;
    if (!isCodePtrInImage(a.msmLeaveScreenVa, a) || a.mscScreenModelOff < 0 || !isSanePtr(ctrl)) {
        return;
    }
    void* model = readField<void*>(ctrl, a.mscScreenModelOff);
    if (!isSanePtr(model)) {
        return;
    }
    static std::string const kEmptyString;
    reinterpret_cast<MsmLeaveScreenFn>(mc::stripTag(a.msmLeaveScreenVa))(model, &kEmptyString, false);
}

uint32_t AndroidGameRuntime::onScreenControllerHandleEvent(void* ctrl, void* screenEvent) {
    DetourDepthGuard depthGuard(mActiveDetours);
    auto             orig = reinterpret_cast<ScHandleEventFn>(loadOrigPtr(mOrigScHandleEvent));

    if (!mStopping.load(std::memory_order_acquire) && isSanePtr(ctrl) && isSanePtr(screenEvent)) {
        uint32_t const evType    = readField<uint32_t>(screenEvent, 0);
        uint8_t const  isPressed = readField<uint8_t>(screenEvent, 0x28);
        if (evType == 1u && isPressed != 0u) {
            uint32_t const            btnHash = readField<uint32_t>(screenEvent, 0x08);
            uintptr_t const           vt      = mc::stripTag(readField<uintptr_t>(ctrl, 0));
            AndroidGameAnchors const& a       = mDetourAnchors;

            if (a.vtableStartMenuScreenController != 0 && vt == mc::stripTag(a.vtableStartMenuScreenController)) {
                captureScreenModelFromController(ctrl, "startMenuEvent");
                if (btnHash == fnv1a32("button.playback_open_replays")) {
                    std::function<void()> cb;
                    {
                        std::lock_guard lock(mNativeUiCallbacksMutex);
                        cb = mNativeUiCallbacks.onOpenReplays;
                    }
                    if (cb) {
                        cb();
                    }
                    return 0x28u;
                }
            } else if (a.vtablePauseScreenController != 0 && vt == mc::stripTag(a.vtablePauseScreenController)) {
                captureScreenModelFromController(ctrl, "pauseEvent");
                if (mRecordControlsEnabled.load(std::memory_order_acquire)) {
                    if (btnHash == fnv1a32("button.playback_record_toggle")) {
                        std::function<NativeUiSnapshot()> queryFn;
                        std::function<void()>             toggleCb;
                        {
                            std::lock_guard lock(mNativeUiCallbacksMutex);
                            queryFn  = mNativeUiCallbacks.querySnapshot;
                            toggleCb = mNativeUiCallbacks.onRecordToggle;
                        }
                        NativeUiSnapshot const snap = queryFn ? queryFn() : NativeUiSnapshot{};
                        if (snap.recordState == NativeRecordUiState::Hidden) {
                            return 0x20u;
                        }
                        if (toggleCb) {
                            toggleCb();
                            leavePauseScreen(ctrl);
                        }
                        return 0x10u;
                    }
                    if (btnHash == fnv1a32("button.playback_record_finish")) {
                        std::function<void()> cb;
                        {
                            std::lock_guard lock(mNativeUiCallbacksMutex);
                            cb = mNativeUiCallbacks.onRecordFinish;
                        }
                        if (cb) {
                            cb();
                        }
                        leavePauseScreen(ctrl);
                        return 0x10u;
                    }
                    if (btnHash == fnv1a32("button.playback_record_cancel")) {
                        std::function<void()> cb;
                        {
                            std::lock_guard lock(mNativeUiCallbacksMutex);
                            cb = mNativeUiCallbacks.onRecordCancel;
                        }
                        if (cb) {
                            cb();
                        }
                        leavePauseScreen(ctrl);
                        return 0x10u;
                    }
                }
            }
        }
    }

    return orig ? orig(ctrl, screenEvent) : 0u;
}

bool AndroidGameRuntime::onScreenControllerBind4(
    void*       ctrl,
    void const* bindingName,
    uint32_t    bindingHash,
    void const* bindingNameOverride,
    void*       bag
) {
    DetourDepthGuard depthGuard(mActiveDetours);
    auto             orig = reinterpret_cast<ScBind4Fn>(loadOrigPtr(mOrigScBind4));

    AndroidGameAnchors const&         a = mDetourAnchors;
    std::optional<ScopedHudEvalGuard> hudEvalGuard;
    if (presentationHooks.drivenHudGameType.load(std::memory_order_acquire) >= 0 && isSanePtr(ctrl)
        && (a.vtableHudScreenController == 0
            || mc::stripTag(readField<uintptr_t>(ctrl, 0)) == mc::stripTag(a.vtableHudScreenController))) {
        hudEvalGuard.emplace();
    }
    if (!mStopping.load(std::memory_order_acquire) && a.vtablePauseScreenController != 0
        && mRecordControlsEnabled.load(std::memory_order_acquire) && isSanePtr(ctrl)
        && mc::stripTag(readField<uintptr_t>(ctrl, 0)) == mc::stripTag(a.vtablePauseScreenController)) {
        mPauseScreenSeen.store(true, std::memory_order_release);
    }

    enum class BindingTarget : uint8_t { None, PauseBool, HudBool, HudString };
    BindingTarget targetKind = BindingTarget::None;

    switch (bindingHash) {
    case fnv1a32("#playback_record_controls_visible"):
    case fnv1a32("#playback_record_active"):
    case fnv1a32("#playback_record_idle"):
    case fnv1a32("#playback_record_recording"):
    case fnv1a32("#playback_record_paused"):
        if (!mRecordControlsEnabled.load(std::memory_order_acquire)) {
            return orig ? orig(ctrl, bindingName, bindingHash, bindingNameOverride, bag) : false;
        }
        targetKind = BindingTarget::PauseBool;
        break;
    case fnv1a32("#playback_record_indicator_visible"):
    case fnv1a32("#playback_record_indicator_top_right_visible"):
    case fnv1a32("#playback_record_indicator_top_left_visible"):
    case fnv1a32("#playback_record_is_recording"):
    case fnv1a32("#playback_record_is_paused"):
        if (!mRecordControlsEnabled.load(std::memory_order_acquire)) {
            return orig ? orig(ctrl, bindingName, bindingHash, bindingNameOverride, bag) : false;
        }
        targetKind = BindingTarget::HudBool;
        break;
    case fnv1a32("#playback_hud_hidden"):
    case fnv1a32("#playback_hud_chat_hidden"):
    case fnv1a32("#playback_hud_boss_bar_hidden"):
    case fnv1a32("#playback_hud_title_hidden"):
    case fnv1a32("#playback_hud_scoreboard_hidden"):
    case fnv1a32("#playback_hud_action_bar_hidden"):
    case fnv1a32("#playback_hud_touch_movement_hidden"):
    case fnv1a32("#move_stick_visible"):
    case fnv1a32("#joystick_visibility_hidden"):
        if (!mHudVisibilityEnabled.load(std::memory_order_acquire)) {
            return orig ? orig(ctrl, bindingName, bindingHash, bindingNameOverride, bag) : false;
        }
        targetKind = BindingTarget::HudBool;
        break;
    case fnv1a32("#playback_record_status_text"):
    case fnv1a32("#playback_record_time_text"):
        if (!mRecordControlsEnabled.load(std::memory_order_acquire)) {
            return orig ? orig(ctrl, bindingName, bindingHash, bindingNameOverride, bag) : false;
        }
        targetKind = BindingTarget::HudString;
        break;
    default:
        return orig ? orig(ctrl, bindingName, bindingHash, bindingNameOverride, bag) : false;
    }

    if (mStopping.load(std::memory_order_acquire) || !isSanePtr(ctrl) || !isSanePtr(bindingNameOverride)
        || !isSanePtr(bag)) {
        return orig ? orig(ctrl, bindingName, bindingHash, bindingNameOverride, bag) : false;
    }

    auto const* ov = reinterpret_cast<std::string const*>(bindingNameOverride);
    if (ov->empty() || ov->size() > 256u) {
        return orig ? orig(ctrl, bindingName, bindingHash, bindingNameOverride, bag) : false;
    }

    uintptr_t const vt = mc::stripTag(readField<uintptr_t>(ctrl, 0));

    if (targetKind == BindingTarget::PauseBool) {
        if (a.vtablePauseScreenController != 0 && vt != mc::stripTag(a.vtablePauseScreenController)) {
            return orig ? orig(ctrl, bindingName, bindingHash, bindingNameOverride, bag) : false;
        }
    } else {
        if (a.vtableHudScreenController != 0 && vt != mc::stripTag(a.vtableHudScreenController)) {
            return orig ? orig(ctrl, bindingName, bindingHash, bindingNameOverride, bag) : false;
        }
    }

    bool const isStringBinding = (targetKind == BindingTarget::HudString);
    if (isStringBinding ? !isCodePtrInImage(a.uiPropertyBagSetStringVa, a)
                        : !isCodePtrInImage(a.uiPropertyBagSetBoolVa, a)) {
        return orig ? orig(ctrl, bindingName, bindingHash, bindingNameOverride, bag) : false;
    }

    std::function<NativeUiSnapshot()> queryFn;
    {
        std::lock_guard lock(mNativeUiCallbacksMutex);
        queryFn = mNativeUiCallbacks.querySnapshot;
    }
    NativeUiSnapshot const snap = queryFn ? queryFn() : NativeUiSnapshot{};

    if (isStringBinding) {
        std::string const& strVal =
            (bindingHash == fnv1a32("#playback_record_status_text")) ? snap.statusText : snap.timeText;
        reinterpret_cast<UiPropertyBagSetStringFn>(mc::stripTag(a.uiPropertyBagSetStringVa))(
            bag,
            ov->c_str(),
            ov->size(),
            &strVal
        );
        return true;
    }

    bool val = false;
    switch (bindingHash) {
    case fnv1a32("#playback_record_controls_visible"):
        if (a.vtablePauseScreenController != 0) {
            mPauseControlsBound.store(true, std::memory_order_release);
        }
        val = (snap.recordState != NativeRecordUiState::Hidden);
        break;
    case fnv1a32("#playback_record_active"):
        val = core::ui::isRecordingActiveState(snap.recordState);
        break;
    case fnv1a32("#playback_record_idle"):
        val = (snap.recordState == NativeRecordUiState::Idle);
        break;
    case fnv1a32("#playback_record_recording"):
    case fnv1a32("#playback_record_is_recording"):
        val = (snap.recordState == NativeRecordUiState::Recording);
        break;
    case fnv1a32("#playback_record_paused"):
    case fnv1a32("#playback_record_is_paused"):
        val = (snap.recordState == NativeRecordUiState::Paused);
        break;
    case fnv1a32("#playback_record_indicator_visible"):
        val = core::ui::isRecordingIndicatorVisible(snap.recordState, snap.indicatorPos, snap.thumbnailPending);
        break;
    case fnv1a32("#playback_record_indicator_top_right_visible"):
        val = core::ui::isRecordingIndicatorVisibleAt(
            snap.recordState,
            snap.indicatorPos,
            NativeIndicatorPos::TopRight,
            snap.thumbnailPending
        );
        break;
    case fnv1a32("#playback_record_indicator_top_left_visible"):
        val = core::ui::isRecordingIndicatorVisibleAt(
            snap.recordState,
            snap.indicatorPos,
            NativeIndicatorPos::TopLeft,
            snap.thumbnailPending
        );
        break;
    case fnv1a32("#playback_hud_hidden"):
        val = snap.wholeHudHidden;
        break;
    case fnv1a32("#playback_hud_chat_hidden"):
        val = snap.chatHidden;
        break;
    case fnv1a32("#playback_hud_boss_bar_hidden"):
        val = snap.bossBarHidden;
        break;
    case fnv1a32("#playback_hud_title_hidden"):
        val = snap.titleHidden;
        break;
    case fnv1a32("#playback_hud_scoreboard_hidden"):
        val = snap.scoreboardHidden;
        break;
    case fnv1a32("#playback_hud_action_bar_hidden"):
        val = snap.actionBarHidden;
        break;
    case fnv1a32("#playback_hud_touch_movement_hidden"):
        val = snap.touchMovementHidden;
        break;
    case fnv1a32("#move_stick_visible"):
        if (!snap.touchMovementHidden) {
            return orig ? orig(ctrl, bindingName, bindingHash, bindingNameOverride, bag) : false;
        }
        val = false;
        break;
    case fnv1a32("#joystick_visibility_hidden"):
        if (!snap.touchMovementHidden) {
            return orig ? orig(ctrl, bindingName, bindingHash, bindingNameOverride, bag) : false;
        }
        val = true;
        break;
    default:
        break;
    }

    reinterpret_cast<UiPropertyBagSetBoolFn>(mc::stripTag(a.uiPropertyBagSetBoolVa))(
        bag,
        ov->c_str(),
        ov->size(),
        &val
    );
    return true;
}

// Container lifetime

bool AndroidGameRuntime::isContainerKeepOpenInstalled() const noexcept {
    return !mStopping.load(std::memory_order_acquire) && mContainerKeepOpenHooked.load(std::memory_order_acquire);
}

bool AndroidGameRuntime::isContainerKeepOpenAvailable() const noexcept {
    return isContainerKeepOpenInstalled() && mUpdateHooked.load(std::memory_order_acquire)
        && isSanePtr(mClientInstance.load(std::memory_order_acquire));
}

bool AndroidGameRuntime::setContainerKeepOpen(bool enable) {
    std::lock_guard lock(mContainerKeepOpenMutex);
    bool const      enabled = enable && installContainerKeepOpenLocked() && isContainerKeepOpenAvailable();
    mContainerKeepOpenEnabled.store(enabled, std::memory_order_release);
    presentationHooks.previewEnabled = enabled;
    return enabled == enable;
}

bool AndroidGameRuntime::installContainerKeepOpenLocked() {
    if (isContainerKeepOpenInstalled()) return true;
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    if (mStopping.load(std::memory_order_acquire) || !mUpdateHooked.load(std::memory_order_acquire) || !mHookOwner)
        return false;
    auto const& vas = mDetourAnchors.containerIsStillValidVas;
    if (vas.empty() || vas.size() > kMaxContainerKeepOpenHooks) {
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: unsupported container keep-open target count {}",
            vas.size()
        );
        return false;
    }
    for (size_t i = 0; i < vas.size(); ++i) {
        std::atomic<bool> slotHooked{false};
        if (!installDetour(
                vas[i],
                mDetourAnchors,
                kContainerIsStillValidTrampolines[i],
                mOrigContainerIsStillValid[i],
                mHookOwner->containerIsStillValidHooks[i],
                slotHooked,
                "ContainerScreenController::_isStillValid"
            )) {
            releaseContainerKeepOpenLocked();
            return false;
        }
        mHookedContainerIsStillValidVa[i] = vas[i];
        ++mContainerKeepOpenHookCount;
    }
    if (mStopping.load(std::memory_order_acquire)) {
        releaseContainerKeepOpenLocked();
        return false;
    }
    mContainerKeepOpenHooked.store(true, std::memory_order_release);
    return true;
#else
    return false;
#endif
}

void AndroidGameRuntime::releaseContainerKeepOpen() {
    std::lock_guard lock(mContainerKeepOpenMutex);
    releaseContainerKeepOpenLocked();
}

void AndroidGameRuntime::releaseContainerKeepOpenLocked() {
    mContainerKeepOpenEnabled.store(false, std::memory_order_release);
    presentationHooks.previewEnabled = false;
    mContainerKeepOpenHooked.store(false, std::memory_order_release);
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    if (mHookOwner) {
        for (size_t i = 0; i < mContainerKeepOpenHookCount; ++i) {
            mHookOwner->containerIsStillValidHooks[i].reset();
        }
    }
#endif
    mHookedContainerIsStillValidVa.fill(0);
    mContainerKeepOpenHookCount = 0;
}

uint64_t AndroidGameRuntime::containerKeepOpenOverrides() const noexcept {
    return mContainerKeepOpenOverrides.load(std::memory_order_relaxed);
}

bool AndroidGameRuntime::onContainerIsStillValid(size_t index, void* ctrl) {
    DetourDepthGuard depthGuard(mActiveDetours);

    if (index >= kMaxContainerKeepOpenHooks) {
        return false;
    }
    auto orig = reinterpret_cast<ContainerIsStillValidFn>(loadOrigPtr(mOrigContainerIsStillValid[index]));
    if (!orig) {
        return false;
    }
    bool const valid = orig(ctrl);
    if (!valid && !mStopping.load(std::memory_order_acquire)
        && mContainerKeepOpenEnabled.load(std::memory_order_acquire)) {
        mContainerKeepOpenOverrides.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    return valid;
}

// Export viewport and render submission

bool AndroidGameRuntime::configureExportRenderSize(uint32_t width, uint32_t height) {
    int const limit = AndroidEglOverlay::instance().maxRenderTargetSize();
    if (width == 0u || height == 0u || width > 16384u || height > 16384u
        || (limit > 0 && std::max(width, height) > static_cast<uint32_t>(limit))) {
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: invalid export render size {}x{}",
            width,
            height
        );
        return false;
    }
    if (mStopping.load(std::memory_order_acquire)) {
        return false;
    }

    std::lock_guard lock(mBgfxResizeMutex);
    if (mStopping.load(std::memory_order_acquire) || mExportRenderRestorePending.load(std::memory_order_acquire)) {
        return false;
    }
    if (!mUpdateHooked.load(std::memory_order_acquire)) return false;
    if (!mBgfxResizeHooked.load(std::memory_order_acquire)
        || !mBgfxGlContextResizeHooked.load(std::memory_order_acquire)) {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
        AndroidGameAnchors anchorsCopy;
        bool               initialized = false;
        {
            std::lock_guard lifecycleLock(mLifecycleMutex);
            initialized = mInitialized;
            anchorsCopy = mDetourAnchors;
        }
        if (!initialized || mStopping.load(std::memory_order_acquire) || !anchorsCopy.bgfxOffscreenExportReady()
            || !anchorsCopy.exportViewportReady() || !mHookOwner) {
            playback::log::warn(
                game::activeContext(),
                "AndroidGameRuntime: offscreen export anchors or runtime not ready"
            );
            return false;
        }
        if (!mBgfxResizeHooked.load(std::memory_order_acquire)
            && !installDetour(
                anchorsCopy.bgfxGlSubmitVa,
                anchorsCopy,
                hookEntry<&AndroidGameRuntime::bgfxGlSubmitDetour>(),
                mOrigBgfxGlSubmit,
                mHookOwner->bgfxGlSubmitHook,
                mBgfxResizeHooked,
                "RendererContextGL::submit"
            )) {
            playback::log::warn(game::activeContext(), "AndroidGameRuntime: failed to hook RendererContextGL::submit");
            return false;
        }
        if (!mBgfxGlContextResizeHooked.load(std::memory_order_acquire)
            && !installDetour(
                anchorsCopy.bgfxGlContextResizeVa,
                anchorsCopy,
                hookEntry<&AndroidGameRuntime::bgfxGlContextResizeDetour>(),
                mOrigBgfxGlContextResize,
                mHookOwner->bgfxGlContextResizeHook,
                mBgfxGlContextResizeHooked,
                "GlContext::resize"
            )) {
            playback::log::warn(game::activeContext(), "AndroidGameRuntime: failed to hook GlContext::resize");
            return false;
        }
#else
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: bgfx export resize hook unavailable without preloader hook backend"
        );
        return false;
#endif
    }

    mSuppressGlContextResize.store(true, std::memory_order_release);
    mExportFboReleasePending.store(false, std::memory_order_release);
    mExportRestoreSuppressFrames.store(0, std::memory_order_release);
    mLastExportSubmitFrameW.store(0, std::memory_order_relaxed);
    mLastExportSubmitFrameH.store(0, std::memory_order_relaxed);
    mExportFboWarned.store(false, std::memory_order_release);
    mExportRenderWidth.store(width, std::memory_order_release);
    mExportRenderHeight.store(height, std::memory_order_release);
    enqueueGameTask([this, width, height](void* ci) { applyExportViewport(ci, width, height); });
    return true;
}

void AndroidGameRuntime::restoreExportRenderSize() {
    std::unique_lock lock(mBgfxResizeMutex);
    if (!isExportRenderSizeActive() && !hasPendingExportViewportRestore()
        && !mExportRenderRestorePending.load(std::memory_order_acquire))
        return;
    if (isExportRenderSizeActive()) mExportFboReleasePending.store(true, std::memory_order_release);
    mExportRenderWidth.store(0u, std::memory_order_release);
    mExportRenderHeight.store(0u, std::memory_order_release);
    mLastExportSubmitFrameW.store(0, std::memory_order_relaxed);
    mLastExportSubmitFrameH.store(0, std::memory_order_relaxed);
    mExportRestoreSuppressFrames.store(8, std::memory_order_release);
    // A cancelled export may never have reached the game thread to save a viewport.
    if (!hasPendingExportViewportRestore()) return;
    mExportRenderRestorePending.store(true, std::memory_order_release);
    if (isOnGameThread()) {
        lock.unlock();
        applyExportViewport(mClientInstance.load(std::memory_order_acquire), 0, 0);
    } else {
        enqueueGameTask([this](void* ci) { applyExportViewport(ci, 0, 0); }, false, true);
    }
}

void AndroidGameRuntime::applyExportViewport(void* ci, uint32_t width, uint32_t height) {
    bool const restore = width == 0 || height == 0;
    if (restore) {
        if (!hasPendingExportViewportRestore() || !mExportRenderRestorePending.load(std::memory_order_acquire)) return;
    } else if (!isExportRenderSizeActive()) {
        return;
    }
    auto const& a  = mDetourAnchors;
    void* const mg = getMinecraftGamePtr(ci, a);
    if (!mg) return;
    using SetSize     = void (*)(void*, int, int);
    using GetViewport = AndroidViewportInfo const* (*)(void*);
    using SetViewport = void (*)(void*, AndroidViewportInfo const*);
    auto const setRenderingSize =
        reinterpret_cast<SetSize>(resolveInstanceVtableFn(mg, a.mgSetRenderingSizeSlot, a.mgSetRenderingSizeVa, a));
    auto const setUiSize = resolveInstanceVtableFn(mg, a.mgSetUiSizeSlot, a.mgSetUiSizeVa, a);
    auto const setViewport =
        reinterpret_cast<SetViewport>(resolveInstanceVtableFn(ci, a.ciSetViewportInfoSlot, a.ciSetViewportInfoVa, a));
    if (!setRenderingSize || !setUiSize || !setViewport) return;
    auto const applySize = [&](int w, int h, AndroidViewportInfo const& vp) {
        setRenderingSize(mg, w, h);
        if (a.mgSetUiSizeTakesScale) {
            using SetSizeWithScale = void (*)(void*, int, int, float);
            reinterpret_cast<SetSizeWithScale>(setUiSize)(mg, w, h, 0.0f);
        } else {
            reinterpret_cast<SetSize>(setUiSize)(mg, w, h);
        }
        setViewport(ci, &vp);
    };
    if (restore) {
        applySize(mExportRestoreWidth, mExportRestoreHeight, mSavedExportViewport);
        std::lock_guard lock(mBgfxResizeMutex);
        mExportRenderRestorePending.store(false, std::memory_order_release);
        mExportViewportSaved.store(false, std::memory_order_release);
        return;
    }
    if (!hasPendingExportViewportRestore()) {
        auto const getViewport = reinterpret_cast<GetViewport>(
            resolveInstanceVtableFn(ci, a.ciGetViewportInfoSlot, a.ciGetViewportInfoVa, a)
        );
        auto const* vp = getViewport ? getViewport(ci) : nullptr;
        if (!isSanePtr(vp)) return;
        auto const saved       = readField<AndroidViewportInfo>(vp, 0);
        auto const restoreSize = [](float size, int fallback) {
            return std::isfinite(size) && size >= 1.0f && static_cast<double>(size) <= std::numeric_limits<int>::max()
                     ? static_cast<int>(size)
                     : fallback;
        };
        auto&     overlay    = AndroidEglOverlay::instance();
        int const surfaceW   = overlay.surfaceWidth();
        int const surfaceH   = overlay.surfaceHeight();
        mExportRestoreWidth  = surfaceW > 0 ? surfaceW : restoreSize(saved.sizeX, 0);
        mExportRestoreHeight = surfaceH > 0 ? surfaceH : restoreSize(saved.sizeY, 0);
        if (mExportRestoreWidth < 1 || mExportRestoreHeight < 1) return;
        {
            // Serialize publication with cancellation and shutdown, without locking across native calls.
            std::lock_guard lock(mBgfxResizeMutex);
            if (mStopping.load(std::memory_order_acquire) || !isExportRenderSizeActive()) return;
            mSavedExportViewport = saved;
            mExportViewportSaved.store(true, std::memory_order_release);
        }
        playback::log::info(
            game::activeContext(),
            "AndroidGameRuntime: saved viewport size=({}, {}) offset=({}, {}) depth=({}, {}) surface={}x{} "
            "target={}x{}",
            saved.sizeX,
            saved.sizeY,
            saved.offsetX,
            saved.offsetY,
            saved.minDepth,
            saved.maxDepth,
            surfaceW,
            surfaceH,
            width,
            height
        );
    }
    AndroidViewportInfo const exportVp{
        static_cast<float>(width),
        static_cast<float>(height),
        0,
        0,
        mSavedExportViewport.minDepth,
        mSavedExportViewport.maxDepth
    };
    applySize(static_cast<int>(width), static_cast<int>(height), exportVp);
}

void AndroidGameRuntime::reapplyExportViewportOnGameThread(void* ci) {
    if (!isExportRenderSizeActive() || !hasPendingExportViewportRestore() || !isSanePtr(ci)) return;
    uint32_t const targetW = mExportRenderWidth.load(std::memory_order_acquire);
    uint32_t const targetH = mExportRenderHeight.load(std::memory_order_acquire);
    if (!targetW || !targetH) return;
    auto const& a     = mDetourAnchors;
    using SetViewport = void (*)(void*, AndroidViewportInfo const*);
    auto const setViewport =
        reinterpret_cast<SetViewport>(resolveInstanceVtableFn(ci, a.ciSetViewportInfoSlot, a.ciSetViewportInfoVa, a));
    if (!setViewport) return;
    AndroidViewportInfo const vp{
        static_cast<float>(targetW),
        static_cast<float>(targetH),
        0.0f,
        0.0f,
        mSavedExportViewport.minDepth,
        mSavedExportViewport.maxDepth
    };
    setViewport(ci, &vp);
}

} // namespace playback::platform::android
