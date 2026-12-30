#include "playback/platform/android/mc/ActorCapture.h"

#include "playback/platform/android/mc/AddressNorm.h"
#include "playback/platform/android/mc/RuntimeInternal.h"
#include "playback/platform/android/mc/anchors/Arm64Decode.h"
#include "playback/platform/android/runtime/EntityComponentProbe.h"

#include "playback/core/protocol/BedrockWireCodec.h"
#include "playback/core/protocol/PlayerNametagCodec.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/replay/ActorPoseWritePlan.h"
#include "playback/core/replay/ReplayActorAnimPolicy.h"
#include "playback/core/replay/ReplayCameraController.h"
#include "playback/core/replay/ReplayScreenEffectPolicy.h"
#include "playback/core/replay/ReplayTypes.h"
#include "playback/core/replay/SwingPinCache.h"
#include "playback/exporting/ExportActivity.h"
#include "playback/utils/Log.h"
#include "playback/visuals/ReplayHudVisibility.h"

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
#include <pl/memory/Hook.hpp>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>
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

template <class T>
std::optional<T> readComponent(uintptr_t actor, uint32_t id) {
    T value{};
    if (!readComponent(actor, id, value)) return std::nullopt;
    return value;
}

static_assert(fnv1a32("ActorTypeComponent") == kActorTypeComponentId);

constexpr uint32_t kRenderPositionComponentId       = 0xE53C7221u;
constexpr uint32_t kRenderRotationComponentId       = 0xD15944E2u;
constexpr uint32_t kActorHeadRotationComponentId    = 0xBABE7211u;
constexpr uint32_t kMobBodyRotationComponentId      = 0xD7F64BBAu;
constexpr uint32_t kMovementInterpolatorComponentId = 0x02BC1330u;
constexpr uint32_t kActorEquipmentComponentId       = 0xB06141A9u;
constexpr uint32_t kMobWalkAnimationComponentId     = 0xDA4B8EFDu;
constexpr uint32_t kWalkDistComponentId             = 0xCF59BFCFu;
constexpr uint32_t kPassengerComponentId            = 0x98E40C0Eu;
constexpr uint32_t kPlayerIsSleepingFlagComponentId = 0xB13F037Au;
constexpr uint32_t kOffsetsComponentId              = 0xDE21C316u;
constexpr uint32_t kAabbShapeComponentId            = 0xBAC1B3CFu;
constexpr size_t   kOffsetsComponentStride          = 0x44u;
constexpr size_t   kOffsetsHeightOffsetOff          = 0x00u;
constexpr size_t   kPlayerIsSleepingSlotOff         = 0x150u;
constexpr size_t   kPlayerSetSleepingSlotOff        = 0x158u;
constexpr float    kSleepingHeightOffset            = 0.2f;
constexpr float    kDefaultStandingHeightOffset     = 1.62001f;

static_assert(fnv1a32("ActorEquipmentComponent") == kActorEquipmentComponentId);
static_assert(fnv1a32("MobWalkAnimationComponent") == kMobWalkAnimationComponentId);
static_assert(fnv1a32("WalkDistComponent") == kWalkDistComponentId);
static_assert(fnv1a32("PassengerComponent") == kPassengerComponentId);
static_assert(fnv1a32("PlayerIsSleepingFlagComponent") == kPlayerIsSleepingFlagComponentId);
static_assert(fnv1a32("OffsetsComponent") == kOffsetsComponentId);
static_assert(fnv1a32("AABBShapeComponent") == kAabbShapeComponentId);

struct AabbShapeData {
    Vec3Data min;
    Vec3Data max;
    float    width;
    float    height;
};
static_assert(sizeof(AabbShapeData) == 0x20 && offsetof(AabbShapeData, width) == 0x18
              && offsetof(AabbShapeData, height) == 0x1C);

struct PlayerSleepVtableFns {
    uintptr_t isSleepingVa{};
    uintptr_t setSleepingVa{};
    bool      valid{};
};

std::optional<anchors_detail::MovzImm> decMovkW16(uint32_t w) noexcept {
    if ((w & 0xFFE00000u) != 0x72A00000u) return std::nullopt;
    return anchors_detail::MovzImm{
        static_cast<uint8_t>(w & 0x1Fu),
        static_cast<uint16_t>((w >> 5) & 0xFFFFu),
    };
}

size_t readSleepFnInsns(uintptr_t fnVa, AndroidGameAnchors const& a, uint32_t* out, size_t maxCount) {
    uintptr_t const clean = mc::stripTag(fnVa);
    if (!isCodePtrInImage(clean, a) || (clean % alignof(uint32_t)) != 0) return 0;
    size_t avail = maxCount;
    if (a.textStart != 0 && a.textEnd > a.textStart) {
        uintptr_t const end = mc::stripTag(a.textEnd);
        if (clean >= end) return 0;
        avail = std::min(avail, static_cast<size_t>((end - clean) / sizeof(uint32_t)));
    }
    return avail && readProcessMemory(clean, avail * sizeof(uint32_t), out) ? avail : 0;
}

bool sleepFnLoadsU32(uintptr_t fnVa, uint32_t target, std::optional<uint8_t> reqReg, AndroidGameAnchors const& a) {
    uint32_t insns[24]{};
    size_t const n = readSleepFnInsns(fnVa, a, insns, std::size(insns));
    auto const lo  = static_cast<uint16_t>(target & 0xFFFFu);
    auto const hi  = static_cast<uint16_t>((target >> 16) & 0xFFFFu);
    for (size_t i = 0; i < n; ++i) {
        auto const mz = anchors_detail::decMovzW(insns[i]);
        if (!mz || mz->imm16 != lo || (reqReg && mz->rd != *reqReg)) continue;
        size_t const limit = std::min(n, i + 5u);
        for (size_t j = i + 1u; j < limit; ++j) {
            auto const mk = decMovkW16(insns[j]);
            if (mk && mk->rd == mz->rd && mk->imm16 == hi) return true;
        }
    }
    return false;
}

PlayerSleepVtableFns resolvePlayerSleepFns(uintptr_t vt, AndroidGameAnchors const& a) {
    static std::mutex                                    cacheMutex;
    static std::unordered_map<uintptr_t, PlayerSleepVtableFns> cache;
    {
        std::lock_guard lock(cacheMutex);
        if (auto it = cache.find(vt); it != cache.end()) return it->second;
    }

    PlayerSleepVtableFns fns{};
    uintptr_t isFn{};
    uintptr_t setFn{};
    if (readActorMemory(vt + kPlayerIsSleepingSlotOff, sizeof(isFn), &isFn)
        && readActorMemory(vt + kPlayerSetSleepingSlotOff, sizeof(setFn), &setFn)
        && sleepFnLoadsU32(isFn, kPlayerIsSleepingFlagComponentId, std::nullopt, a)
        && sleepFnLoadsU32(setFn, kPlayerIsSleepingFlagComponentId, uint8_t{1}, a)) {
        fns.isSleepingVa  = mc::stripTag(isFn);
        fns.setSleepingVa = mc::stripTag(setFn);
        fns.valid         = true;
    }
    std::lock_guard lock(cacheMutex);
    cache.emplace(vt, fns);
    return fns;
}

struct SleepHeightKey {
    uint64_t  sessionId{};
    uintptr_t actorAddr{};
    uint32_t  entityId{};
    bool operator==(SleepHeightKey const&) const = default;
};

struct SleepHeightKeyHash {
    size_t operator()(SleepHeightKey const& k) const noexcept {
        return std::hash<uint64_t>{}(k.sessionId)
             ^ (std::hash<uintptr_t>{}(k.actorAddr) * 0x9E3779B97F4A7C15ULL)
             ^ (std::hash<uint32_t>{}(k.entityId) << 1);
    }
};

std::mutex                                                      gSleepHeightMutex;
uint64_t                                                        gSleepHeightSession{};
std::unordered_map<SleepHeightKey, float, SleepHeightKeyHash>   gSavedStandingHeightOffsets;
std::chrono::steady_clock::time_point                           gLastSleepStateLog{};
std::chrono::steady_clock::time_point                           gLastSleepSetFnWarn{};

bool validMotion(Vec3Data v);

bool shiftActorAabbY(uintptr_t actorAddr, float deltaY) {
    if (!std::isfinite(deltaY) || std::abs(deltaY) <= 0.001f) return false;
    AabbShapeData  aabb{};
    AabbShapeData* aabbPtr{};
    auto           reader = [&](uintptr_t address, size_t bytes, void* out) {
        if (!readActorMemory(address, bytes, out)) return false;
        if (out == &aabb) aabbPtr = reinterpret_cast<AabbShapeData*>(address);
        return true;
    };
    auto const probe = probeEntityComponentBytes(
        reader, actorAddr, kAabbShapeComponentId, sizeof(AabbShapeData), 0, &aabb, sizeof(aabb)
    );
    if (probe.stage != ProbeStage::ok || !isSanePtr(aabbPtr)
        || mc::stripTag(aabbPtr) % alignof(float) != 0)
        return false;
    if (!validMotion(aabb.min) || !validMotion(aabb.max)
        || !std::isfinite(aabb.width) || !std::isfinite(aabb.height)
        || aabb.width <= 0.0f || aabb.width > 4.0f || aabb.height <= 0.0f || aabb.height > 4.0f)
        return false;
    if (std::abs((aabb.max.x - aabb.min.x) - aabb.width) > 0.02f
        || std::abs((aabb.max.y - aabb.min.y) - aabb.height) > 0.02f
        || std::abs((aabb.max.z - aabb.min.z) - aabb.width) > 0.02f)
        return false;
    aabbPtr->min.y += deltaY;
    aabbPtr->max.y += deltaY;
    return true;
}

struct MobWalkAnimationData {
    float pad0;           // +0x00
    float walkAnimSpeedO; // +0x04
    float walkAnimSpeed;  // +0x08
    float walkAnimPos;    // +0x0c
    float rawStepSpeed;   // +0x10
};
struct WalkDistData {
    float current;  // +0x00
    float previous; // +0x04
};
static_assert(sizeof(MobWalkAnimationData) == 0x14 && offsetof(MobWalkAnimationData, walkAnimSpeedO) == 0x04
              && offsetof(MobWalkAnimationData, walkAnimSpeed) == 0x08
              && offsetof(MobWalkAnimationData, walkAnimPos) == 0x0c);
static_assert(sizeof(WalkDistData) == 0x08 && offsetof(WalkDistData, current) == 0x00
              && offsetof(WalkDistData, previous) == 0x04);

struct HeadBodyRotData {
    float cur, prev;
};
struct MovementInterpolatorData {
    Vec3Data pos;
    Vec2Data rot;
    float    headYaw;
    int32_t  posSteps, rotSteps, headYawSteps;
    uint8_t  isActive, pad[3];
};
static_assert(sizeof(Vec3Data) == 12 && sizeof(Vec2Data) == 8 && sizeof(HeadBodyRotData) == 8);
static_assert(sizeof(MovementInterpolatorData) == 40 && offsetof(MovementInterpolatorData, isActive) == 36);

bool validMotion(Vec3Data v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }
bool validMotion(Vec2Data v) { return std::isfinite(v.x) && std::isfinite(v.y); }
bool validMotion(HeadBodyRotData v) { return std::isfinite(v.cur) && std::isfinite(v.prev); }
bool validMotion(MobWalkAnimationData const& v) {
    return std::isfinite(v.walkAnimSpeedO) && std::isfinite(v.walkAnimSpeed) && std::isfinite(v.walkAnimPos);
}
bool validMotion(WalkDistData const& v) { return std::isfinite(v.current) && std::isfinite(v.previous); }
bool validMotion(MovementInterpolatorData const& v) {
    return validMotion(v.pos) && validMotion(v.rot) && std::isfinite(v.headYaw) && v.isActive <= 1;
}
bool validMotion(AabbShapeData const& v) {
    return validMotion(v.min) && validMotion(v.max)
        && std::isfinite(v.width) && std::isfinite(v.height)
        && v.width >= 0.0f && v.height >= 0.0f;
}

template <class T>
T* probeEntityComponentAddress(uintptr_t actor, uint32_t id, T& saved, bool& valid) {
    T* component{};
    auto reader = [&](uintptr_t address, size_t bytes, void* out) {
        if (!readActorMemory(address, bytes, out)) return false;
        // Keep the original heap tag for in-place writes.
        if (out == &saved) component = reinterpret_cast<T*>(address);
        return true;
    };
    auto const result = probeEntityComponentBytes(reader, actor, id, sizeof(T), 0, &saved, sizeof(T));
    if (result.stage == ProbeStage::ok && isSanePtr(component) && mc::stripTag(component) % alignof(T) == 0
        && validMotion(saved)) return component;
    if (result.stage != ProbeStage::typeNotRegistered && result.stage != ProbeStage::versionMismatch
        && result.stage != ProbeStage::pageOutOfRange && result.stage != ProbeStage::pageNull) valid = false;
    return nullptr;
}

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
    HeadBodyRotData rotation{};
    if (readComponent(actor, component, rotation) && std::isfinite(rotation.cur)) return rotation.cur;
    return yaw;
}

std::optional<bool> hasActorTag(uintptr_t actor, uint32_t id) {
    // Empty EnTT tags have sparse membership but no dense payload. Once the type key matches,
    // the next 32-bit load is the sparse slot. Stop there so the probe never reads past the pool.
    bool entityIdRead = false, matched = false, slotRead = false;
    auto reader = [&](uintptr_t address, size_t bytes, void* out) {
        if (slotRead) {
            if (bytes != sizeof(uint64_t)) return false;
            *static_cast<uint64_t*>(out) = 0; // Supply a null dense table for this payload-free tag.
            return true;
        }
        if (!readActorMemory(address, bytes, out)) return false;
        if (bytes == sizeof(uint32_t)) {
            // The probe reads the entity ID before the first type key.
            if (!entityIdRead) entityIdRead = true;
            else if (matched) slotRead = true;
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

std::optional<bool> actorOnGround(uintptr_t actor) {
    return hasActorTag(actor, fnv1a32("OnGroundFlagComponent"));
}

struct EntityContext;

// The embedded context immediately follows the Actor vptr (see EntityComponentProbe.h).
EntityContext* actorContext(void* actor) {
    return isSanePtr(actor) ? reinterpret_cast<EntityContext*>(static_cast<std::byte*>(actor) + sizeof(void*)) : nullptr;
}

void setOnGroundFlag(EntityContext* context, bool grounded) {
    auto const& a = AndroidGameRuntime::instance().anchors();
    if (!isSanePtr(context) || !a.onGroundSetFlagVa || !isCodePtrInImage(a.onGroundSetFlagVa, a)) return;
    using Set = void (*)(EntityContext*, bool);
    reinterpret_cast<Set>(mc::stripTag(a.onGroundSetFlagVa))(context, grounded);
}

// A failed sparse read is not evidence of absence. Recheck the actual pool returned by assure.
bool vacantSlot(void* storage, uint32_t id, AndroidGameAnchors const& a) {
    struct Header { uintptr_t table, begin, end; } header{};
    if (!isSanePtr(storage) || mc::stripTag(storage) % alignof(Header) || !a.imageSize
        || !readActorMemory(mc::stripTag(storage), sizeof(header), &header) || !isValidVtable(header.table, a)) return false;
    auto const begin = mc::stripTag(header.begin), end = mc::stripTag(header.end);
    if (!begin && !end) return true;
    if (!isSaneAddr(begin) || end < begin || begin % alignof(uintptr_t) || end % alignof(uintptr_t)) return false;
    auto const pageIndex = (id >> 11) & 0x7fu;
    if (pageIndex >= (end - begin) / sizeof(uintptr_t)) return true;
    uintptr_t page{};
    if (!readActorMemory(begin + pageIndex * sizeof(page), sizeof(page), &page)) return false;
    if (!page) return true;
    uint32_t slot{};
    return !(page % alignof(uint32_t)) && readActorMemory(mc::stripTag(page) + (id & 0x7ffu) * sizeof(slot), sizeof(slot), &slot)
        && slot == UINT32_MAX;
}

void syncFallFlyTicks(void* actor, AndroidGameAnchors const& a, bool snap) {
    if (!isCodePtrInImage(a.entityGetStatusFlagVa, a) || !isCodePtrInImage(a.fallFlyTicksAssureVa, a)
        || !isCodePtrInImage(a.fallFlyTicksEmplaceRawVa, a)) return;
    auto* context = actorContext(actor);
    if (!context) return;
    constexpr int glidingFlag = static_cast<int>(core::protocol::kActorFlagGliding);
    using GetFlag = bool (*)(EntityContext const*, int);
    bool const gliding = reinterpret_cast<GetFlag>(mc::stripTag(a.entityGetStatusFlagVa))(context, glidingFlag);
    constexpr auto hash = fnv1a32("FallFlyTicksComponent");
    uint32_t ticks{};
    uint32_t* dst{};
    auto reader = [&](uintptr_t address, size_t size, void* out) {
        if (!readActorMemory(address, size, out)) return false;
        if (out == &ticks) dst = reinterpret_cast<uint32_t*>(address);
        return true;
    };
    auto probe = [&] {
        return probeEntityComponentBytes(reader, mc::stripTag(actor), hash, sizeof(ticks), 0, &ticks, sizeof(ticks));
    };
    auto const before = probe();
    if (before.stage != ProbeStage::ok) {
        if (!gliding || (before.stage != ProbeStage::typeNotRegistered && before.stage != ProbeStage::pageNull
            && before.stage != ProbeStage::pageOutOfRange && before.stage != ProbeStage::versionMismatch)) return;
        uint64_t runtimeId{};
        auto const live = probeEntityComponentBytes(readActorMemory, mc::stripTag(actor), kRuntimeIdComponentId,
                                                     sizeof(runtimeId), 0, &runtimeId, sizeof(runtimeId));
        if (live.stage != ProbeStage::ok || live.registry != before.registry || live.entityId != before.entityId
            || !isSaneAddr(live.registry) || !runtimeId || runtimeId == UINT64_MAX) return;
        using Assure = void* (*)(void*, uint32_t);
        using Emplace = void* (*)(void*, uint32_t*, uint32_t);
        auto* storage = reinterpret_cast<Assure>(mc::stripTag(a.fallFlyTicksAssureVa))(
            reinterpret_cast<void*>(live.registry), hash);
        if (!vacantSlot(storage, live.entityId, a)) return;
        auto id = live.entityId;
        reinterpret_cast<Emplace>(mc::stripTag(a.fallFlyTicksEmplaceRawVa))(storage, &id, 0);
        auto const after = probe();
        if (after.stage != ProbeStage::ok || after.registry != live.registry || after.entityId != live.entityId) return;
    }
    if (!isSanePtr(dst) || mc::stripTag(dst) % alignof(uint32_t) || ticks >= std::numeric_limits<int>::max()) return;
    *dst = static_cast<uint32_t>(core::replay::stepFallFlyTicks(static_cast<int>(ticks), gliding, snap));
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
    auto const stateAt = addr + a.actorStateVectorOff;
    auto const rotAt   = addr + a.actorRotationOff;
    if (stateAt + sizeof(void*) == rotAt || rotAt + sizeof(void*) == stateAt) {
        void* fields[2]{};
        if (!readActorMemory(std::min(stateAt, rotAt), sizeof(fields), fields)) return false;
        bool const stateFirst = stateAt < rotAt;
        transform.state       = static_cast<StateVectorData*>(fields[stateFirst ? 0 : 1]);
        transform.rotation    = static_cast<ActorRotationData*>(fields[stateFirst ? 1 : 0]);
    } else if (!readActorMemory(stateAt, sizeof(transform.state), &transform.state)
               || !readActorMemory(rotAt, sizeof(transform.rotation), &transform.rotation)) {
        return false;
    }
    return isSanePtr(transform.state) && isSanePtr(transform.rotation);
}

bool dimensionTransform(void* actor, AndroidGameAnchors const& a, int32_t localDimension, ActorTransform& transform) {
    if (localDimension < 0 || !readTransform(actor, a, transform)) return false;
    auto const dim = probeDimensionTypeComponent(readActorMemory, mc::stripTag(actor));
    return dim.stage == ProbeStage::ok && dim.value == static_cast<uint32_t>(localDimension);
}

bool liveTransform(void* actor, AndroidGameAnchors const& a, int32_t localDimension, ActorTransform& transform) {
    return dimensionTransform(actor, a, localDimension, transform) && transform.alive;
}

template <class T>
struct SavedComponent {
    T* address{};
    T  value{};

    void restore() const {
        if (address) *address = value;
    }
};

Vec3Data nativePosition(core::replay::EntityRenderPosition pos) { return {pos.x, pos.y, pos.z}; }

struct PinnedSwingValues {
    bool    hasSwinging{};
    uint8_t swinging{};
    bool    hasSwingingHand{};
    uint8_t swingingHand{};
    bool    hasSwingTime{};
    int32_t swingTime{};
    bool    hasAttackAnim{};
    float   attackAnim{};
    bool    hasOAttackAnim{};
    float   oAttackAnim{};
};

struct ActorMotion {
    SavedComponent<StateVectorData>          state;
    SavedComponent<Vec3Data>                 renderPosition;
    SavedComponent<ActorRotationData>        rotation;
    SavedComponent<Vec2Data>                 renderRotation;
    SavedComponent<HeadBodyRotData>          head, body;
    SavedComponent<MovementInterpolatorData> movement;
    SavedComponent<MobWalkAnimationData>     walkAnim;
    SavedComponent<AabbShapeData>            aabb;
    float                                    heightOffset{};
    SavedComponent<uint8_t>                  swinging;
    SavedComponent<uint8_t>                  swingingHand;
    SavedComponent<int32_t>                  swingTime;
    SavedComponent<float>                    attackAnim;
    SavedComponent<float>                    oAttackAnim;

    bool capture(uintptr_t actor, ActorTransform const& t) {
        state.address    = t.state;
        rotation.address = t.rotation;
        auto& s = state.value;
        auto& r = rotation.value;
        if (!readActorMemory(mc::stripTag(t.state), sizeof(s), &s)
            || !readActorMemory(mc::stripTag(t.rotation), sizeof(r), &r)
            || !validMotion(s.pos) || !validMotion(s.posPrev) || !validMotion(s.posDelta)
            || !validMotion(Vec2Data{r.pitch, r.yaw}) || !validMotion(Vec2Data{r.prevPitch, r.prevYaw})) return false;
        bool valid = true;
        auto probe = [&](auto& slot, uint32_t id) {
            slot.address = probeEntityComponentAddress(actor, id, slot.value, valid);
        };
        probe(renderPosition, kRenderPositionComponentId);
        probe(renderRotation, kRenderRotationComponentId);
        probe(head, kActorHeadRotationComponentId);
        probe(body, kMobBodyRotationComponentId);
        probe(movement, kMovementInterpolatorComponentId);
        bool walkValid = true;
        walkAnim.address = probeEntityComponentAddress(actor, kMobWalkAnimationComponentId, walkAnim.value, walkValid);
        bool aabbValid = true;
        aabb.address = probeEntityComponentAddress(actor, kAabbShapeComponentId, aabb.value, aabbValid);
        float offVal = 0.0f;
        auto const offProbe = probeEntityComponentBytes(
            readActorMemory, actor, kOffsetsComponentId, kOffsetsComponentStride, kOffsetsHeightOffsetOff,
            &offVal, sizeof(offVal)
        );
        heightOffset = (offProbe.stage == ProbeStage::ok && std::isfinite(offVal)) ? offVal : 0.0f;
        return valid;
    }

    core::replay::ActorPoseSnapshot snapshot() const {
        auto const& pos   = state.value.pos;
        auto const& delta = state.value.posDelta;
        return {{pos.x, pos.y, pos.z}, {delta.x, delta.y, delta.z}, {rotation.value.pitch, rotation.value.yaw},
                head.value.cur, body.value.cur};
    }

    void applyPose(core::replay::ActorPoseWrite const& plan) const {
        if (!core::replay::isFiniteActorPoseWrite(plan)) return;
        if (plan.writePos) {
            auto const pos = nativePosition(plan.pos);
            *state.address = {pos, nativePosition(plan.posPrev), nativePosition(plan.posDelta)};
            if (renderPosition.address) *renderPosition.address = pos;
        }
        *rotation.address = {plan.rot.pitch, plan.rot.yaw, plan.rotPrev.pitch, plan.rotPrev.yaw};
        if (renderRotation.address) *renderRotation.address = {plan.rot.pitch, plan.rot.yaw};
        if (head.address) *head.address = {plan.head, plan.headO};
        if (body.address) *body.address = {plan.body, plan.bodyO};
    }

    void applyInterp(core::replay::InterpWrite const& plan) const {
        auto* m = movement.address;
        if (!m) return;
        if (plan.writePos && core::replay::isFinitePosition(plan.pos)) {
            *m = {};
            m->pos = nativePosition(plan.pos);
        }
        if (core::replay::isFiniteRot(plan.rot)) m->rot = {plan.rot.pitch, plan.rot.yaw};
        if (std::isfinite(plan.headYaw)) m->headYaw = plan.headYaw;
        if (plan.clearPosSteps) m->posSteps = 0;
        if (plan.clearRotAndHeadSteps) m->rotSteps = m->headYawSteps = 0;
        if (plan.clearActive) m->isActive = 0;
    }

    void syncAabb(core::replay::EntityRenderPosition const& position) const {
        if (!aabb.address || !core::replay::isFinitePosition(position)) return;
        float const width  = std::max(0.0f, aabb.value.width);
        float const height = std::max(0.0f, aabb.value.height);
        float const half   = width * 0.5f;
        float const lift   = std::isfinite(heightOffset) ? heightOffset : 0.0f;
        aabb.address->min  = Vec3Data{position.x - half, position.y - lift,          position.z - half};
        aabb.address->max  = Vec3Data{position.x + half, position.y - lift + height, position.z + half};
    }

    void applyRenderPose(core::replay::RenderPoseWritePlan const& plan) const {
        applyPose(plan);
        applyInterp(plan.interp);
        // Keep AABBShapeComponent aligned with the drawn pose (fire overlay, culling, picking),
        // restoring the saved box when ScopedEntityRenderPose exits.
        if (aabb.address) {
            auto const position = plan.syncAabb
                ? plan.pos
                : core::replay::EntityRenderPosition{state.address->pos.x, state.address->pos.y, state.address->pos.z};
            syncAabb(position);
        }
    }

    void applyRenderFreeze(core::replay::RenderFreezeWritePlan const& plan) const {
        applyPose(plan);
        if (auto* m = movement.address; m && plan.clearInterpStepsOnly) {
            m->posSteps = m->rotSteps = m->headYawSteps = 0;
            m->isActive = 0;
        }
    }

    void stopInterpolator(AndroidGameAnchors const& a) const {
        if (!movement.address) return;
        if (isCodePtrInImage(a.movementInterpolatorStopVa, a)) {
            reinterpret_cast<MovementInterpolatorStopFn>(mc::stripTag(a.movementInterpolatorStopVa))(movement.address);
        } else {
            movement.address->pos          = {};
            movement.address->rot          = {};
            movement.address->headYaw      = 0.0f;
            movement.address->posSteps     = 0;
            movement.address->rotSteps     = 0;
            movement.address->headYawSteps = 0;
            movement.address->isActive     = 0;
        }
    }

    void applyTickMove(AndroidGameAnchors const& a, core::replay::TickMoveWritePlan const& plan) const {
        applyPose(plan);
        if (plan.interp.clearActive) stopInterpolator(a);
        applyInterp(plan.interp);
        if (plan.syncAabb) syncAabb(plan.pos);
    }

    void applyReset(AndroidGameAnchors const& a, core::replay::ResetWritePlan const& plan) const {
        applyPose(plan.render);
        if (plan.zeroPosDelta) state.address->posDelta = {};
        stopInterpolator(a);
        applyInterp({true, true, plan.interpPos, plan.interpRot, plan.interpHeadYaw, true, true});
    }

    void captureSwing(void* actorPtr, ActorTransform const& t, AndroidGameAnchors const& a) {
        if (!isSanePtr(actorPtr)
            || (a.mobSwingingOff < 0 && a.mobSwingingHandOff < 0 && a.mobSwingTimeOff < 0 && a.mobAttackAnimOff < 0
                && a.mobOAttackAnimOff < 0)) {
            return;
        }
        auto const rawActor = reinterpret_cast<uintptr_t>(actorPtr);
        auto const actor    = mc::stripTag(rawActor);
        bool isMob = t.vtable == mc::stripTag(a.vtableRemotePlayer);
        if (!isMob && a.actorCategoriesOff >= 0) {
            uint32_t categories{};
            if (readActorMemory(actor + static_cast<size_t>(a.actorCategoriesOff), sizeof(categories), &categories)) {
                isMob = (categories & core::replay::kActorCategoryMob) != 0;
            }
        } else if (!isMob) {
            isMob = walkAnim.address != nullptr;
        }
        if (!isMob) return;
        auto readMobField = [&]<class T>(SavedComponent<T>& slot, int32_t off) {
            if (off < 0) return;
            // Preserve the original MTE heap tag for in-place writes; strip only for alignment/reads.
            auto const rawAddr = rawActor + static_cast<size_t>(off);
            auto const addr    = mc::stripTag(rawAddr);
            if (addr % alignof(T) == 0 && readActorMemory(addr, sizeof(T), &slot.value)) {
                slot.address = reinterpret_cast<T*>(rawAddr);
            }
        };
        readMobField(swinging, a.mobSwingingOff);
        readMobField(swingingHand, a.mobSwingingHandOff);
        readMobField(swingTime, a.mobSwingTimeOff);
        readMobField(attackAnim, a.mobAttackAnimOff);
        readMobField(oAttackAnim, a.mobOAttackAnimOff);
    }

    bool hasAnySwing() const noexcept {
        return swinging.address || swingingHand.address || swingTime.address || attackAnim.address
            || oAttackAnim.address;
    }

    PinnedSwingValues pinnedSnapshot() const noexcept {
        return {
            .hasSwinging     = swinging.address != nullptr,
            .swinging        = swinging.value,
            .hasSwingingHand = swingingHand.address != nullptr,
            .swingingHand    = swingingHand.value,
            .hasSwingTime    = swingTime.address != nullptr,
            .swingTime       = swingTime.value,
            .hasAttackAnim   = attackAnim.address != nullptr,
            .attackAnim      = attackAnim.value,
            .hasOAttackAnim  = oAttackAnim.address != nullptr,
            .oAttackAnim     = oAttackAnim.value,
        };
    }

    void applySwingFreeze(PinnedSwingValues const& pinned) const {
        auto const anim = core::replay::makeSwingAttackAnimFreeze(
            pinned.hasAttackAnim, pinned.attackAnim, pinned.hasOAttackAnim, pinned.oAttackAnim
        );
        if (anim.writeAttackAnim && attackAnim.address) *attackAnim.address = anim.attackAnim;
        if (anim.writeOAttackAnim && oAttackAnim.address) *oAttackAnim.address = anim.oAttackAnim;
        if (swinging.address && pinned.hasSwinging) *swinging.address = pinned.swinging;
        if (swingingHand.address && pinned.hasSwingingHand) *swingingHand.address = pinned.swingingHand;
        if (swingTime.address && pinned.hasSwingTime) *swingTime.address = pinned.swingTime;
    }

    void applyWalkAnim(core::replay::WalkAnimWritePlan const& plan) const {
        if (auto* anim = walkAnim.address) {
            core::replay::applyWalkAnimPlan(anim->walkAnimSpeedO, anim->walkAnimSpeed, anim->walkAnimPos, plan);
        }
    }

    void restore() const {
        oAttackAnim.restore();
        attackAnim.restore();
        swingTime.restore();
        swingingHand.restore();
        swinging.restore();
        walkAnim.restore();
        aabb.restore();
        movement.restore();
        body.restore();
        head.restore();
        renderRotation.restore();
        rotation.restore();
        renderPosition.restore();
        state.restore();
    }
};

thread_local bool                                            entityRenderPoseActive{};
thread_local core::replay::PinnedSwingCache<PinnedSwingValues> pinnedSwingCache{};

template <class Visit>
bool visitActorTransforms(void* level, AndroidGameAnchors const& a, void* deleteFn, int32_t dimension, Visit visit) {
    if (!isSanePtr(level) || !deleteFn || dimension < 0 || !isCodePtrInImage(a.levelGetRuntimeActorListVa, a)) return false;
    auto const vec = reinterpret_cast<LevelGetRuntimeActorListFn>(mc::stripTag(a.levelGetRuntimeActorListVa))(level);
    if (!vec.begin && !vec.end && !vec.cap) return true;
    if (!vec.begin && !vec.end && !vec.cap) return true;
    auto const begin = mc::stripTag(vec.begin);
    auto const end   = mc::stripTag(vec.end);
    auto const cap   = mc::stripTag(vec.cap);
    if (!isSanePtr(vec.begin) || !isSanePtr(vec.end) || !isSanePtr(vec.cap) || end < begin
        || end > cap || (end - begin) % sizeof(void*) != 0)
        return false;
    std::unique_ptr<void, DeleteVoidFn> storage(vec.begin, reinterpret_cast<DeleteVoidFn>(deleteFn));
    std::array<void*, 64> actors;
    for (auto it = begin; it != end;) {
        auto const count  = std::min(actors.size(), (end - it) / sizeof(void*));
        auto const bytes  = count * sizeof(void*);
        bool const copied = readActorMemory(it, bytes, actors.data());
        for (size_t i = 0; i < count; ++i) {
            auto& actor = actors[i];
            if (!copied && !readActorMemory(it + i * sizeof(actor), sizeof(actor), &actor)) continue;
            ActorTransform transform;
            if (!dimensionTransform(actor, a, dimension, transform)) continue;
            if (!visit(actor, mc::stripTag(actor), transform)) return false;
        }
        it += bytes;
    }
    return true;
}

std::optional<game::ActorState> actorPose(
    uintptr_t addr, AndroidGameAnchors const& a, int32_t dimension, ActorTransform const& transform
) {
    game::ActorState snap;
    if (!readComponent(addr, kActorUniqueIdComponentId, snap.uniqueId) || !snap.uniqueId || snap.uniqueId == -1
        || !readComponent(addr, kRuntimeIdComponentId, snap.runtimeId) || !snap.runtimeId || snap.runtimeId == UINT64_MAX)
        return std::nullopt;
    StateVectorData   state;
    ActorRotationData rotation;
    if (!readActorMemory(mc::stripTag(transform.state), sizeof(state), &state)
        || !readActorMemory(mc::stripTag(transform.rotation), sizeof(rotation), &rotation)
        || !validMotion(state.pos) || !std::isfinite(rotation.yaw) || !std::isfinite(rotation.pitch))
        return std::nullopt;
    auto const grounded = actorOnGround(addr);
    if (!grounded) return std::nullopt;
    auto const vt    = transform.vtable;
    snap.dimensionId = dimension;
    snap.isPlayer    = vt == mc::stripTag(a.vtableLocalPlayer) || vt == mc::stripTag(a.vtableRemotePlayer)
                    || vt == mc::stripTag(a.vtablePlayer);
    snap.headYaw     = actorYaw(addr, kActorHeadRotationComponentId, rotation.yaw);
    snap.bodyYaw     = actorYaw(addr, kMobBodyRotationComponentId, rotation.yaw);
    snap.position    = {state.pos.x, state.pos.y, state.pos.z};
    snap.yaw         = rotation.yaw;
    snap.pitch       = rotation.pitch;
    snap.onGround    = *grounded;
    snap.alive       = transform.alive;
    return snap;
}

} // namespace

namespace mc {
bool vacantReplaySlot(void* storage, uint32_t id, AndroidGameAnchors const& a) {
    return vacantSlot(storage, id, a);
}

void syncReplayPoseFlags(void* actor, std::optional<bool> grounded, bool stepGlide, bool snap) {
    if (grounded) setOnGroundFlag(actorContext(actor), *grounded);
    if (stepGlide) syncFallFlyTicks(actor, AndroidGameRuntime::instance().anchors(), snap);
}

std::optional<bool> itemUseTicksDuringMovement(uintptr_t actor) {
    return hasActorTag(actor, fnv1a32("ItemInUseTicksDuringMovementComponent"));
}

bool isActorRiding(void* actor, AndroidGameAnchors const&) {
    if (!isSanePtr(actor)) return false;
    // Stride-safe sparse membership check: PassengerComponent layout is not anchored for all DBs.
    return hasActorTag(mc::stripTag(actor), kPassengerComponentId).value_or(false);
}

bool isActorSleeping(void* actor, AndroidGameAnchors const& a) {
    if (!isSanePtr(actor)) return false;
    if (hasActorTag(mc::stripTag(actor), kPlayerIsSleepingFlagComponentId).value_or(false)) return true;
    if (!isCodePtrInImage(a.entityGetStatusFlagVa, a)) return false;
    auto* context = actorContext(actor);
    if (!context) return false;
    using GetFlag = bool (*)(EntityContext const*, int);
    return reinterpret_cast<GetFlag>(mc::stripTag(a.entityGetStatusFlagVa))(
        context, static_cast<int>(core::protocol::kActorFlagSleeping)
    );
}

void clearPlayerSleepingStateCache() noexcept {
    std::lock_guard lock(gSleepHeightMutex);
    gSavedStandingHeightOffsets.clear();
    gSleepHeightSession = 0;
}

void syncPlayerSleepingState(AndroidGameRuntime& rt, void* actor, bool sleeping) {
    if (!rt.isOnGameThread() || rt.isStopping() || !isSanePtr(actor)) return;
    auto const& a = rt.anchors();
    auto const  addr = mc::stripTag(actor);
    uintptr_t   vt{};
    if (!readActorMemory(addr, sizeof(vt), &vt)) return;
    vt = mc::stripTag(vt);
    bool const isPlayer = vt != 0
                       && ((a.vtablePlayer != 0 && vt == mc::stripTag(a.vtablePlayer))
                           || (a.vtableRemotePlayer != 0 && vt == mc::stripTag(a.vtableRemotePlayer))
                           || (a.vtableLocalPlayer != 0 && vt == mc::stripTag(a.vtableLocalPlayer)));
    if (!isPlayer || !isValidVtable(vt, a)) return;

    auto const sleepFns = resolvePlayerSleepFns(vt, a);
    using IsSleepingFn  = bool (*)(void const*);
    using SetSleepingFn = void (*)(void*, bool);
    bool const wasSleeping = sleepFns.valid
                               ? reinterpret_cast<IsSleepingFn>(sleepFns.isSleepingVa)(actor)
                               : hasActorTag(addr, kPlayerIsSleepingFlagComponentId).value_or(false);

    float  curHeightOff{};
    float* heightOffPtr{};
    auto   heightReader = [&](uintptr_t address, size_t bytes, void* out) {
        if (!readActorMemory(address, bytes, out)) return false;
        if (out == &curHeightOff) heightOffPtr = reinterpret_cast<float*>(address);
        return true;
    };
    auto const heightProbe = probeEntityComponentBytes(
        heightReader,
        addr,
        kOffsetsComponentId,
        kOffsetsComponentStride,
        kOffsetsHeightOffsetOff,
        &curHeightOff,
        sizeof(curHeightOff)
    );
    bool const heightOffValid = heightProbe.stage == ProbeStage::ok && isSanePtr(heightOffPtr)
                             && mc::stripTag(heightOffPtr) % alignof(float) == 0
                             && std::isfinite(curHeightOff) && curHeightOff >= 0.0f && curHeightOff <= 3.0f;

    uint64_t const sessionId = rt.worldSessionId();
    SleepHeightKey const key{sessionId, addr, heightProbe.entityId};
    float newHeightOff = curHeightOff;
    bool  heightChanged = false;
    bool  aabbSynced    = false;

    if (heightOffValid) {
        std::optional<float> targetHeightOff;
        {
            std::lock_guard lock(gSleepHeightMutex);
            if (sessionId != gSleepHeightSession) {
                gSavedStandingHeightOffsets.clear();
                gSleepHeightSession = sessionId;
            }
            if (sleeping) {
                if (gSavedStandingHeightOffsets.find(key) == gSavedStandingHeightOffsets.end()) {
                    float const standing =
                        (curHeightOff > 0.5f) ? curHeightOff : kDefaultStandingHeightOffset;
                    gSavedStandingHeightOffsets.emplace(key, standing);
                }
                targetHeightOff = kSleepingHeightOffset;
            } else {
                if (auto it = gSavedStandingHeightOffsets.find(key); it != gSavedStandingHeightOffsets.end()) {
                    targetHeightOff = it->second;
                    gSavedStandingHeightOffsets.erase(it);
                } else if (std::abs(curHeightOff - kSleepingHeightOffset) <= 0.05f) {
                    targetHeightOff = kDefaultStandingHeightOffset;
                }
            }
        }
        if (targetHeightOff && std::abs(curHeightOff - *targetHeightOff) > 0.001f) {
            *heightOffPtr = *targetHeightOff;
            newHeightOff  = *targetHeightOff;
            heightChanged = true;
            aabbSynced    = shiftActorAabbY(addr, curHeightOff - newHeightOff);
        }
    } else if (!sleeping) {
        std::lock_guard lock(gSleepHeightMutex);
        if (sessionId != gSleepHeightSession) {
            gSavedStandingHeightOffsets.clear();
            gSleepHeightSession = sessionId;
        }
        gSavedStandingHeightOffsets.erase(key);
    }

    bool calledSetSleeping = false;
    if (wasSleeping != sleeping) {
        if (sleepFns.valid) {
            reinterpret_cast<SetSleepingFn>(sleepFns.setSleepingVa)(actor, sleeping);
            calledSetSleeping = true;
        } else {
            bool shouldWarn = false;
            auto const now  = std::chrono::steady_clock::now();
            {
                std::lock_guard lock(gSleepHeightMutex);
                if (gLastSleepSetFnWarn.time_since_epoch().count() == 0
                    || now - gLastSleepSetFnWarn >= std::chrono::seconds(5)) {
                    gLastSleepSetFnWarn = now;
                    shouldWarn          = true;
                }
            }
            if (shouldWarn) {
                playback::log::warn(
                    game::activeContext(),
                    "sleepState: Player::setSleeping anchor unavailable actor=0x{:x} vtable=0x{:x} sleeping={} wasSleeping={}",
                    addr,
                    vt,
                    sleeping ? 1 : 0,
                    wasSleeping ? 1 : 0
                );
            }
        }
    }

    if (wasSleeping != sleeping || heightChanged) {
        bool shouldLog = false;
        auto const now = std::chrono::steady_clock::now();
        {
            std::lock_guard lock(gSleepHeightMutex);
            if (gLastSleepStateLog.time_since_epoch().count() == 0
                || now - gLastSleepStateLog >= std::chrono::milliseconds(200)) {
                gLastSleepStateLog = now;
                shouldLog          = true;
            }
        }
        if (shouldLog) {
            playback::log::info(
                game::activeContext(),
                "sleepState actor=0x{:x} sleeping={} wasSleeping={} heightOff={:.3f}->{:.3f} aabb={} setFn={}",
                addr,
                sleeping ? 1 : 0,
                wasSleeping ? 1 : 0,
                curHeightOff,
                newHeightOff,
                aabbSynced ? 1 : 0,
                calledSetSleeping ? 1 : 0
            );
        }
    }
}

ActorPosture readActorPosture(void* actor, AndroidGameAnchors const& a, bool player) {
    ActorPosture posture{};
    if (!isSanePtr(actor)) return posture;
    if (isCodePtrInImage(a.entityGetStatusFlagVa, a)) {
        if (auto* context = actorContext(actor)) {
            using GetFlag = bool (*)(EntityContext const*, int);
            auto const getFlag = reinterpret_cast<GetFlag>(mc::stripTag(a.entityGetStatusFlagVa));
            posture.sneaking   = getFlag(context, static_cast<int>(core::protocol::kActorFlagSneaking));
            posture.swimming   = getFlag(context, static_cast<int>(core::protocol::kActorFlagSwimming));
            posture.crawling   = getFlag(context, static_cast<int>(core::protocol::kActorFlagCrawling));
            posture.gliding    = getFlag(context, static_cast<int>(core::protocol::kActorFlagGliding));
            posture.sleeping   = getFlag(context, static_cast<int>(core::protocol::kActorFlagSleeping));
        }
    }
    posture.actorSleeping = player && hasActorTag(mc::stripTag(actor), kPlayerIsSleepingFlagComponentId).value_or(false);
    return posture;
}

void const* readActorArmorSlotItem(void* actor, int slot, AndroidGameAnchors const& a) {
    if (!isSanePtr(actor) || slot < 0 || slot >= 5 || a.inventoryGetItemSlot < 0) return nullptr;
    void* armorContainer{};
    auto const probe = probeEntityComponentBytes(
        readActorMemory, mc::stripTag(actor), kActorEquipmentComponentId, 0x10, 0x08, &armorContainer, sizeof(armorContainer)
    );
    if (probe.stage != ProbeStage::ok || !isSanePtr(armorContainer)) return nullptr;
    uintptr_t vt{};
    if (!readActorMemory(mc::stripTag(armorContainer), sizeof(vt), &vt) || !isValidVtable(vt, a)) return nullptr;
    uintptr_t getFn{};
    if (!readActorMemory(
            mc::stripTag(vt) + static_cast<size_t>(a.inventoryGetItemSlot) * sizeof(uintptr_t),
            sizeof(getFn),
            &getFn
        )
        || !isCodePtrInImage(getFn, a))
        return nullptr;
    using GetItemFn = void const* (*)(void const*, int);
    auto const* item = reinterpret_cast<GetItemFn>(mc::stripTag(getFn))(armorContainer, slot);
    return isSanePtr(item) ? item : nullptr;
}

// Derive Actor::getOffhandSlot dynamically from Actor::setOffhandSlot:
//   mov w2, #1; b <combinedHandSetter>
// Inside <combinedHandSetter>:
//   add x0, <actor>, #ctxOff; bl <getHandContainer>; ldr xV, [x0]; ldr xF, [xV, #getItemOff]; mov w1, <hand>; blr xF
ActorOffhandGetter resolveActorOffhandGetter(uintptr_t setOffhandVa, AndroidGameAnchors const& a) {
    uintptr_t const entry = mc::stripTag(setOffhandVa);
    if (a.inventoryGetItemSlot < 0 || !isCodePtrInImage(entry, a) || (entry % alignof(uint32_t)) != 0) return {};

    static std::mutex         cacheMutex;
    static ActorOffhandGetter cached{};
    std::lock_guard           lock(cacheMutex);
    if (cached.setOffhandVa == entry) return cached;

    ActorOffhandGetter result{};
    result.setOffhandVa = entry;
    auto const commit = [&] {
        cached = result;
        return cached;
    };
    auto const readInsns = [&](uintptr_t addr, uint32_t* out, size_t maxCount) -> size_t {
        uintptr_t const clean = mc::stripTag(addr);
        if (!isCodePtrInImage(clean, a) || (clean % alignof(uint32_t)) != 0) return 0;
        size_t avail = maxCount;
        if (a.textStart != 0 && a.textEnd > a.textStart) {
            uintptr_t const end = mc::stripTag(a.textEnd);
            if (clean >= end) return 0;
            avail = std::min(avail, static_cast<size_t>((end - clean) / sizeof(uint32_t)));
        }
        return avail && readProcessMemory(clean, avail * sizeof(uint32_t), out) ? avail : 0;
    };

    uint32_t stub[2]{};
    if (readInsns(entry, stub, 2) != 2) return commit();
    if (anchors_detail::decMovWImm1(stub[0]) != 2u) return commit();
    auto const tail = anchors_detail::decBBl(stub[1], entry + sizeof(uint32_t));
    if (!tail || tail->isBl || !isCodePtrInImage(tail->target, a)) return commit();

    uintptr_t target = mc::stripTag(tail->target);
    for (int hop = 0; hop < 2; ++hop) {
        uint32_t first{};
        if (readInsns(target, &first, 1) != 1) return commit();
        auto const hopB = anchors_detail::decBBl(first, target);
        if (!hopB || hopB->isBl) break;
        if (!isCodePtrInImage(hopB->target, a)) return commit();
        target = mc::stripTag(hopB->target);
    }

    uint32_t     code[32]{};
    size_t const n = readInsns(target, code, std::size(code));
    if (n < 5) return commit();

    uint32_t               actorMask   = 1u << 0;
    uint32_t               handArgMask = 1u << 2;
    std::optional<int32_t> x0CtxOff;
    bool                   x1Written   = false;
    auto const clearReg = [&](uint8_t reg) {
        if (reg < 31u) {
            actorMask   &= ~(1u << reg);
            handArgMask &= ~(1u << reg);
            if (reg == 0u) x0CtxOff.reset();
            if (reg == 1u) x1Written = true;
        }
    };
    auto const isLdpGp = [](uint32_t insn) -> bool {
        return (insn & 0x3C400000u) == 0x28400000u;
    };
    auto const isCondBranch = [](uint32_t insn) -> bool {
        return (insn & 0xFF000000u) == 0x54000000u // b.cond
            || (insn & 0x7E000000u) == 0x34000000u // cbz, cbnz
            || (insn & 0x7E000000u) == 0x36000000u; // tbz, tbnz
    };
    auto const writebackReg = [](uint32_t insn) -> std::optional<uint8_t> {
        if ((insn & 0x3C400000u) == 0x28000000u || (insn & 0x3C400000u) == 0x28400000u) {
            if ((insn & 0x00800000u) != 0u) return static_cast<uint8_t>((insn >> 5) & 0x1Fu);
            return std::nullopt;
        }
        if ((insn & 0x3F000000u) == 0x38000000u && (insn & 0x00200400u) == 0x00000400u) {
            return static_cast<uint8_t>((insn >> 5) & 0x1Fu);
        }
        return std::nullopt;
    };
    auto const writesNoGpReg = [&](uint32_t insn) -> bool {
        if ((insn & 0xFFFFE000u) == 0xD5032000u) return true; // hints, barriers, paciasp, bti
        if ((insn & 0x7C000000u) == 0x14000000u) return true; // b, bl
        if (isCondBranch(insn)) return true;                  // b.cond, cbz/cbnz, tbz/tbnz
        if ((insn & 0xFE000000u) == 0xD6000000u) return true; // br, blr, ret
        if ((insn & 0x3C400000u) == 0x28000000u) return true; // stp/stnp (GP)
        if ((insn & 0x3FC00000u) == 0x39000000u) return true; // str/strb/strh unsigned imm (GP)
        if ((insn & 0x3FC00000u) == 0x38000000u) return true; // str/strb/strh/stur unscaled/pre/post/reg (GP)
        if ((insn & 0x0E000000u) == 0x0C000000u) return true; // SIMD/FP loads & stores (V=1)
        return false;
    };

    for (size_t i = 0; i < n; ++i) {
        uint32_t const  w  = code[i];
        uintptr_t const pc = target + i * sizeof(uint32_t);
        if (w == anchors_detail::kInsnRet) break;
        if (auto const mv = anchors_detail::decMovXReg(w)) {
            if (mv->dst < 31u) {
                bool const isActor = mv->src < 31u && (actorMask & (1u << mv->src));
                bool const isHand  = mv->src < 31u && (handArgMask & (1u << mv->src));
                actorMask          = (actorMask & ~(1u << mv->dst)) | (isActor ? (1u << mv->dst) : 0u);
                handArgMask        = (handArgMask & ~(1u << mv->dst)) | (isHand ? (1u << mv->dst) : 0u);
                if (mv->dst == 0u) x0CtxOff.reset();
                if (mv->dst == 1u) x1Written = true;
            }
            continue;
        }
        if (auto const mv = anchors_detail::decMovWReg(w)) {
            if (mv->dst < 31u) {
                bool const isHand = mv->src < 31u && (handArgMask & (1u << mv->src));
                actorMask        &= ~(1u << mv->dst);
                handArgMask       = (handArgMask & ~(1u << mv->dst)) | (isHand ? (1u << mv->dst) : 0u);
                if (mv->dst == 0u) x0CtxOff.reset();
                if (mv->dst == 1u) x1Written = true;
            }
            continue;
        }
        if (auto const add = anchors_detail::decAddXUimm(w)) {
            if (add->rd == 0u && add->rn < 31u && (actorMask & (1u << add->rn)) && add->imm > 0 && add->imm <= 0x100
                && (add->imm % static_cast<int32_t>(sizeof(void*))) == 0) {
                x0CtxOff   = add->imm;
                actorMask &= ~(1u << 0);
            } else {
                clearReg(add->rd);
            }
            continue;
        }
        if (auto const sub = anchors_detail::decSubXUimm(w)) {
            clearReg(sub->rd);
            continue;
        }
        if (auto const ldr = anchors_detail::decLdrXUimm(w)) {
            clearReg(ldr->rt);
            continue;
        }
        if (auto const ldrW = anchors_detail::decLdrWUimm(w)) {
            clearReg(ldrW->rt);
            continue;
        }
        if (isLdpGp(w)) {
            clearReg(static_cast<uint8_t>(w & 0x1Fu));
            clearReg(static_cast<uint8_t>((w >> 10) & 0x1Fu));
            if (auto const wb = writebackReg(w)) clearReg(*wb);
            continue;
        }
        if (auto const br = anchors_detail::decBBl(w, pc)) {
            if (!br->isBl) break;
            if (x0CtxOff && !x1Written && isCodePtrInImage(br->target, a)) {
                std::optional<uint8_t> vtReg;
                std::optional<uint8_t> fnReg;
                int32_t                getItemOff = -1;
                bool                   sawSlotArg = false;
                auto const clobbersInner = [&](uint8_t reg) -> bool {
                    if (reg >= 31u) return false;
                    if (!vtReg && reg == 0u) return true;
                    if (sawSlotArg && reg == 1u) return true;
                    if ((vtReg && reg == *vtReg) || (fnReg && reg == *fnReg)) return true;
                    return false;
                };
                size_t const end = std::min(n, i + 9);
                for (size_t j = i + 1; j < end; ++j) {
                    uint32_t const  nw  = code[j];
                    uintptr_t const npc = target + j * sizeof(uint32_t);
                    if (nw == anchors_detail::kInsnRet || anchors_detail::decBBl(nw, npc)) break;
                    if (auto const cbz = anchors_detail::decCbzX(nw, npc)) {
                        if (cbz->reg != 0u) break;
                        continue;
                    }
                    if (isCondBranch(nw)) break;
                    if (auto const ldr = anchors_detail::decLdrXUimm(nw)) {
                        if (!vtReg && ldr->rn == 0u && ldr->off == 0 && ldr->rt != 0u && ldr->rt < 31u) {
                            vtReg = ldr->rt;
                            continue;
                        }
                        if (vtReg && !fnReg && ldr->rn == *vtReg && ldr->off > 0 && ldr->off <= 0x200
                            && (ldr->off % static_cast<int32_t>(sizeof(uintptr_t))) == 0 && ldr->rt < 31u) {
                            fnReg      = ldr->rt;
                            getItemOff = ldr->off;
                            continue;
                        }
                        if (clobbersInner(ldr->rt)) break;
                        if (ldr->rt < 31u) handArgMask &= ~(1u << ldr->rt);
                        continue;
                    }
                    if (auto const mv = anchors_detail::decMovWReg(nw)) {
                        if (mv->dst == 1u) {
                            if (sawSlotArg || mv->src >= 31u || !(handArgMask & (1u << mv->src))) break;
                            sawSlotArg = true;
                            continue;
                        }
                        if (clobbersInner(mv->dst)) break;
                        if (mv->dst < 31u) {
                            bool const isHand = mv->src < 31u && (handArgMask & (1u << mv->src));
                            handArgMask       = (handArgMask & ~(1u << mv->dst)) | (isHand ? (1u << mv->dst) : 0u);
                        }
                        continue;
                    }
                    if (auto const call = anchors_detail::decBrBlr(nw)) {
                        bool const slotMatches = getItemOff
                            == static_cast<int64_t>(a.inventoryGetItemSlot)
                                   * static_cast<int64_t>(sizeof(uintptr_t));
                        if (call->isBlr && fnReg && call->rn == *fnReg && sawSlotArg && slotMatches) {
                            result.getHandContainerVa = mc::stripTag(br->target);
                            result.ctxOff             = *x0CtxOff;
                            result.getItemOff         = getItemOff;
                            result.valid              = true;
                            return commit();
                        }
                        break;
                    }
                    if (isLdpGp(nw)) {
                        auto const rt1 = static_cast<uint8_t>(nw & 0x1Fu);
                        auto const rt2 = static_cast<uint8_t>((nw >> 10) & 0x1Fu);
                        auto const wb  = writebackReg(nw);
                        if (clobbersInner(rt1) || clobbersInner(rt2) || (wb && clobbersInner(*wb))) break;
                        if (rt1 < 31u) handArgMask &= ~(1u << rt1);
                        if (rt2 < 31u) handArgMask &= ~(1u << rt2);
                        if (wb && *wb < 31u) handArgMask &= ~(1u << *wb);
                        continue;
                    }
                    if (auto const wb = writebackReg(nw)) {
                        if (clobbersInner(*wb)) break;
                        if (*wb < 31u) handArgMask &= ~(1u << *wb);
                    }
                    if (!writesNoGpReg(nw)) {
                        auto const rd = static_cast<uint8_t>(nw & 0x1Fu);
                        if (clobbersInner(rd)) break;
                        if (rd < 31u) handArgMask &= ~(1u << rd);
                    }
                }
            }
            x0CtxOff.reset();
            x1Written    = false;
            actorMask   &= ~0x4007FFFFu;
            handArgMask &= ~0x4007FFFFu;
            continue;
        }
        if (auto const br = anchors_detail::decBrBlr(w); br && br->isBlr) {
            x0CtxOff.reset();
            x1Written    = false;
            actorMask   &= ~0x4007FFFFu;
            handArgMask &= ~0x4007FFFFu;
            continue;
        }
        if (auto const wb = writebackReg(w)) clearReg(*wb);
        if (!writesNoGpReg(w)) clearReg(static_cast<uint8_t>(w & 0x1Fu));
    }
    return commit();
}

void const* readActorOffhandSlotItem(void* actor, AndroidGameAnchors const& a) {
    if (!isSanePtr(actor) || a.inventoryGetItemSlot < 0 || !isCodePtrInImage(a.actorSetOffhandSlotVa, a))
        return nullptr;
    auto const getter = resolveActorOffhandGetter(a.actorSetOffhandSlotVa, a);
    if (!getter.valid || getter.ctxOff <= 0 || getter.getItemOff <= 0) return nullptr;
    auto* const ctx = static_cast<uint8_t*>(actor) + getter.ctxOff;
    if (!isSanePtr(ctx)) return nullptr;
    using GetHandContainerFn = void* (*)(void const*);
    auto* const container = reinterpret_cast<GetHandContainerFn>(mc::stripTag(getter.getHandContainerVa))(ctx);
    if (!isSanePtr(container)) return nullptr;
    uintptr_t vt{};
    if (!readProcessMemory(mc::stripTag(container), sizeof(vt), &vt)
        || !isSanePtr(reinterpret_cast<void const*>(vt)) || !isValidVtable(vt, a))
        return nullptr;
    uintptr_t getItemFn{};
    if (!readProcessMemory(
            mc::stripTag(vt) + static_cast<size_t>(getter.getItemOff), sizeof(getItemFn), &getItemFn
        )
        || !isSanePtr(reinterpret_cast<void const*>(getItemFn)) || !isCodePtrInImage(getItemFn, a))
        return nullptr;
    using GetItemFn = void const* (*)(void const*, int);
    auto const* const item = reinterpret_cast<GetItemFn>(mc::stripTag(getItemFn))(container, 1);
    return isSanePtr(item) ? item : nullptr;
}

void applyWalkAnimation(
    void*                     actor,
    AndroidGameAnchors const&,
    float                     speedO,
    float                     speed,
    float                     pos,
    std::optional<float>      walkDistDelta
) {
    if (!isSanePtr(actor)) return;
    auto const addr = mc::stripTag(actor);
    if (std::isfinite(speedO) && std::isfinite(speed) && std::isfinite(pos)) {
        MobWalkAnimationData saved{};
        bool valid = true;
        if (auto* walk = probeEntityComponentAddress(addr, kMobWalkAnimationComponentId, saved, valid)) {
            walk->walkAnimSpeedO = speedO;
            walk->walkAnimSpeed  = speed;
            walk->walkAnimPos    = pos;
        }
    }
    WalkDistData distSaved{};
    bool distValid = true;
    if (auto* dist = probeEntityComponentAddress(addr, kWalkDistComponentId, distSaved, distValid)) {
        dist->previous = dist->current;
        if (walkDistDelta && std::isfinite(*walkDistDelta)) dist->current += *walkDistDelta;
    }
}

void decayWalkDistPrev(void* actor, AndroidGameAnchors const&) {
    if (!isSanePtr(actor)) return;
    WalkDistData distSaved{};
    bool distValid = true;
    if (auto* dist = probeEntityComponentAddress(mc::stripTag(actor), kWalkDistComponentId, distSaved, distValid))
        dist->previous = dist->current;
}
} // namespace mc

struct AndroidGameRuntime::ScopedEntityRenderPose::SavedPoses {
    std::vector<ActorMotion> actors;

    SavedPoses() { entityRenderPoseActive = true; }
    ~SavedPoses() {
        for (auto it = actors.rbegin(); it != actors.rend(); ++it) it->restore();
        entityRenderPoseActive = false;
    }
};

AndroidGameRuntime::ScopedEntityRenderPose::ScopedEntityRenderPose(
    AndroidGameRuntime&                                  rt,
    void*                                                ci,
    std::optional<core::replay::ReplaySampleTime> const& entityTime,
    bool                                                 paused,
    core::replay::EntityPoseSampler const&                sampler
) {
    if (entityRenderPoseActive || !rt.isOnGameThread()) return;
    if (!paused || rt.isStopping() || !rt.isInWorld() || !isSanePtr(ci)) {
        pinnedSwingCache.clear();
        if (!(entityTime && sampler) || rt.isStopping() || !rt.isInWorld() || !isSanePtr(ci)) return;
    }
    auto const& a = rt.mDetourAnchors;
    if (!isCodePtrInImage(a.ciGetLocalPlayerVa, a)) {
        if (paused) pinnedSwingCache.clear();
        return;
    }
    mSaved = std::make_unique<SavedPoses>();
    auto* localPlayer = reinterpret_cast<CiGetLocalPlayerFn>(mc::stripTag(a.ciGetLocalPlayerVa))(ci);
    if (!isSanePtr(localPlayer)) {
        if (paused) pinnedSwingCache.clear();
        return;
    }
    if (paused) {
        core::replay::SwingPinEpoch const epoch{
            .sessionId       = rt.worldSessionId(),
            .seekGeneration  = core::replay::ReplayCameraController::previewSeekFinishCount(),
            .hasEntityTime   = entityTime.has_value(),
            .timeNumerator   = entityTime ? entityTime->numerator : 0,
            .timeDenominator = entityTime ? entityTime->denominator : 0,
        };
        pinnedSwingCache.syncEpoch(epoch);
    }
    std::unordered_set<int64_t>  seen;
    std::unordered_set<uintptr_t> unidentified;
    core::replay::SwingPinKeySet visitedSwingKeys;
    auto visit = [&](void* actor, uintptr_t addr, ActorTransform const& t) {
        if (!t.alive || addr == mc::stripTag(localPlayer) || t.vtable == mc::stripTag(a.vtableLocalPlayer)) return true;
        bool const skipPose = mc::isActorRiding(actor, a);
        if (skipPose && !paused) return true;
        int64_t uid{};
        bool    hasUid = false;
        std::optional<core::replay::EntityRenderPose> pose;
        std::optional<core::replay::EntityWalkAnimationSample> walk;
        if (readComponent(addr, kActorUniqueIdComponentId, uid) && uid && uid != -1) {
            hasUid = true;
            if (!seen.insert(uid).second) return true;
            if (!skipPose && entityTime && sampler) {
                pose = sampler.sample(uid, *entityTime);
                if (pose && !core::replay::EntityRenderPoseStore::isFinitePose(*pose)) pose.reset();
                if (pose) walk = sampler.sampleWalkAnimation(uid, *entityTime);
            }
        } else if (!paused || !unidentified.insert(addr).second) {
            return true;
        }
        if (!pose && !paused) return true;
        ActorMotion motion;
        bool const  hasPoseCapture = !skipPose && motion.capture(addr, t);
        if (!hasPoseCapture) {
            if (!paused) return true;
            motion = {};
        }
        if (paused) {
            if (!hasPoseCapture && a.actorCategoriesOff < 0) {
                MobWalkAnimationData walkSaved{};
                bool                 walkValid = true;
                motion.walkAnim.address =
                    probeEntityComponentAddress(addr, kMobWalkAnimationComponentId, walkSaved, walkValid);
                motion.captureSwing(actor, t, a);
                motion.walkAnim.address = nullptr;
            } else {
                motion.captureSwing(actor, t, a);
            }
            if (motion.hasAnySwing()) {
                auto const  key = core::replay::makeSwingPinKey(hasUid ? uid : 0, addr);
                auto const& pinned = pinnedSwingCache.pin(key, motion.pinnedSnapshot(), visitedSwingKeys);
                motion.applySwingFreeze(pinned);
            }
        }
        if (!hasPoseCapture && !motion.hasAnySwing()) return true;
        mSaved->actors.push_back(motion);
        if (!hasPoseCapture) return true;
        // Render-only writes must not trigger simulation callbacks.
        auto const snap = motion.snapshot();
        if (pose) motion.applyRenderPose(core::replay::makeRenderPosePlan(true, *pose, snap.posDelta));
        else if (paused) motion.applyRenderFreeze(core::replay::makeRenderFreezePlan(snap));
        auto const plan = core::replay::makeWalkAnimPlan(
            pose.has_value(), walk, motion.walkAnim.value.walkAnimSpeed, paused
        );
        if (plan) motion.applyWalkAnim(*plan);
        return true;
    };
    bool const visitedOk =
        visitActorTransforms(clientLevel(ci, a), a, rt.mcDeleteFn(), rt.readLocalDimensionId(), visit);
    if (paused) pinnedSwingCache.pruneUnvisited(visitedSwingKeys, visitedOk);
}

AndroidGameRuntime::ScopedEntityRenderPose::~ScopedEntityRenderPose() = default;

bool AndroidGameRuntime::hasActorEnumerationBinding() const noexcept {
    return !mStopping.load() && mDetourAnchors.hasActorEnumerationAnchors() && mDetourAnchors.ciGetLevelVa != 0
        && mDetourAnchors.actorStateVectorOff >= 0 && mDetourAnchors.actorRotationOff >= 0;
}

bool mc::visitActorPoses(
    AndroidGameRuntime const& rt,
    void* level,
    int32_t dimension,
    std::function<bool(void*, game::ActorState&&)> const& visit
) {
    if (!rt.isOnGameThread() || !rt.hasActorEnumerationBinding()) return false;
    auto const& a = rt.anchors();
    std::unordered_set<int64_t>  seenUniqueIds;
    std::unordered_set<uint64_t> seenRuntimeIds;
    auto sample = [&](void* actor, uintptr_t addr, ActorTransform const& t) {
        auto snap = actorPose(addr, a, dimension, t);
        if (!snap || seenUniqueIds.contains(snap->uniqueId) || seenRuntimeIds.contains(snap->runtimeId)) return true;
        seenUniqueIds.insert(snap->uniqueId);
        seenRuntimeIds.insert(snap->runtimeId);
        return visit(actor, std::move(*snap));
    };
    return visitActorTransforms(level, a, rt.mcDeleteFn(), dimension, sample);
}

std::optional<game::ActorState>
mc::readActorPose(void* actor, AndroidGameAnchors const& a, int32_t dimension, game::ActorKey expected) {
    ActorTransform transform;
    if (!dimensionTransform(actor, a, dimension, transform)) return std::nullopt;
    auto snap = actorPose(mc::stripTag(actor), a, dimension, transform);
    if (!snap || snap->uniqueId != expected.uniqueId || snap->runtimeId != expected.runtimeId) return std::nullopt;
    return snap;
}

bool mc::readActorMetadata(void* actor, game::ActorState& snap) {
    auto const addr = mc::stripTag(actor);
    uint32_t type{};
    if (!readComponent(addr, kActorTypeComponentId, type)) return false;
    snap.typeId = actorTypeName(addr);
    if (snap.typeId.empty()) snap.typeId = snap.isPlayer ? "minecraft:player" : std::to_string(type);
    snap.displayName = actorNameTag(addr);
    return true;
}

std::vector<game::ActorState> AndroidGameRuntime::enumerateLiveActorsOnGameThread(int32_t dimension) const {
    std::vector<game::ActorState> out;
    if (!isOnGameThread() || !hasActorEnumerationBinding()) return out;
    auto* level = clientLevel(mClientInstance.load(), mDetourAnchors);
    auto append = [&](void*, game::ActorState&& snap) {
        out.push_back(std::move(snap));
        return true;
    };
    if (!mc::visitActorPoses(*this, level, dimension, append)) return {};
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
    if (!liveTransform(actor, a, readLocalDimensionId(), t) || t.vtable == mc::stripTag(a.vtableLocalPlayer)) return false;
    Vec3Data const pos{sample.x, sample.y, sample.z};
    Vec2Data const rot{sample.pitch, sample.yaw};
    ActorMotion motion;
    if (!motion.capture(mc::stripTag(actor), t)) return false;
    auto const prevSnap = motion.snapshot();
    auto const previous = prevSnap.pos;
    if (!validMotion(Vec3Data{pos.x - previous.x, pos.y - previous.y, pos.z - previous.z})) return false;
    bool const skipPos = mc::isActorRiding(actor, a);
    if (!skipPos) {
        using ActorSetPosFn = void (*)(void*, Vec3Data const*, bool);
        if (isCodePtrInImage(a.actorSetPosVa, a)) {
            reinterpret_cast<ActorSetPosFn>(mc::stripTag(a.actorSetPosVa))(actor, &pos, true);
        } else if (isCodePtrInImage(a.actorSetPosImplVa, a)) {
            if (auto* const ctx = actorContext(actor); isSanePtr(ctx))
                reinterpret_cast<ActorSetPosFn>(mc::stripTag(a.actorSetPosImplVa))(ctx, &pos, true);
        }
    }
    if (isCodePtrInImage(a.actorSetRotVa, a)) {
        reinterpret_cast<ActorSetRotFn>(mc::stripTag(a.actorSetRotVa))(actor, &rot);
    } else if (isSanePtr(t.rotation)) {
        writeField<Vec2Data>(t.rotation, 0, rot);
    }
    using core::replay::RotationPrevPolicy;
    motion.applyTickMove(a, core::replay::makeTickMovePlan(
        !skipPos, {pos.x, pos.y, pos.z}, previous, {rot.x, rot.y}, sample.headYaw, sample.bodyYaw, prevSnap,
        skipPos ? RotationPrevPolicy::KeepPrevious : RotationPrevPolicy::SnapToCurrent
    ));
    setOnGroundFlag(actorContext(actor), sample.onGround);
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
    if (!liveTransform(actor, a, readLocalDimensionId(), t)) return false;
    ActorMotion motion;
    if (!motion.capture(mc::stripTag(actor), t)) return false;
    motion.applyReset(a, core::replay::makeResetPlan(motion.snapshot(), motion.movement.value.headYaw));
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

    if (!mStopping.load(std::memory_order_acquire) && isSanePtr(actor)) {
        if (isActorFilteredOut(actor)) return {};
        if (mHudVisibilityEnabled.load(std::memory_order_acquire)) {
            uintptr_t const vptr = mc::stripTag(*reinterpret_cast<uintptr_t const*>(actor));
            bool const      isPlayer =
                (vptr != 0)
                && ((mDetourAnchors.vtableLocalPlayer != 0 && vptr == mc::stripTag(mDetourAnchors.vtableLocalPlayer))
                    || (mDetourAnchors.vtableRemotePlayer != 0
                        && vptr == mc::stripTag(mDetourAnchors.vtableRemotePlayer))
                    || (mDetourAnchors.vtablePlayer != 0 && vptr == mc::stripTag(mDetourAnchors.vtablePlayer)));
            if (visuals::isNameTagHiddenNow(isPlayer)) return {};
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
        setFollowedSubjectHidden(0, 0);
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
    ++mExportSubjectRevision;
    if (mExportPresentationActive) return;
    mExportHiddenRuntimeId.store(0, std::memory_order_release);
    mExportHiddenUniqueId.store(0, std::memory_order_release);
}

void AndroidGameRuntime::setFollowedSubjectHidden(int64_t uniqueId, uint64_t runtimeId, bool exportingNow) {
    // Publish a single shot under the same lock used by dispatcher and scene readers.
    std::unique_lock lock(mEntityVisibilityMutex);
    ++mExportSubjectRevision;
    mExportPresentationActive = exportingNow;
    mExportHiddenRuntimeId.store(exportingNow ? runtimeId : 0, std::memory_order_release);
    mExportHiddenUniqueId.store(exportingNow ? uniqueId : 0, std::memory_order_release);
    mFollowedHiddenRuntimeId.store(runtimeId, std::memory_order_release);
    mFollowedHiddenUniqueId.store(uniqueId, std::memory_order_release);
}

void AndroidGameRuntime::setExportSubjectHidden(bool hidden) {
    std::function<std::optional<int64_t>()> provider;
    uint64_t revision;
    {
        std::unique_lock lock(mEntityVisibilityMutex);
        if (hidden && mExportPresentationActive) return;
        revision = ++mExportSubjectRevision;
        if (!hidden || !isSubjectHidingInstalled()) {
            mExportPresentationActive = false;
            mExportHiddenRuntimeId.store(0, std::memory_order_release);
            mExportHiddenUniqueId.store(0, std::memory_order_release);
            return;
        }
        provider = mExportSubjectProvider;
    }
    // Never call into the session under a render lock. A shot may change on consecutive hidden frames.
    auto const id       = provider ? provider().value_or(0) : 0;
    bool const recorded = id == core::protocol::kRecordedPlayerUniqueId;
    {
        std::unique_lock lock(mEntityVisibilityMutex);
        if (revision != mExportSubjectRevision) return;
        if (!id || !mExportSubjectProvider || !isSubjectHidingInstalled()) {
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
    auto resolve = [this, id, revision](void*) {
        if (!isSubjectHidingInstalled() || mExportHiddenUniqueId.load() != id) return;
        auto* const level = mClientLevel.load(std::memory_order_acquire);
        if (!isSanePtr(level)) return;
        auto const& a  = mDetourAnchors;
        auto const  fn = resolveInstanceVtableFn(level, a.levelFetchEntitySlot, a.levelFetchEntityVa, a);
        if (!fn) return;
        using FetchEntity = void* (*)(void*, int64_t, bool);
        auto* const actor = reinterpret_cast<FetchEntity>(fn)(level, id, false);
        if (!isSanePtr(actor)) return;
        auto const       runtimeId = readComponent<uint64_t>(mc::stripTag(actor), kRuntimeIdComponentId);
        std::unique_lock lock(mEntityVisibilityMutex);
        if (revision == mExportSubjectRevision && isSubjectHidingInstalled() && mExportHiddenUniqueId.load() == id)
            mExportHiddenRuntimeId.store(runtimeId.value_or(0));
    };
    if (isOnGameThread()) resolve(nullptr);
    else enqueueGameTask(std::move(resolve));
}

AndroidGameRuntime::HiddenIdentity AndroidGameRuntime::hiddenSubject() const noexcept {
    if (!mExportHiddenUniqueId.load(std::memory_order_acquire)
        && !mExportHiddenRuntimeId.load(std::memory_order_acquire)
        && !mFollowedHiddenUniqueId.load(std::memory_order_acquire)
        && !mFollowedHiddenRuntimeId.load(std::memory_order_acquire)) {
        return {};
    }
    std::shared_lock lock(mEntityVisibilityMutex);
    if (mExportPresentationActive || mExportHiddenUniqueId.load() || mExportHiddenRuntimeId.load())
        return {mExportHiddenUniqueId.load(), mExportHiddenRuntimeId.load()};
    return {mFollowedHiddenUniqueId.load(), mFollowedHiddenRuntimeId.load()};
}

void* AndroidGameRuntime::findActorByHiddenIdentity(void* ci, HiddenIdentity id) {
    auto const& a = mDetourAnchors;
    auto* level = clientLevel(ci, a);
    if (!level || !isCodePtrInImage(a.ciGetLocalPlayerVa, a)) return nullptr;
    auto* local = reinterpret_cast<CiGetLocalPlayerFn>(mc::stripTag(a.ciGetLocalPlayerVa))(ci);
    if (!isSanePtr(local)) return nullptr;
    auto const dimension = readLocalDimensionId();
    auto matches = [&](uintptr_t addr, ActorTransform const& t) {
        if (!t.alive || addr == mc::stripTag(local) || t.vtable == mc::stripTag(a.vtableLocalPlayer)) return false;
        return (id.uniqueId && readComponent<int64_t>(addr, kActorUniqueIdComponentId) == id.uniqueId)
            || (id.runtimeId && readComponent<uint64_t>(addr, kRuntimeIdComponentId) == id.runtimeId);
    };
    auto check = [&](void* actor) {
        ActorTransform t;
        return liveTransform(actor, a, dimension, t) && matches(mc::stripTag(actor), t);
    };
    if (id.uniqueId) {
        auto const fn = resolveInstanceVtableFn(level, a.levelFetchEntitySlot, a.levelFetchEntityVa, a);
        if (fn) {
            using Fetch = void* (*)(void*, int64_t, bool);
            auto* actor = reinterpret_cast<Fetch>(fn)(level, id.uniqueId, false);
            if (check(actor)) return actor;
        }
    }
    if (id.runtimeId && isCodePtrInImage(a.levelGetRuntimeEntityVa, a)) {
        using GetRuntime = void* (*)(void*, uint64_t, bool);
        auto* actor = reinterpret_cast<GetRuntime>(mc::stripTag(a.levelGetRuntimeEntityVa))(level, id.runtimeId, false);
        if (check(actor)) return actor;
    }
    void* found{};
    visitActorTransforms(level, a, mcDeleteFn(), dimension, [&](void* actor, uintptr_t addr, ActorTransform const& t) {
        if (!matches(addr, t)) return true;
        found = actor;
        return false;
    });
    return found;
}

void* AndroidGameRuntime::HookOwner::resolveActiveFollowedSubjectActor() {
    auto& rt = AndroidGameRuntime::instance();
    if (rt.isStopping() || !rt.isOnGameThread() || !rt.isInWorld()) return nullptr;
    auto const id = rt.hiddenSubject();
    if (!id.uniqueId && !id.runtimeId) return nullptr;
    auto* ci = rt.mClientInstance.load(std::memory_order_acquire);
    return isSanePtr(ci) ? rt.findActorByHiddenIdentity(ci, id) : nullptr;
}

bool AndroidGameRuntime::HookOwner::isPlayerActorPointer(void* actor) {
    if (!isSanePtr(actor)) return false;
    auto const& a = AndroidGameRuntime::instance().mDetourAnchors;
    auto const vt = mc::stripTag(*static_cast<uintptr_t const*>(actor));
    return vt && (vt == mc::stripTag(a.vtablePlayer) || vt == mc::stripTag(a.vtableRemotePlayer)
                  || vt == mc::stripTag(a.vtableLocalPlayer));
}

bool AndroidGameRuntime::HookOwner::isLocalPlayerActor(void* actor) {
    auto& rt = AndroidGameRuntime::instance();
    if (!isSanePtr(actor) || rt.isStopping() || !rt.isOnGameThread() || !rt.isInWorld()) return false;
    auto const& a = rt.mDetourAnchors;
    auto* ci = rt.mClientInstance.load(std::memory_order_acquire);
    if (!isSanePtr(ci) || !isCodePtrInImage(a.ciGetLocalPlayerVa, a)) return false;
    auto* local = reinterpret_cast<CiGetLocalPlayerFn>(mc::stripTag(a.ciGetLocalPlayerVa))(ci);
    return mc::stripTag(actor) == mc::stripTag(local);
}

namespace {
constexpr int kInvisible           = static_cast<int>(core::protocol::kActorFlagInvisible);
constexpr int kHiddenWhenInvisible = static_cast<int>(core::protocol::kActorFlagHiddenWhenInvisible);
} // namespace

AndroidGameRuntime::ScopedHiddenSubjectFlags::ScopedHiddenSubjectFlags(AndroidGameRuntime& rt, void* ci) {
    if (!core::replay::shouldHideReplaySubjectInPass(mInFirstPersonHandPass) || rt.isStopping() || !rt.isOnGameThread()
        || !rt.isInWorld())
        return;
    if (!exporting::isExportActivityActive() && !exporting::isOfflineRenderActivityActive()) {
        std::unique_lock lock(rt.mEntityVisibilityMutex);
        if (rt.mExportPresentationActive) {
            ++rt.mExportSubjectRevision;
            rt.mExportPresentationActive = false;
            rt.mExportHiddenUniqueId.store(0, std::memory_order_release);
            rt.mExportHiddenRuntimeId.store(0, std::memory_order_release);
        }
    }
    auto const& a = rt.mDetourAnchors;
    if (!isCodePtrInImage(a.entityGetStatusFlagVa, a) || !isCodePtrInImage(a.entitySetStatusFlagVa, a)) return;
    auto const id = rt.hiddenSubject();
    if (!id.uniqueId && !id.runtimeId) return;
    auto* actor = rt.findActorByHiddenIdentity(ci, id);
    if (!actor || rt.isStopping()) return;
    using GetFlag = bool (*)(void const*, int);
    auto getFlag = reinterpret_cast<GetFlag>(mc::stripTag(a.entityGetStatusFlagVa));
    setFlag = reinterpret_cast<decltype(setFlag)>(mc::stripTag(a.entitySetStatusFlagVa));
    context = actorContext(actor);
    if (!context) return;
    invisible = getFlag(context, kInvisible);
    hiddenWhenInvisible = getFlag(context, kHiddenWhenInvisible);
    setFlag(context, kInvisible, true);
    setFlag(context, kHiddenWhenInvisible, true);
}

AndroidGameRuntime::ScopedHiddenSubjectFlags::~ScopedHiddenSubjectFlags() {
    if (!context) return;
    setFlag(context, kHiddenWhenInvisible, hiddenWhenInvisible);
    setFlag(context, kInvisible, invisible);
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
    auto const gameType = readComponent<int32_t>(actorAddr, kActorGameTypeComponentId);
    return gameType && *gameType == kGameTypeSpectator;
}

bool AndroidGameRuntime::isActorFilteredOut(void const* actor) const noexcept {
    if (!isSanePtr(actor)) return false;
    bool const filtersActors = mEntityVisibilityFiltersActors.load(std::memory_order_acquire);
    bool const hasHiddenId   = mExportHiddenUniqueId.load(std::memory_order_acquire) != 0
                          || mExportHiddenRuntimeId.load(std::memory_order_acquire) != 0
                          || mFollowedHiddenUniqueId.load(std::memory_order_acquire) != 0
                          || mFollowedHiddenRuntimeId.load(std::memory_order_acquire) != 0;
    if (!filtersActors && !hasHiddenId) {
        return false;
    }
    auto const subject      = hasHiddenId ? hiddenSubject() : HiddenIdentity{};
    bool const hideSubjects = (subject.uniqueId || subject.runtimeId) && isSubjectHidingInstalled()
                           && core::replay::shouldHideReplaySubjectInPass(mInFirstPersonHandPass);
    if (!hideSubjects && !filtersActors) {
        return false;
    }
    bool const hudActive = visuals::isReplayHudContextActive();
    if (!hideSubjects && !hudActive) {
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

    std::optional<int64_t> uniqueId;
    if (hideSubjects && subject.runtimeId) {
        auto const runtimeId = readComponent<uint64_t>(actorAddr, kRuntimeIdComponentId);
        if (runtimeId == subject.runtimeId) return true;
    }
    bool const probedUniqueId = hideSubjects && subject.uniqueId;
    if (probedUniqueId) {
        uniqueId = readComponent<int64_t>(actorAddr, kActorUniqueIdComponentId);
        if (uniqueId == subject.uniqueId) return true;
    }
    if (!hudActive || !mEntityVisibilityFiltersActors.load(std::memory_order_acquire)) {
        return false;
    }
    std::shared_lock lock(mEntityVisibilityMutex);
    auto const&      s = mEntityVisibility;

    if (!s.hiddenUniqueIds.empty()) {
        if (!probedUniqueId) uniqueId = readComponent<int64_t>(actorAddr, kActorUniqueIdComponentId);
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

    auto const typeOpt = readComponent<uint32_t>(actorAddr, kActorTypeComponentId);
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

namespace {
struct ActorRenderDispatcherSample {
    uint64_t session{};
    void*    dispatcher{};
};
std::mutex                  gActorRenderDispatcherMutex;
ActorRenderDispatcherSample gActorRenderDispatcherSample{};

void recordActorRenderDispatcher(void* self, bool stopping, bool inWorld, uint64_t session) noexcept {
    if (!inWorld) {
        std::lock_guard<std::mutex> lock(gActorRenderDispatcherMutex);
        gActorRenderDispatcherSample = {};
        return;
    }
    if (!stopping && isSanePtr(self) && session != 0) {
        std::lock_guard<std::mutex> lock(gActorRenderDispatcherMutex);
        gActorRenderDispatcherSample = {session, self};
    }
}
} // namespace

void* detail::cachedActorRenderDispatcher(uint64_t session) noexcept {
    if (session == 0) return nullptr;
    std::lock_guard<std::mutex> lock(gActorRenderDispatcherMutex);
    return gActorRenderDispatcherSample.session == session ? gActorRenderDispatcherSample.dispatcher : nullptr;
}

namespace detail {
bool tryBeginLevelSimUnpause(
    void* level, AndroidGameAnchors const& a, void (**outSetter)(void*, bool)
) noexcept;
} // namespace detail

namespace {
struct PausedActorInitKey {
    uintptr_t actor{};
    int64_t   uniqueId{};
    bool operator==(PausedActorInitKey const&) const = default;
};

struct PausedActorInitKeyHash {
    size_t operator()(PausedActorInitKey const& k) const noexcept {
        return std::hash<uintptr_t>{}(k.actor)
             ^ (std::hash<int64_t>{}(k.uniqueId) * 0x9E3779B97F4A7C15ULL);
    }
};

class ScopedColdPausedActorInit {
public:
    ScopedColdPausedActorInit(
        AndroidGameRuntime const& rt,
        void*                     ci,
        void*                     actor,
        bool                      stopping,
        bool                      inWorld,
        uint64_t                  session
    ) noexcept {
        static thread_local uint64_t lastSession{};
        static thread_local uint64_t lastSeekGen{};
        static thread_local std::unordered_set<PausedActorInitKey, PausedActorInitKeyHash> pausedInitDone;

        if (!inWorld || stopping || !rt.isOnGameThread()) {
            if (!inWorld) {
                pausedInitDone.clear();
                lastSession = 0;
                lastSeekGen = 0;
            }
            return;
        }
        uint64_t const seekGen = core::replay::ReplayCameraController::previewSeekFinishCount();
        if (session != lastSession || seekGen != lastSeekGen) {
            pausedInitDone.clear();
            lastSession = session;
            lastSeekGen = seekGen;
        }
        if (!rt.isReplayIsolationActive() || !isSanePtr(actor)) return;
        auto const& a = rt.anchors();
        uintptr_t   vt{};
        if (!readActorMemory(mc::stripTag(actor), sizeof(vt), &vt)) return;
        vt = mc::stripTag(vt);
        bool const isLocalPlayer = a.vtableLocalPlayer != 0 && vt == mc::stripTag(a.vtableLocalPlayer);
        bool const isPlayer = vt != 0 && !isLocalPlayer
                           && ((a.vtableRemotePlayer != 0 && vt == mc::stripTag(a.vtableRemotePlayer))
                               || (a.vtablePlayer != 0 && vt == mc::stripTag(a.vtablePlayer)));
        if (!isPlayer) return;

        auto const addr = mc::stripTag(actor);
        int64_t    uid  = 0;
        (void)readComponent(addr, kActorUniqueIdComponentId, uid);
        PausedActorInitKey const key{addr, uid};
        if (pausedInitDone.contains(key)) return;
        if (pausedInitDone.size() > 512u) pausedInitDone.clear();
        pausedInitDone.insert(key);

        void* const level = clientLevel(ci, a);
        if (!level) return;
        if (detail::tryBeginLevelSimUnpause(level, a, &mSetter)) {
            mLevel = level;
        }
    }

    ~ScopedColdPausedActorInit() noexcept {
        if (mSetter && mLevel) mSetter(mLevel, true);
    }

    ScopedColdPausedActorInit(ScopedColdPausedActorInit const&)            = delete;
    ScopedColdPausedActorInit& operator=(ScopedColdPausedActorInit const&) = delete;

private:
    void* mLevel{};
    void (*mSetter)(void*, bool){};
};
} // namespace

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

    bool const     stopping = mStopping.load(std::memory_order_acquire);
    bool const     inWorld  = isInWorld();
    uint64_t const session  = inWorld ? worldSessionId() : 0;
    recordActorRenderDispatcher(self, stopping, inWorld, session);
    bool const     filt     = !stopping && isActorFilteredOut(actor);
    if (filt) {
        return;
    }

    ScopedColdPausedActorInit coldInit(
        *this, mClientInstance.load(std::memory_order_acquire), actor, stopping, inWorld, session
    );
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

    bool const     stopping = mStopping.load(std::memory_order_acquire);
    bool const     inWorld  = isInWorld();
    uint64_t const session  = inWorld ? worldSessionId() : 0;
    recordActorRenderDispatcher(self, stopping, inWorld, session);
    bool const     filt     = !stopping && isActorFilteredOut(actor);
    if (filt) {
        return;
    }

    ScopedColdPausedActorInit coldInit(
        *this, mClientInstance.load(std::memory_order_acquire), actor, stopping, inWorld, session
    );
    auto orig = reinterpret_cast<ActorRenderDispatcherRender5Fn>(loadOrigPtr(mOrigActorRenderDispatcherRender5));
    if (orig) {
        orig(self, ctx, actor, pos, rot, ignoreLighting);
    }
}

void AndroidGameRuntime::onActorRenderDispatcherRender3(void* self, void* ctx, void* actor, bool ignoreLighting) {
    DetourDepthGuard depthGuard(mActiveDetours);

    bool const stopping = mStopping.load(std::memory_order_acquire);
    bool const inWorld  = isInWorld();
    if (!stopping && isActorFilteredOut(actor)) {
        return;
    }

    ScopedColdPausedActorInit coldInit(
        *this, mClientInstance.load(std::memory_order_acquire), actor, stopping, inWorld, inWorld ? worldSessionId() : 0
    );
    auto orig = reinterpret_cast<ActorRenderDispatcherRender3Fn>(loadOrigPtr(mOrigActorRenderDispatcherRender3));
    if (orig) {
        orig(self, ctx, actor, ignoreLighting);
    }
}

} // namespace playback::platform::android
