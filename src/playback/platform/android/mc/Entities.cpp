#include "playback/platform/android/runtime/AndroidGameRuntime.h"

#include "playback/platform/android/mc/AddressNorm.h"
#include "playback/platform/android/mc/EntityDeltaState.h"
#include "playback/platform/android/mc/RuntimeInternal.h"
#include "playback/platform/android/runtime/AndroidNativePacketRemap.h"
#include "playback/platform/android/runtime/EntityComponentProbe.h"

#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/replay/ReplayTypes.h"
#include "playback/ports/PlatformHost.h"
#include "playback/visuals/ReplayHudVisibility.h"

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
#include <pl/memory/Hook.hpp>
#endif

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <unordered_set>
#include <utility>
#include <vector>

namespace playback::platform::android {

using namespace detail;

namespace {

void* clientLevel(void* ci, AndroidGameAnchors const& a) {
    if (!isSanePtr(ci) || !isCodePtrInImage(a.ciGetLevelVa, a)) return nullptr;
    auto* level = reinterpret_cast<CiPtrFn>(mc::stripTag(a.ciGetLevelVa))(ci);
    return isSanePtr(level) ? level : nullptr;
}

template <class T>
bool readComponent(uintptr_t actor, uint32_t id, T& value) {
    return probeEntityComponentBytes(readProcessMemory, actor, id, sizeof(T), 0, &value, sizeof(T)).stage
        == ProbeStage::ok;
}

struct ActorTransform {
    StateVectorData*   state{};
    ActorRotationData* rotation{};
};

bool liveTransform(void* actor, AndroidGameAnchors const& a, ActorTransform& transform) {
    if (!isSanePtr(actor) || a.actorRemovedOff < 0 || a.actorIsAliveSlot < 0 || a.actorStateVectorOff < 0
        || a.actorRotationOff < 0)
        return false;
    auto const addr = mc::stripTag(reinterpret_cast<uintptr_t>(actor));
    uint8_t    removed{};
    if (!readProcessMemory(addr + a.actorRemovedOff, sizeof(removed), &removed) || removed) return false;
    auto const alive = resolveInstanceVtableFn(actor, a.actorIsAliveSlot, 0, a);
    if (!alive || !reinterpret_cast<ActorBoolFn>(alive)(actor)) return false;
    transform.state    = readField<StateVectorData*>(actor, a.actorStateVectorOff);
    transform.rotation = readField<ActorRotationData*>(actor, a.actorRotationOff);
    return isSanePtr(transform.state) && isSanePtr(transform.rotation);
}

template <class Visit>
void visitLiveActors(void* ci, AndroidGameAnchors const& a, void* deleteFn, int32_t dimension, Visit visit) {
    if (!deleteFn || dimension < 0 || !isCodePtrInImage(a.levelGetRuntimeActorListVa, a)) return;
    auto* level = clientLevel(ci, a);
    if (!level) return;
    auto const vec = reinterpret_cast<LevelGetRuntimeActorListFn>(mc::stripTag(a.levelGetRuntimeActorListVa))(level);
    std::unique_ptr<void, DeleteVoidFn> storage(vec.begin, reinterpret_cast<DeleteVoidFn>(deleteFn));
    if (!isSanePtr(vec.begin) || vec.end < vec.begin || vec.end > vec.cap) return;
    std::unordered_set<int64_t>  uniqueIds;
    std::unordered_set<uint64_t> runtimeIds;
    for (auto it = vec.begin; it != vec.end; ++it) {
        auto*          actor = *it;
        ActorTransform transform;
        if (!liveTransform(actor, a, transform)) continue;
        auto const addr = mc::stripTag(reinterpret_cast<uintptr_t>(actor));
        auto const dim  = probeDimensionTypeComponent(readProcessMemory, addr);
        if (dim.stage != ProbeStage::ok || dim.value != static_cast<uint32_t>(dimension)) continue;
        game::LiveActorSnapshot snap;
        uint32_t                type{};
        if (!readComponent(addr, kActorUniqueIdComponentId, snap.uniqueId)
            || !readComponent(addr, kRuntimeIdComponentId, snap.runtimeId)
            || !readComponent(addr, kActorTypeComponentId, type) || !snap.uniqueId || snap.uniqueId == -1
            || !snap.runtimeId || snap.runtimeId == UINT64_MAX || uniqueIds.contains(snap.uniqueId)
            || runtimeIds.contains(snap.runtimeId))
            continue;
        StateVectorData   state;
        ActorRotationData rotation;
        if (!readProcessMemory(mc::stripTag(reinterpret_cast<uintptr_t>(transform.state)), sizeof(state), &state)
            || !readProcessMemory(
                mc::stripTag(reinterpret_cast<uintptr_t>(transform.rotation)),
                sizeof(rotation),
                &rotation
            )
            || !std::isfinite(state.pos.x) || !std::isfinite(state.pos.y) || !std::isfinite(state.pos.z)
            || !std::isfinite(rotation.yaw) || !std::isfinite(rotation.pitch))
            continue;
        uniqueIds.insert(snap.uniqueId);
        runtimeIds.insert(snap.runtimeId);
        auto const vt    = mc::stripTag(readField<uintptr_t>(actor, 0));
        snap.dimensionId = dimension;
        snap.isPlayer    = vt == mc::stripTag(a.vtableLocalPlayer) || vt == mc::stripTag(a.vtableRemotePlayer)
                     || vt == mc::stripTag(a.vtablePlayer);
        snap.typeId   = snap.isPlayer ? "minecraft:player" : std::to_string(type);
        snap.position = {state.pos.x, state.pos.y, state.pos.z};
        snap.yaw = snap.headYaw = rotation.yaw;
        snap.pitch              = rotation.pitch;
        visit(actor, std::move(snap));
    }
}

} // namespace

bool AndroidGameRuntime::hasActorEnumerationBinding() const noexcept {
    return !mStopping.load() && mDetourAnchors.hasActorEnumerationAnchors() && mDetourAnchors.ciGetLevelVa != 0;
}

std::vector<game::LiveActorSnapshot> AndroidGameRuntime::enumerateLiveActorsOnGameThread(int32_t dimension) const {
    std::vector<game::LiveActorSnapshot> out;
    if (!isOnGameThread() || !hasActorEnumerationBinding()) return out;
    visitLiveActors(
        mClientInstance.load(),
        mDetourAnchors,
        mcDeleteFn(),
        dimension,
        [&](void*, game::LiveActorSnapshot snap) { out.push_back(std::move(snap)); }
    );
    return out;
}

std::vector<game::SerializedPacketData>
AndroidGameRuntime::captureLiveActorSpawnPackets(int32_t dimension, game::LocalPlayerRemapData const& remap) const {
    std::vector<game::SerializedPacketData> out;
    if (!isOnGameThread() || !hasActorEnumerationBinding() || !isPacketCodecReady()) return out;
    auto const&                 a        = mDetourAnchors;
    auto*                       deleteFn = mcDeleteFn();
    ports::LocalPlayerRemapSpec spec;
    spec.sourceUniqueId  = remap.sourceUniqueId;
    spec.sourceRuntimeId = remap.sourceRuntimeId;
    spec.targetUniqueId  = remap.targetUniqueId;
    spec.targetRuntimeId = remap.targetRuntimeId;
    if (remap.sourceUuid) spec.sourceUuid = std::to_array(remap.sourceUuid->bytes);
    spec.targetUuid = std::to_array(remap.targetUuid.bytes);
    visitLiveActors(
        mClientInstance.load(),
        a,
        deleteFn,
        dimension,
        [&](void* actor, game::LiveActorSnapshot const& snap) {
            auto const create = resolveInstanceVtableFn(actor, a.actorTryCreateAddActorPacketSlot, 0, a);
            if (!create) return;
            auto const owned = reinterpret_cast<ActorTryCreateAddActorPacketFn>(create)(actor);
            auto*      pkt   = owned.ptr;
            if (!isSanePtr(pkt)) return;
            // Owned packets may carry a proxy vtable. Its deleting destructor still owns the allocation.
            auto const destroy = [](void* packet) noexcept {
                auto const* vt = readField<uintptr_t const*>(packet, 0);
                reinterpret_cast<DeleteVoidFn>(mc::stripTag(vt[1]))(packet);
            };
            std::unique_ptr<void, decltype(destroy)> guard(pkt, destroy);
            int const                                id = getPacketId(pkt, a);
            if (id <= 0 || id > UINT16_MAX) return;
            auto const packetId = static_cast<uint16_t>(id);
            auto const status   = remapNativePacketInPlaceStatus(
                packetId,
                static_cast<uint8_t*>(pkt),
                a.packets,
                spec,
                reinterpret_cast<McFreeFn>(deleteFn)
            );
            using Status = ports::LocalPlayerRemapStatus;
            if (status == Status::Failed || status == Status::Unsupported) return;
            if ((spec.sourceUniqueId == snap.uniqueId || spec.sourceRuntimeId == snap.runtimeId)
                && status != Status::Remapped)
                return;
            auto payload = writeNativePacket(pkt);
            if (!payload.empty()) out.push_back({packetId, std::move(payload), getPacketSerializationMode(pkt, a)});
        }
    );
    return out;
}

bool AndroidGameRuntime::applyEntityMoveSampleOnGameThread(game::EntityMoveSampleData const& sample) {
    auto const& a = mDetourAnchors;
    if (!isOnGameThread() || mStopping.load() || !mc::isValidMoveSample(sample)
        || !isCodePtrInImage(a.levelFetchEntityVa, a))
        return false;
    auto* level = clientLevel(mClientInstance.load(), a);
    if (!level) return false;
    using Fetch = void* (*)(void*, int64_t, bool);
    auto* actor = reinterpret_cast<Fetch>(mc::stripTag(a.levelFetchEntityVa))(level, sample.actorUniqueId, false);
    ActorTransform t;
    if (!liveTransform(actor, a, t)) return false;
    Vec3Data const pos{sample.x, sample.y, sample.z};
    Vec2Data const rot{sample.pitch, sample.yaw};
    auto const     previous = t.state->pos;
    auto const     oldRot   = *t.rotation;
    if (isCodePtrInImage(a.actorSetPosVa, a))
        reinterpret_cast<ActorSetPosFn>(mc::stripTag(a.actorSetPosVa))(actor, &pos);
    if (isCodePtrInImage(a.actorSetRotVa, a))
        reinterpret_cast<ActorSetRotFn>(mc::stripTag(a.actorSetRotVa))(actor, &rot);
    *t.state    = {pos, previous, {}};
    *t.rotation = {sample.pitch, sample.yaw, oldRot.pitch, oldRot.yaw};
    return true;
}

bool AndroidGameRuntime::resetEntityInterpolationOnGameThread(uint64_t runtimeId) {
    auto const& a = mDetourAnchors;
    if (!isOnGameThread() || mStopping.load() || !runtimeId || runtimeId == UINT64_MAX
        || !isCodePtrInImage(a.levelGetRuntimeEntityVa, a))
        return false;
    auto* level = clientLevel(mClientInstance.load(), a);
    if (!level) return false;
    using GetRuntime = void* (*)(void*, uint64_t, bool);
    auto* actor      = reinterpret_cast<GetRuntime>(mc::stripTag(a.levelGetRuntimeEntityVa))(level, runtimeId, false);
    ActorTransform t;
    if (!liveTransform(actor, a, t)) return false;
    // Capture the address of the final checked read, never pass a copy to stop().
    uint8_t component[40]{};
    void*   interpolator{};
    auto    reader = [&](uintptr_t address, size_t bytes, void* out) {
        if (!readProcessMemory(address, bytes, out)) return false;
        if (out == component) interpolator = reinterpret_cast<void*>(address);
        return true;
    };
    auto const probe = probeEntityComponentBytes(
        reader,
        mc::stripTag(reinterpret_cast<uintptr_t>(actor)),
        0x02BC1330u,
        sizeof(component),
        0,
        component,
        sizeof(component)
    );
    if (probe.stage == ProbeStage::ok && isSanePtr(interpolator)) {
        constexpr int32_t activeOffset = 36;
        if (isCodePtrInImage(a.movementInterpolatorStopVa, a))
            reinterpret_cast<MovementInterpolatorStopFn>(mc::stripTag(a.movementInterpolatorStopVa))(interpolator);
        else if (component[activeOffset] == 1) writeField<uint8_t>(interpolator, activeOffset, 0);
        else if (component[activeOffset] != 0) return false;
    } else if (probe.stage != ProbeStage::typeNotRegistered && probe.stage != ProbeStage::versionMismatch
               && probe.stage != ProbeStage::pageOutOfRange && probe.stage != ProbeStage::pageNull)
        return false;
    t.state->posPrev      = t.state->pos;
    t.state->posDelta     = {};
    t.rotation->prevPitch = t.rotation->pitch;
    t.rotation->prevYaw   = t.rotation->yaw;
    return true;
}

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
    std::vector<state::ViewportEntityView> out;
    out.push_back(std::move(localPlayer));
    if (!isOnGameThread() || !hasActorEnumerationBinding()) return out;
    auto const local = readLocalIdentity();
    for (auto const& actor : enumerateLiveActorsOnGameThread(readLocalDimensionId())) {
        if (local.uniqueId == actor.uniqueId || local.runtimeId == actor.runtimeId) continue;
        state::ViewportEntityView view{};
        view.choice    = core::replay::makeEntityChoice(actor.uniqueId);
        view.label     = actor.displayName.empty() ? actor.typeId : actor.displayName;
        view.x         = actor.position.x;
        view.y         = actor.position.y;
        view.z         = actor.position.z;
        view.height    = 1.8f;
        view.distance  = std::hypot(view.x - pose.x, view.y - pose.y, view.z - pose.z);
        view.player    = actor.isPlayer;
        view.mob       = !actor.isPlayer;
        using Category = core::replay::EntityFilterCategory;
        view.filter    = static_cast<uint8_t>(actor.isPlayer ? Category::Players : Category::Other);
        out.push_back(std::move(view));
    }
    return out;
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
