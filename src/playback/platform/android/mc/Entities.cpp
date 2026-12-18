#include "playback/platform/android/runtime/AndroidGameRuntime.h"

#include "playback/platform/android/mc/AddressNorm.h"
#include "playback/platform/android/mc/RuntimeInternal.h"
#include "playback/platform/android/runtime/EntityComponentProbe.h"

#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/ports/PlatformHost.h"
#include "playback/visuals/ReplayHudVisibility.h"

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
#include <pl/memory/Hook.hpp>
#endif

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <utility>
#include <vector>

namespace playback::platform::android {

using namespace detail;

void AndroidGameRuntime::setWorldEntitiesProvider(WorldEntitiesProvider provider) {
    std::lock_guard lock(mWorldEntitiesProviderMutex);
    mWorldEntitiesProvider = std::move(provider);
}

bool AndroidGameRuntime::hasEntity(int64_t uniqueId) const {
    if (!isOnGameThread() || mStopping.load()) return false;
    auto const& a  = mDetourAnchors;
    void* const ci = mClientInstance.load();
    if (!isSanePtr(ci) || !isCodePtrInImage(a.ciGetLevelVa, a) || !isCodePtrInImage(a.levelFetchEntityVa, a))
        return false;
    void* const level = reinterpret_cast<CiPtrFn>(mc::stripTag(a.ciGetLevelVa))(ci);
    using FetchEntity = void* (*)(void*, int64_t, bool);
    return isSanePtr(level)
        && reinterpret_cast<FetchEntity>(mc::stripTag(a.levelFetchEntityVa))(level, uniqueId, false);
}

std::vector<state::ViewportEntityView> AndroidGameRuntime::queryWorldEntities() const {
    WorldEntitiesProvider provider;
    {
        std::lock_guard lock(mWorldEntitiesProviderMutex);
        provider = mWorldEntitiesProvider;
    }
    if (provider) {
        if (auto provided = provider(); provided.has_value()) {
            std::vector<state::ViewportEntityView> out;
            out.reserve(provided->size());
            for (auto& snap : *provided) {
                state::ViewportEntityView view{};
                view.choice   = std::move(snap.choice);
                view.label    = std::move(snap.label);
                view.x        = snap.x;
                view.y        = snap.y;
                view.z        = snap.z;
                view.height   = snap.height;
                view.distance = snap.distance;
                view.recorder = snap.recorder;
                view.player   = snap.player;
                view.mob      = snap.mob;
                view.filter   = snap.filter;
                out.push_back(std::move(view));
            }
            return out;
        }
    }

    if (!isInWorld()) {
        return {};
    }
    AndroidLivePose const pose = readLivePose();
    if (!pose.valid) {
        return {};
    }

    state::ViewportEntityView localPlayer;
    localPlayer.choice   = "";
    localPlayer.label    = "LocalPlayer";
    localPlayer.x        = pose.x;
    localPlayer.y        = pose.y;
    localPlayer.z        = pose.z;
    localPlayer.height   = 1.8f;
    localPlayer.distance = 0.0f;
    localPlayer.recorder = true;
    localPlayer.player   = true;
    localPlayer.mob      = false;
    localPlayer.filter   = 0;
    return {std::move(localPlayer)};
}

AndroidGameRuntime::RawOpaqueVector AndroidGameRuntime::onExtractRenderTextObjects(
    void*       self,
    void*       font,
    void*       tessellator,
    void*       actor,
    void const* str,
    RawVec3     camTargetPos,
    float       a,
    RawColor    color
) {
    DetourDepthGuard depthGuard(mActiveDetours);

    if (!mStopping.load(std::memory_order_acquire) && mHudVisibilityEnabled.load(std::memory_order_acquire)
        && actor != nullptr) {
        uintptr_t const vptr = mc::stripTag(*reinterpret_cast<uintptr_t const*>(actor));
        bool const      isPlayer =
            (vptr != 0)
            && ((mDetourAnchors.vtableLocalPlayer != 0 && vptr == mc::stripTag(mDetourAnchors.vtableLocalPlayer))
                || (mDetourAnchors.vtableRemotePlayer != 0 && vptr == mc::stripTag(mDetourAnchors.vtableRemotePlayer))
                || (mDetourAnchors.vtablePlayer != 0 && vptr == mc::stripTag(mDetourAnchors.vtablePlayer)));
        if (visuals::isNameTagHiddenNow(isPlayer)) {
            return {};
        }
    }

    auto orig = reinterpret_cast<ExtractRenderTextObjectsFn>(loadOrigPtr(mOrigExtractRenderTextObjects));
    if (orig) {
        return orig(self, font, tessellator, actor, str, camTargetPos, a, color);
    }
    return {};
}

bool AndroidGameRuntime::setEntityRenderHooksEnabled(bool enable) {
    std::lock_guard lock(mEntityRenderMutex);
    if (enable && isSubjectHidingInstalled()) return true;
    // Revoke publication before removing any hook, including on a failed re-install.
    mEntityRenderHooked.store(false, std::memory_order_release);
    setExportSubjectHidden(false);
    if (!enable) {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
        if (mHookOwner) {
            mHookOwner->actorRenderDispatcherRender3Hook.reset();
            mHookOwner->actorRenderDispatcherRender5Hook.reset();
            mHookOwner->actorRenderDispatcherRender6Hook.reset();
        }
#endif
        mEntityRender3Hooked.store(false, std::memory_order_release);
        mEntityRender5Hooked.store(false, std::memory_order_release);
        mEntityRender6Hooked.store(false, std::memory_order_release);
        return true;
    }

    if (mStopping.load(std::memory_order_acquire)) {
        return false;
    }

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    AndroidGameAnchors anchorsCopy;
    bool               initialized = false;
    {
        std::lock_guard lifecycleLock(mLifecycleMutex);
        initialized = mInitialized;
        anchorsCopy = mDetourAnchors;
    }
    if (!initialized || mStopping.load(std::memory_order_acquire) || !mHookOwner) {
        return false;
    }

    auto rollback = [&]() {
        mHookOwner->actorRenderDispatcherRender3Hook.reset();
        mHookOwner->actorRenderDispatcherRender5Hook.reset();
        mHookOwner->actorRenderDispatcherRender6Hook.reset();
        mEntityRender3Hooked.store(false, std::memory_order_release);
        mEntityRender5Hooked.store(false, std::memory_order_release);
        mEntityRender6Hooked.store(false, std::memory_order_release);
        mEntityRenderHooked.store(false, std::memory_order_release);
    };

    bool const render6Ok = mEntityRender6Hooked.load(std::memory_order_acquire)
                        || installDetour(
                               anchorsCopy.actorRenderDispatcherRender6Va,
                               anchorsCopy,
                               hookEntry<&actorRenderDispatcherRender6Detour>(),
                               mOrigActorRenderDispatcherRender6,
                               mHookOwner->actorRenderDispatcherRender6Hook,
                               mEntityRender6Hooked,
                               "ActorRenderDispatcher::render6"
                        );
    bool const render5Ok = mEntityRender5Hooked.load(std::memory_order_acquire)
                        || installDetour(
                               anchorsCopy.actorRenderDispatcherRender5Va,
                               anchorsCopy,
                               hookEntry<&actorRenderDispatcherRender5Detour>(),
                               mOrigActorRenderDispatcherRender5,
                               mHookOwner->actorRenderDispatcherRender5Hook,
                               mEntityRender5Hooked,
                               "ActorRenderDispatcher::render5"
                        );
    bool const render3Ok = mEntityRender3Hooked.load(std::memory_order_acquire)
                        || installDetour(
                               anchorsCopy.actorRenderDispatcherRender3Va,
                               anchorsCopy,
                               hookEntry<&actorRenderDispatcherRender3Detour>(),
                               mOrigActorRenderDispatcherRender3,
                               mHookOwner->actorRenderDispatcherRender3Hook,
                               mEntityRender3Hooked,
                               "ActorRenderDispatcher::render3"
                        );

    if (render6Ok && render5Ok && render3Ok && !mStopping.load(std::memory_order_acquire)) {
        mEntityRenderHooked.store(true, std::memory_order_release);
        ports::logInfo("AndroidGameRuntime: installed ActorRenderDispatcher entity visibility hooks");
        return true;
    }

    ports::logWarn(
        "AndroidGameRuntime: entity render hooks incomplete (render6={}, render5={}, render3={}); rolling back",
        render6Ok,
        render5Ok,
        render3Ok
    );
    rollback();
    return false;
#else
    ports::logWarn("AndroidGameRuntime: entity render hooks unavailable without preloader hook backend");
    return false;
#endif
}

bool AndroidGameRuntime::isEntityRenderHooksInstalled() const noexcept {
    return !mStopping.load(std::memory_order_acquire) && mEntityRenderHooked.load(std::memory_order_acquire)
        && mEntityRender3Hooked.load(std::memory_order_acquire) && mEntityRender5Hooked.load(std::memory_order_acquire)
        && mEntityRender6Hooked.load(std::memory_order_acquire);
}

bool AndroidGameRuntime::isSubjectHidingInstalled() const noexcept { return isEntityRenderHooksInstalled(); }

void AndroidGameRuntime::setExportSubjectProvider(std::function<std::optional<int64_t>()> provider) {
    std::unique_lock lock(mEntityVisibilityMutex);
    mExportSubjectProvider = std::move(provider);
    mExportHiddenRuntimeId.store(0, std::memory_order_release);
    mExportHiddenUniqueId.store(0, std::memory_order_release);
}

void AndroidGameRuntime::setExportSubjectHidden(bool hidden) {
    std::function<std::optional<int64_t>()> provider;
    if (hidden && isSubjectHidingInstalled()) {
        std::shared_lock lock(mEntityVisibilityMutex);
        provider = mExportSubjectProvider;
    }
    // Never call into the session under a render lock. A shot may change on consecutive hidden frames.
    auto const id       = provider ? provider().value_or(0) : 0;
    bool const recorded = id == core::protocol::kRecordedPlayerUniqueId;
    {
        std::unique_lock lock(mEntityVisibilityMutex);
        if (!hidden || !id || !mExportSubjectProvider || !isSubjectHidingInstalled()) {
            mExportHiddenRuntimeId.store(0, std::memory_order_release);
            mExportHiddenUniqueId.store(0, std::memory_order_release);
            return;
        }
        mExportHiddenRuntimeId.store(
            recorded ? core::protocol::kRecordedPlayerRuntimeId : 0,
            std::memory_order_release
        );
        mExportHiddenUniqueId.store(id, std::memory_order_release);
    }
    if (recorded) return;

    // Session IDs are unique IDs, not runtime IDs. Keep the unique ID usable for the very first
    // render while a request from the render thread is waiting for the next client update.
    auto resolve = [this, id](void*) {
        if (!isSubjectHidingInstalled() || mExportHiddenUniqueId.load() != id) return;
        auto* const level = mClientLevel.load(std::memory_order_acquire);
        if (!isSanePtr(level)) return;
        auto const& a  = mDetourAnchors;
        auto const  fn = resolveInstanceVtableFn(level, a.levelFetchEntitySlot, a.levelFetchEntityVa, a);
        if (!fn) return;
        using FetchEntity = void* (*)(void*, int64_t, bool);
        auto* const actor = reinterpret_cast<FetchEntity>(fn)(level, id, false);
        if (!isSanePtr(actor)) return;
        auto const runtimeId =
            probeEnttActorComponent<uint64_t>(mc::stripTag(reinterpret_cast<uintptr_t>(actor)), kRuntimeIdComponentId);
        std::unique_lock lock(mEntityVisibilityMutex);
        if (isSubjectHidingInstalled() && mExportHiddenUniqueId.load() == id)
            mExportHiddenRuntimeId.store(runtimeId.value_or(0));
    };
    if (isOnGameThread()) resolve(nullptr);
    else enqueueGameTask(std::move(resolve));
}

void AndroidGameRuntime::setEntityVisibility(core::replay::EntityVisibilityState state) {
    bool const filtersActors = core::replay::filtersAnyActor(state);
    bool const hideParticles = state.hideParticles;
    if (!filtersActors && !hideParticles) {
        clearEntityVisibility();
        return;
    }
    {
        std::unique_lock lock(mEntityVisibilityMutex);
        mEntityVisibility = std::move(state);
    }
    mEntityVisibilityFiltersActors.store(filtersActors, std::memory_order_release);
    mEntityVisibilityHideParticles.store(hideParticles, std::memory_order_release);
}

void AndroidGameRuntime::clearEntityVisibility() {
    mEntityVisibilityFiltersActors.store(false, std::memory_order_release);
    mEntityVisibilityHideParticles.store(false, std::memory_order_release);
    std::unique_lock lock(mEntityVisibilityMutex);
    mEntityVisibility = {};
}

bool AndroidGameRuntime::areReplayParticlesHidden() const noexcept {
    return mEntityVisibilityHideParticles.load(std::memory_order_acquire) && visuals::isReplayHudContextActive();
}

void* AndroidGameRuntime::getActorSpatialNetworkData(void const* actor) const noexcept {
    if (mStopping.load(std::memory_order_acquire) || !isSanePtr(actor)) {
        return nullptr;
    }
    AndroidGameAnchors const& a = mDetourAnchors;
    if (!isCodePtrInImage(a.actorGetSpatialNetworkDataVa, a)) {
        return nullptr;
    }
    void* const data =
        reinterpret_cast<ActorGetSpatialNetworkDataFn>(mc::stripTag(a.actorGetSpatialNetworkDataVa))(actor);
    return isSanePtr(data) ? data : nullptr;
}

bool AndroidGameRuntime::isSpectatorPlayer(uintptr_t actorAddr) const noexcept {
    auto const gameType = probeEnttActorComponent<int32_t>(actorAddr, kActorGameTypeComponentId);
    return gameType && *gameType == kGameTypeSpectator;
}

bool AndroidGameRuntime::isActorFilteredOut(void const* actor) const noexcept {
    if (!isSanePtr(actor)) return false;
    bool const exportHidden = mExportHiddenUniqueId.load(std::memory_order_acquire) != 0;
    if (!exportHidden && !mEntityVisibilityFiltersActors.load(std::memory_order_acquire)) {
        return false;
    }
    bool const hudActive = visuals::isReplayHudContextActive();
    if (!exportHidden && !hudActive) {
        return false;
    }

    uintptr_t const actorAddr = mc::stripTag(reinterpret_cast<uintptr_t>(actor));
    uintptr_t       vptr      = 0;
    if (!readProcessMemory(actorAddr, sizeof(vptr), &vptr)) {
        return false;
    }
    vptr = mc::stripTag(vptr);
    if (mDetourAnchors.vtableLocalPlayer != 0 && vptr == mc::stripTag(mDetourAnchors.vtableLocalPlayer)) {
        return false;
    }

    bool const isPlayer =
        (vptr != 0)
        && ((mDetourAnchors.vtableRemotePlayer != 0 && vptr == mc::stripTag(mDetourAnchors.vtableRemotePlayer))
            || (mDetourAnchors.vtablePlayer != 0 && vptr == mc::stripTag(mDetourAnchors.vtablePlayer)));

    std::shared_lock       lock(mEntityVisibilityMutex);
    std::optional<int64_t> uniqueId;
    if (auto const id = mExportHiddenUniqueId.load(); id != 0 && isSubjectHidingInstalled()) {
        auto const runtimeId = mExportHiddenRuntimeId.load();
        if (runtimeId && probeEnttActorComponent<uint64_t>(actorAddr, kRuntimeIdComponentId) == runtimeId) return true;
        uniqueId = probeEnttActorComponent<int64_t>(actorAddr, kActorUniqueIdComponentId);
        if (uniqueId == id) return true;
    }
    if (!hudActive || !mEntityVisibilityFiltersActors.load(std::memory_order_acquire)) {
        return false;
    }
    auto const& s = mEntityVisibility;

    if (!s.hiddenUniqueIds.empty()) {
        if (!uniqueId) uniqueId = probeEnttActorComponent<int64_t>(actorAddr, kActorUniqueIdComponentId);
        if (core::replay::isEntityFilteredOut(s, false, false, uniqueId, std::nullopt, std::nullopt)) {
            return true;
        }
    }

    if (isPlayer) {
        bool const isSpectator = s.hideSpectators && !s.hidePlayers && isSpectatorPlayer(actorAddr);
        return core::replay::isEntityFilteredOut(s, true, isSpectator, uniqueId, std::nullopt, std::nullopt);
    }

    if (!s.hideItemDrops && !s.hideXpOrbs && !s.hideProjectiles && !s.hideHostileMobs && !s.hidePassiveMobs
        && !s.hideOtherEntities) {
        return false;
    }

    auto const typeOpt = probeEnttActorComponent<uint32_t>(actorAddr, kActorTypeComponentId);
    if (!typeOpt) {
        return false;
    }

    std::optional<uint32_t> categoriesOpt;
    if (mDetourAnchors.actorCategoriesOff >= 0) {
        uint32_t categories = 0;
        if (readProcessMemory(
                actorAddr + static_cast<uintptr_t>(mDetourAnchors.actorCategoriesOff),
                sizeof(categories),
                &categories
            )) {
            categoriesOpt = categories;
        }
    }
    return core::replay::isEntityFilteredOut(s, false, false, uniqueId, typeOpt, categoriesOpt);
}

void AndroidGameRuntime::onActorRenderDispatcherRender6(
    void*       self,
    void*       ctx,
    void*       actor,
    void const* cameraTargetPos,
    void const* pos,
    void const* rot,
    bool        ignoreLighting
) {
    DetourDepthGuard depthGuard(mActiveDetours);

    if (!mStopping.load(std::memory_order_acquire) && isActorFilteredOut(actor)) {
        return;
    }

    auto orig = reinterpret_cast<ActorRenderDispatcherRender6Fn>(loadOrigPtr(mOrigActorRenderDispatcherRender6));
    if (orig) {
        orig(self, ctx, actor, cameraTargetPos, pos, rot, ignoreLighting);
    }
}

void AndroidGameRuntime::onActorRenderDispatcherRender5(
    void*       self,
    void*       ctx,
    void*       actor,
    void const* pos,
    void const* rot,
    bool        ignoreLighting
) {
    DetourDepthGuard depthGuard(mActiveDetours);

    if (!mStopping.load(std::memory_order_acquire) && isActorFilteredOut(actor)) {
        return;
    }

    auto orig = reinterpret_cast<ActorRenderDispatcherRender5Fn>(loadOrigPtr(mOrigActorRenderDispatcherRender5));
    if (orig) {
        orig(self, ctx, actor, pos, rot, ignoreLighting);
    }
}

void AndroidGameRuntime::onActorRenderDispatcherRender3(void* self, void* ctx, void* actor, bool ignoreLighting) {
    DetourDepthGuard depthGuard(mActiveDetours);

    if (!mStopping.load(std::memory_order_acquire) && isActorFilteredOut(actor)) {
        return;
    }

    auto orig = reinterpret_cast<ActorRenderDispatcherRender3Fn>(loadOrigPtr(mOrigActorRenderDispatcherRender3));
    if (orig) {
        orig(self, ctx, actor, ignoreLighting);
    }
}

} // namespace playback::platform::android
