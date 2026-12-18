#include "playback/platform/android/runtime/AndroidGameRuntime.h"

#include "playback/platform/android/mc/AddressNorm.h"
#include "playback/platform/android/mc/RuntimeInternal.h"
#include "playback/platform/android/runtime/EntityComponentProbe.h"

#include "playback/core/protocol/BedrockWireCodec.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/replay/ReplayTypes.h"
#include "playback/utils/Log.h"
#include "playback/visuals/ReplayHudVisibility.h"

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
#include <pl/memory/Hook.hpp>
#endif

#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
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

bool readActorMemory(uintptr_t address, size_t bytes, void* out) {
    address = mc::stripTag(address);
    return isSanePtr(reinterpret_cast<void const*>(address)) && readProcessMemory(address, bytes, out);
}

template <class T>
bool readComponent(uintptr_t actor, uint32_t id, T& value) {
    return probeEntityComponentBytes(readActorMemory, actor, id, sizeof(T), 0, &value, sizeof(T)).stage
        == ProbeStage::ok;
}

static_assert(fnv1a32("ActorTypeComponent") == kActorTypeComponentId);

// Android libc++ strings have a 22-byte inline payload. Never adopt the game's allocation.
struct ActorString {
    uint64_t  capacity;
    uint64_t  length;
    uintptr_t data;

    std::string copy() const {
        if (!(capacity & 1)) {
            auto const size = (capacity & 0xffu) >> 1;
            if (size > 22) return {};
            return {reinterpret_cast<char const*>(this) + 1, size};
        }
        auto const payload = mc::stripTag(data);
        if (!length || length > 32767 || length >= (capacity & ~uint64_t{1})
            || !isSanePtr(reinterpret_cast<void const*>(payload)))
            return {};
        std::string result(length, '\0');
        if (!readActorMemory(payload, length, result.data())) return {};
        return result;
    }
};
static_assert(sizeof(ActorString) == 24);

std::string actorTypeName(uintptr_t actor) {
    // Verified Android libc++ layout: Definition is 136 bytes.
    struct Definition {
        ActorString nameSpace, identifier, initEvent, fullName;
        uint64_t    hash;
        ActorString canonicalName;
        uintptr_t   lastMatch;
    } definition{};
    static_assert(sizeof(Definition) == 136);
    if (!readComponent(actor, fnv1a32("ActorDefinitionIdentifierComponent"), definition)) return {};
    auto name = definition.canonicalName.copy();
    if (name.find(':') != std::string::npos) return name;
    auto ns = definition.nameSpace.copy();
    auto id = definition.identifier.copy();
    if (!ns.empty() && !id.empty()) return ns + ':' + id;
    return name.empty() ? definition.fullName.copy() : name;
}

std::string actorNameTag(uintptr_t actor) {
    // Verified 72-byte SynchedData: libc++ DataItem vector, then two 142-bit masks.
    struct SynchedData {
        uintptr_t begin, end, capacity;
        uint64_t  masks[6];
    } data{};
    static_assert(sizeof(SynchedData) == 72);
    if (!readComponent(actor, fnv1a32("SynchedActorDataComponent"), data)) return {};
    constexpr uint16_t nameId = 4; // ActorDataIDs::Name
    auto const         begin  = mc::stripTag(data.begin);
    auto const         end    = mc::stripTag(data.end);
    auto const capacity = mc::stripTag(data.capacity);
    if (!isSanePtr(reinterpret_cast<void const*>(begin)) || !isSanePtr(reinterpret_cast<void const*>(end))
        || !isSanePtr(reinterpret_cast<void const*>(capacity)) || end < begin || end > capacity
        || end - begin < (nameId + 1) * sizeof(uintptr_t))
        return {};
    uintptr_t ptr{};
    if (!readActorMemory(begin + nameId * sizeof(ptr), sizeof(ptr), &ptr)) return {};
    ptr = mc::stripTag(ptr);
    if (!isSanePtr(reinterpret_cast<void const*>(ptr))) return {};
    // Verified StringItem: the libc++ string starts at +16.
    struct StringItem {
        uintptr_t   vtable;
        uint8_t     type;
        uint16_t    id;
        ActorString value;
    } item{};
    static_assert(offsetof(StringItem, value) == 16);
    if (!readActorMemory(ptr, sizeof(item), &item) || item.type != 4 || item.id != nameId) return {};
    return item.value.copy();
}

float actorYaw(uintptr_t actor, uint32_t component, float yaw) {
    // Both rotation components use the verified 8-byte Rotation layout.
    struct Rotation {
        float current, previous;
    } rotation{};
    static_assert(sizeof(Rotation) == 8);
    if (readComponent(actor, component, rotation) && std::isfinite(rotation.current)) return rotation.current;
    return yaw;
}

std::optional<bool> actorOnGround(uintptr_t actor) {
    // Empty EnTT tags have sparse membership but no dense payload. Once the type key matches,
    // the next 32-bit load is the sparse slot. Stop there so the probe never reads past the pool.
    constexpr auto id = fnv1a32("OnGroundFlagComponent");
    bool matched = false, slotRead = false;
    auto reader = [&](uintptr_t address, size_t bytes, void* out) {
        if (slotRead) {
            if (bytes != sizeof(uint64_t)) return false;
            *static_cast<uint64_t*>(out) = 0; // Supply a null dense table for this payload-free tag.
            return true;
        }
        if (!readActorMemory(address, bytes, out)) return false;
        if (bytes == sizeof(uint32_t) && address != actor + 0x18) {
            if (matched) slotRead = true;
            else matched = *static_cast<uint32_t*>(out) == id;
        }
        return true;
    };
    uint8_t    unused{};
    auto const result = probeEntityComponentBytes(reader, actor, id, 1, 0, &unused, 1);
    if (slotRead && result.stage == ProbeStage::denseNull) return true;
    if (result.stage == ProbeStage::typeNotRegistered || result.stage == ProbeStage::pageOutOfRange
        || result.stage == ProbeStage::pageNull || result.stage == ProbeStage::versionMismatch)
        return false;
    return std::nullopt;
}

struct ActorTransform {
    StateVectorData*   state{};
    ActorRotationData* rotation{};
    uintptr_t          vtable{};
    bool               alive{};
};

bool readTransform(void* actor, AndroidGameAnchors const& a, ActorTransform& transform) {
    if (!isSanePtr(actor) || a.actorRemovedOff < 0 || a.actorIsAliveSlot < 0 || a.actorStateVectorOff < 0
        || a.actorRotationOff < 0)
        return false;
    auto const addr = mc::stripTag(reinterpret_cast<uintptr_t>(actor));
    uint8_t    removed{};
    if (!readActorMemory(addr + a.actorRemovedOff, sizeof(removed), &removed) || removed) return false;
    uintptr_t alive{};
    if (!readActorMemory(addr, sizeof(transform.vtable), &transform.vtable)) return false;
    transform.vtable = mc::stripTag(transform.vtable);
    if (!isSanePtr(reinterpret_cast<void const*>(transform.vtable))
        || !readActorMemory(transform.vtable + a.actorIsAliveSlot * sizeof(uintptr_t), sizeof(alive), &alive)
        || !isSanePtr(reinterpret_cast<void const*>(mc::stripTag(alive))) || !isCodePtrInImage(alive, a))
        return false;
    transform.alive = reinterpret_cast<ActorBoolFn>(mc::stripTag(alive))(actor);
    return readActorMemory(addr + a.actorStateVectorOff, sizeof(transform.state), &transform.state)
        && readActorMemory(addr + a.actorRotationOff, sizeof(transform.rotation), &transform.rotation)
        && isSanePtr(transform.state) && isSanePtr(transform.rotation);
}

bool liveTransform(void* actor, AndroidGameAnchors const& a, ActorTransform& transform) {
    return readTransform(actor, a, transform) && transform.alive;
}

template <class Visit>
void visitLiveActors(void* ci, AndroidGameAnchors const& a, void* deleteFn, int32_t dimension, Visit visit) {
    if (!deleteFn || dimension < 0 || !isCodePtrInImage(a.levelGetRuntimeActorListVa, a)) return;
    auto* level = clientLevel(ci, a);
    if (!level) return;
    auto const vec = reinterpret_cast<LevelGetRuntimeActorListFn>(mc::stripTag(a.levelGetRuntimeActorListVa))(level);
    std::unique_ptr<void, DeleteVoidFn> storage(vec.begin, reinterpret_cast<DeleteVoidFn>(deleteFn));
    auto const begin = mc::stripTag(vec.begin);
    auto const end   = mc::stripTag(vec.end);
    if (!isSanePtr(vec.begin) || !isSanePtr(vec.end) || !isSanePtr(vec.cap) || end < begin
        || end > mc::stripTag(vec.cap) || (end - begin) % sizeof(void*) != 0)
        return;
    std::unordered_set<int64_t>  uniqueIds;
    std::unordered_set<uint64_t> runtimeIds;
    for (auto it = begin; it != end; it += sizeof(void*)) {
        void*          actor{};
        ActorTransform transform;
        if (!readActorMemory(it, sizeof(actor), &actor) || !readTransform(actor, a, transform)) continue;
        auto const addr = mc::stripTag(reinterpret_cast<uintptr_t>(actor));
        auto const dim  = probeDimensionTypeComponent(readActorMemory, addr);
        if (dim.stage != ProbeStage::ok || dim.value != static_cast<uint32_t>(dimension)) continue;
        game::ActorState snap;
        uint32_t         type{};
        if (!readComponent(addr, kActorUniqueIdComponentId, snap.uniqueId)
            || !readComponent(addr, kRuntimeIdComponentId, snap.runtimeId)
            || !readComponent(addr, kActorTypeComponentId, type) || !snap.uniqueId || snap.uniqueId == -1
            || !snap.runtimeId || snap.runtimeId == UINT64_MAX || uniqueIds.contains(snap.uniqueId)
            || runtimeIds.contains(snap.runtimeId))
            continue;
        StateVectorData   state;
        ActorRotationData rotation;
        if (!readActorMemory(mc::stripTag(transform.state), sizeof(state), &state)
            || !readActorMemory(mc::stripTag(transform.rotation), sizeof(rotation), &rotation)
            || !std::isfinite(state.pos.x) || !std::isfinite(state.pos.y) || !std::isfinite(state.pos.z)
            || !std::isfinite(rotation.yaw) || !std::isfinite(rotation.pitch))
            continue;
        auto const vt    = mc::stripTag(transform.vtable);
        snap.dimensionId = dimension;
        snap.isPlayer    = vt == mc::stripTag(a.vtableLocalPlayer) || vt == mc::stripTag(a.vtableRemotePlayer)
                     || vt == mc::stripTag(a.vtablePlayer);
        snap.headYaw = actorYaw(addr, fnv1a32("ActorHeadRotationComponent"), rotation.yaw);
        snap.bodyYaw = actorYaw(addr, fnv1a32("MobBodyRotationComponent"), rotation.yaw);
        auto const grounded = actorOnGround(addr);
        if (!grounded) continue;
        snap.typeId = actorTypeName(addr);
        if (snap.typeId.empty()) snap.typeId = snap.isPlayer ? "minecraft:player" : std::to_string(type);
        snap.displayName = actorNameTag(addr);
        snap.position    = {state.pos.x, state.pos.y, state.pos.z};
        snap.yaw         = rotation.yaw;
        snap.pitch       = rotation.pitch;
        snap.onGround    = *grounded;
        snap.alive       = transform.alive;
        uniqueIds.insert(snap.uniqueId);
        runtimeIds.insert(snap.runtimeId);
        visit(actor, std::move(snap));
    }
}

} // namespace

bool AndroidGameRuntime::hasActorEnumerationBinding() const noexcept {
    return !mStopping.load() && mDetourAnchors.hasActorEnumerationAnchors() && mDetourAnchors.ciGetLevelVa != 0;
}

std::vector<game::ActorState> AndroidGameRuntime::enumerateLiveActorsOnGameThread(int32_t dimension) const {
    std::vector<game::ActorState> out;
    if (!isOnGameThread() || !hasActorEnumerationBinding()) return out;
    visitLiveActors(mClientInstance.load(), mDetourAnchors, mcDeleteFn(), dimension, [&](void*, game::ActorState snap) {
        out.push_back(std::move(snap));
    });
    return out;
}

bool AndroidGameRuntime::applyEntityMoveSampleOnGameThread(core::format::EntityMoveSample const& sample) {
    auto const& a = mDetourAnchors;
    if (!isOnGameThread() || mStopping.load() || !core::protocol::isValidMoveSample(sample)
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
    bool const render5Ok = anchorsCopy.actorRenderDispatcherRender5Va == 0
                        || mEntityRender5Hooked.load(std::memory_order_acquire)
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
        playback::log::info(
            game::activeContext(),
            "AndroidGameRuntime: installed ActorRenderDispatcher entity visibility hooks"
        );
        return true;
    }

    playback::log::warn(
        game::activeContext(),
        "AndroidGameRuntime: entity render hooks incomplete (render6={}, render5={}, render3={}); rolling back",
        render6Ok,
        render5Ok,
        render3Ok
    );
    rollback();
    return false;
#else
    playback::log::warn(
        game::activeContext(),
        "AndroidGameRuntime: entity render hooks unavailable without preloader hook backend"
    );
    return false;
#endif
}

bool AndroidGameRuntime::isEntityRenderHooksInstalled() const noexcept {
    return !mStopping.load(std::memory_order_acquire) && mEntityRenderHooked.load(std::memory_order_acquire)
        && mEntityRender3Hooked.load(std::memory_order_acquire)
        && (mDetourAnchors.actorRenderDispatcherRender5Va == 0
            || mEntityRender5Hooked.load(std::memory_order_acquire))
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
    if (isCodePtrInImage(a.actorGetSpatialNetworkDataVa, a)) {
        void* const data =
            reinterpret_cast<ActorGetSpatialNetworkDataFn>(mc::stripTag(a.actorGetSpatialNetworkDataVa))(actor);
        return isSanePtr(data) ? data : nullptr;
    }
    if (a.actorSpatialNetworkDataOff >= 0) {
        void*           data = nullptr;
        uintptr_t const addr = mc::stripTag(reinterpret_cast<uintptr_t>(actor))
                             + static_cast<uintptr_t>(a.actorSpatialNetworkDataOff);
        if (!readProcessMemory(addr, sizeof(data), &data)) {
            return nullptr;
        }
        return isSanePtr(data) ? data : nullptr;
    }
    return nullptr;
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
