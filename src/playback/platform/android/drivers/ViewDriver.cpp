#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/model/PacketIds.h"
#include "playback/core/protocol/PlayerNametagCodec.h"
#include "playback/core/replay/CameraSubjectPolicy.h"
#include "playback/core/replay/FollowedHudMirrorState.h"
#include "playback/core/replay/HandSimUnpauseGate.h"
#include "playback/core/replay/ObserverStateLease.h"
#include "playback/core/replay/RecordedHudDiversionPolicy.h"
#include "playback/core/replay/ReplayCameraController.h"
#include "playback/core/replay/ReplayEnvironmentState.h"
#include "playback/core/replay/ReplayHandPolicy.h"
#include "playback/core/replay/ReplayHotbarCache.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/exporting/ExportActivity.h"
#include "playback/platform/android/drivers/WorldInternal.h"
#include "playback/platform/android/input/AndroidInputBridge.h"
#include "playback/platform/android/mc/Context.h"
#include "playback/platform/android/mc/RuntimeInternal.h"
#include "playback/platform/android/renderer/AndroidEglOverlay.h"
#include "playback/platform/android/runtime/AndroidWeatherPin.h"
#include "playback/state/EditorContext.h"
#include "playback/visuals/ReplayHudGameType.h"
#include "playback/visuals/ReplayHudVisibility.h"
#include "playback/visuals/ReplayWorldEnvHooks.h"
#include <algorithm>
#include <android/log.h>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <utility>

namespace playback::platform::android::mc {
bool vacantReplaySlot(void* storage, uint32_t id, AndroidGameAnchors const& a);
}

namespace playback::platform::android::detail {
bool parkObserverPose(void* ci, AndroidGameAnchors const& a, Vec3Data eye, float pitch, float yaw) noexcept;
bool readFreshCapturedSetupCamera(
    uint64_t sessionId,
    float&   outYaw,
    float&   outPitch,
    float&   outRoll,
    float&   outX,
    float&   outY,
    float&   outZ,
    bool&    outHasPos
) noexcept;

namespace {
thread_local std::optional<core::replay::ReplaySampleTime> gOverlayEntityTimeOverride;
} // namespace

void setOverlayEntityTimeOverride(std::optional<core::replay::ReplaySampleTime> const& entityTime) noexcept {
    gOverlayEntityTimeOverride = entityTime;
}

bool tryBeginLevelSimUnpause(
    void* level, AndroidGameAnchors const& a, void (**outSetter)(void*, bool)
) noexcept {
    if (!outSetter) return false;
    *outSetter = nullptr;
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    if (!isSanePtr(level) || !a.hasLevelSimPauseHooks()
        || a.levelSetSimPausedSlot + 1 >= a.levelSlotCount) return false;
    uintptr_t const vt = readField<uintptr_t>(level, 0);
    if (!isSaneAddr(vt)) return false;
    uintptr_t const strippedVt = mc::stripTag(vt);
    struct CachedAccessors {
        uintptr_t vtable{};
        int       slot{-1};
        uintptr_t setFn{};
        uintptr_t getFn{};
    };
    static thread_local CachedAccessors cached{};
    if (cached.vtable != strippedVt || cached.slot != a.levelSetSimPausedSlot) {
        auto const setFn = mc::stripTag(readField<uintptr_t>(
            reinterpret_cast<void const*>(strippedVt), static_cast<size_t>(a.levelSetSimPausedSlot) * 8));
        auto const getFn = mc::stripTag(readField<uintptr_t>(
            reinterpret_cast<void const*>(strippedVt), static_cast<size_t>(a.levelSetSimPausedSlot + 1) * 8));
        if (!isCodePtrInImage(setFn, a) || !isCodePtrInImage(getFn, a)) return false;
        uint32_t setInsn[2]{}, getInsn[2]{};
        if (!readProcessMemory(setFn, sizeof(setInsn), setInsn)
            || !readProcessMemory(getFn, sizeof(getInsn), getInsn)) return false;
        constexpr uint32_t kRet = 0xD65F03C0u;
        // STRB w1, [x0, #imm12]; RET  and  LDRB w0, [x0, #imm12]; RET on the same byte offset.
        if (setInsn[1] != kRet || getInsn[1] != kRet) return false;
        if ((setInsn[0] & 0xFFC003FFu) != 0x39000001u || (getInsn[0] & 0xFFC003FFu) != 0x39400000u) return false;
        if (((setInsn[0] >> 10) & 0xFFFu) != ((getInsn[0] >> 10) & 0xFFFu)) return false;
        cached = {strippedVt, a.levelSetSimPausedSlot, setFn, getFn};
    }
    auto const getter = reinterpret_cast<bool (*)(void const*)>(cached.getFn);
    if (!getter(level)) return false;
    auto const setter = reinterpret_cast<void (*)(void*, bool)>(cached.setFn);
    setter(level, false);
    *outSetter = setter;
    return true;
#else
    (void)level;
    (void)a;
    return false;
#endif
}

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
// Only the owner of ItemInHandRenderer::tick may publish its receiver, after the native tick.
struct HandRendererSample {
    void* renderer{};
    uint64_t session{}, tick{};
    int64_t stamp{};
};
static thread_local HandRendererSample handRenderer;

void observeHandRendererTick(void* renderer) noexcept {
    auto& rt = AndroidGameRuntime::instance();
    handRenderer = {};
    auto const off = rt.anchors().itemInHandLastTimeOff;
    int64_t stamp{};
    if (off < 0 || rt.isStopping() || !rt.isOnGameThread() || !rt.isInWorld() || !isSanePtr(renderer)
        || !readProcessMemory(mc::stripTag(renderer) + off, sizeof(stamp), &stamp)) return;
    handRenderer = {renderer, rt.worldSessionId(), game::activeContext().clientTick.load(), stamp};
}
#endif
} // namespace playback::platform::android::detail

namespace playback::game {
using platform::android::detail::liveWeather;
using platform::android::detail::observerBindingsReady;
using platform::android::detail::presentationHooks;
using platform::android::detail::readField;
void cancelObserverTeleport(Context& c);
namespace {
using namespace platform::android::detail;
using Anchors = platform::android::AndroidGameAnchors;

void reportObserverCancellation(std::function<void(Status)> const& done) {
    if (!done) return;
    try {
        done(failure(ErrorCode::Cancelled, "setServerObserverFeet", "Observer request cancelled"));
    } catch (...) {}
}

void* checkedPointer(uintptr_t address) {
    auto ptr = reinterpret_cast<void*>(mc::stripTag(address));
    return isSanePtr(ptr) ? ptr : nullptr;
}

void* actorComponent(void* actor, int32_t offset) {
    auto base = checkedPointer(reinterpret_cast<uintptr_t>(actor));
    return base && offset >= 0 ? checkedPointer(readField<uintptr_t>(base, offset)) : nullptr;
}

bool readComponentMemory(uintptr_t address, size_t size, void* out) {
    auto ptr = checkedPointer(address);
    return ptr && readProcessMemory(reinterpret_cast<uintptr_t>(ptr), size, out);
}

bool matches(void* object, uintptr_t table) {
    return isSanePtr(object) && isSaneAddr(table)
        && mc::stripTag(readField<uintptr_t>(object, 0)) == mc::stripTag(table);
}

void* localPlayer(Context& c, Anchors const& a) {
    auto ci = c.clientInstance.load();
    if (!isSanePtr(ci) || !isCodePtrInImage(a.ciGetLocalPlayerVa, a)) return nullptr;
    auto player = reinterpret_cast<CiGetLocalPlayerFn>(mc::stripTag(a.ciGetLocalPlayerVa))(ci);
    return matches(player, a.vtableLocalPlayer) ? player : nullptr;
}

bool playerSleeping(void* player, Anchors const& a) {
    if (!isSanePtr(player)) return false;
    // As in actorOnGround, stop after sparse membership: empty tags have no dense payload.
    constexpr auto id = fnv1a32("PlayerIsSleepingFlagComponent");
    bool entityIdRead = false, matched = false, slotRead = false;
    auto reader = [&](uintptr_t address, size_t bytes, void* out) {
        if (slotRead) {
            if (bytes != sizeof(uint64_t)) return false;
            *static_cast<uint64_t*>(out) = 0;
            return true;
        }
        if (!readComponentMemory(address, bytes, out)) return false;
        if (bytes == sizeof(uint32_t)) {
            if (!entityIdRead) entityIdRead = true;
            else if (matched) slotRead = true;
            else matched = *static_cast<uint32_t*>(out) == id;
        }
        return true;
    };
    uint8_t unused{};
    auto const result = platform::android::probeEntityComponentBytes(
        reader, mc::stripTag(reinterpret_cast<uintptr_t>(player)), id, 1, 0, &unused, 1
    );
    if (slotRead && result.stage == platform::android::ProbeStage::denseNull) return true;
    if (!isCodePtrInImage(a.entityGetStatusFlagVa, a)) return false;
    void* const ctx = static_cast<std::byte*>(player) + sizeof(void*);
    if (!isSanePtr(ctx)) return false;
    using GetFlag = bool (*)(void const*, int);
    return reinterpret_cast<GetFlag>(mc::stripTag(a.entityGetStatusFlagVa))(
        ctx, static_cast<int>(core::protocol::kActorFlagSleeping)
    );
}

void* subjectPlayer(void* level, ObserverState const& o, Anchors const& a) {
    if (!isSanePtr(level) || (o.subjectActorId && (!*o.subjectActorId || *o.subjectActorId == -1))
        || o.followedRuntimeId == UINT64_MAX)
        return nullptr;
    void* subject{};
    if (o.subjectActorId) {
        auto fetch = resolveInstanceVtableFn(level, a.levelFetchEntitySlot, a.levelFetchEntityVa, a);
        if (!fetch) return nullptr;
        subject = reinterpret_cast<void* (*)(void*, int64_t, bool)>(fetch)(level, *o.subjectActorId, false);
        if (!isSanePtr(subject)) return nullptr;
    }
    if (o.followedRuntimeId) {
        auto get = resolveInstanceVtableFn(level, a.levelGetRuntimeEntitySlot, a.levelGetRuntimeEntityVa, a);
        if (!get) return nullptr;
        auto target = reinterpret_cast<void* (*)(void*, uint64_t, bool)>(get)(level, o.followedRuntimeId, false);
        if (!isSanePtr(target) || (o.subjectActorId && subject != target)) return nullptr;
        subject = target;
    }
    return matches(subject, a.vtableRemotePlayer) || matches(subject, a.vtablePlayer) ? subject : nullptr;
}

void* playerField(void* player, uintptr_t getter, int32_t offset, Anchors const& a) {
    if (offset < 0) return nullptr;
    auto ptr = readField<void*>(player, offset);
    if (!isSanePtr(ptr)) return nullptr;
    if (isCodePtrInImage(getter, a) && reinterpret_cast<void* (*)(void*)>(mc::stripTag(getter))(player) != ptr)
        return nullptr;
    return ptr;
}

// Player owns the SerializedSkinRef; its implementation has a libc++ shared control block.
bool retainSkin(void* player, Anchors const& a, ScopedMcSharedPtr& saved) {
    auto ref = playerField(player, a.playerGetSkinVa, a.playerSkinOff, a);
    if (!ref) return false;
    auto ptr     = readField<void*>(ref, 0);
    auto control = readField<void*>(ref, sizeof(void*));
    if (!isSanePtr(ptr) || !isSanePtr(control) || !isValidVtable(readField<uintptr_t>(control, 0), a)) return false;
    auto* owners = reinterpret_cast<int64_t*>(static_cast<uint8_t*>(control) + 8);
    __atomic_add_fetch(owners, int64_t{1}, __ATOMIC_RELAXED);
    saved.sp.ptr   = ptr;
    saved.sp.cntrl = control;
    return true;
}

int readClientSubId(void const* player, Anchors const& a) noexcept {
    if (!isSanePtr(player) || a.playerClientSubIdOff < 0) return 0;
    uint8_t    value = 0;
    auto const base  = mc::stripTag(reinterpret_cast<uintptr_t>(player));
    if (!isSaneAddr(base)
        || !readProcessMemory(base + static_cast<size_t>(a.playerClientSubIdOff), sizeof(value), &value))
        return 0;
    return static_cast<int>(value);
}

struct FirstPersonAnimInvalidationKey {
    WorldGuard guard{};
    uintptr_t  player{};
    uintptr_t  subject{};
    uintptr_t  skin{};
    uint64_t   resetToken{};

    bool operator==(FirstPersonAnimInvalidationKey const&) const noexcept = default;
};

thread_local std::optional<FirstPersonAnimInvalidationKey> lastFirstPersonAnimInvalidation;

std::pair<int, int> invalidateFirstPersonChildAnims(void* player, Anchors const& a) {
    if (!a.hasAnimCompInvalidateAnchors() || !isSanePtr(player) || !matches(player, a.vtableLocalPlayer)) {
        return {};
    }
    if (a.actorGetAnimCompSlotOff < 0 || a.animCompChildrenOff < 0
        || a.animCompChildStride <= 0 || a.animCompChildPtrOff < 0) {
        return {};
    }
    uintptr_t vptr{};
    uintptr_t getAnimFn{};
    if (!readProcessMemory(mc::stripTag(player), sizeof(vptr), &vptr) || !isSaneAddr(vptr)
        || !readProcessMemory(
            mc::stripTag(vptr) + static_cast<size_t>(a.actorGetAnimCompSlotOff), sizeof(getAnimFn), &getAnimFn
        )
        || !isCodePtrInImage(getAnimFn, a)) {
        return {};
    }
    auto const getAnim = reinterpret_cast<void* (*)(void*)>(mc::stripTag(getAnimFn));
    auto const setAnimFlagFn = isCodePtrInImage(a.playerSetFirstPersonAnimFlagVa, a)
        ? reinterpret_cast<void (*)(void*, bool)>(mc::stripTag(a.playerSetFirstPersonAnimFlagVa))
        : nullptr;
    auto const hasAnimFlagOff = !setAnimFlagFn && a.playerFirstPersonAnimFlagOff >= 0;
    auto const canToggleAnimFlag = (setAnimFlagFn != nullptr) || hasAnimFlagOff;
    auto const setAnimFlag = [&](bool want) {
        if (setAnimFlagFn) {
            setAnimFlagFn(player, want);
        } else if (hasAnimFlagOff) {
            uint8_t cur{};
            if (readProcessMemory(
                    mc::stripTag(player) + static_cast<size_t>(a.playerFirstPersonAnimFlagOff), sizeof(cur), &cur
                )) {
                uint8_t const v = want ? uint8_t{1} : uint8_t{0};
                writeField(reinterpret_cast<void*>(mc::stripTag(player)), a.playerFirstPersonAnimFlagOff, v);
            }
        }
    };
    auto const invalidateFn = isCodePtrInImage(a.animCompInvalidateVa, a)
        ? reinterpret_cast<void (*)(void*)>(mc::stripTag(a.animCompInvalidateVa))
        : nullptr;
    struct Vec {
        uintptr_t begin{};
        uintptr_t end{};
    };
    size_t const stride = static_cast<size_t>(a.animCompChildStride);
    size_t const ptrOff = static_cast<size_t>(a.animCompChildPtrOff);

    auto invalidateRoot = [&](void* rootAnim) -> int {
        if (!isSanePtr(rootAnim)) return 0;
        Vec vec{};
        if (!readProcessMemory(
                mc::stripTag(rootAnim) + static_cast<size_t>(a.animCompChildrenOff), sizeof(vec), &vec
            )) {
            return 0;
        }
        auto const begin = mc::stripTag(vec.begin);
        auto const end = mc::stripTag(vec.end);
        if (begin == 0 || end < begin) return 0;
        size_t const bytes = end - begin;
        if (bytes == 0 || (bytes % stride) != 0 || bytes / stride > 32) return 0;

        size_t const count = bytes / stride;
        int invalidated = 0;
        for (size_t i = 0; i < count; ++i) {
            uintptr_t childAddr{};
            if (!readProcessMemory(begin + i * stride + ptrOff, sizeof(childAddr), &childAddr)) continue;
            void* const childPtr = checkedPointer(childAddr);
            if (!childPtr) continue;
            if (invalidateFn) {
                uint8_t probe{};
                if (readProcessMemory(mc::stripTag(childPtr), sizeof(probe), &probe)) {
                    invalidateFn(childPtr);
                    ++invalidated;
                }
            } else if (a.animCompStampOff >= 0) {
                uint64_t cur{};
                if (readProcessMemory(
                        mc::stripTag(childPtr) + static_cast<size_t>(a.animCompStampOff), sizeof(cur), &cur
                    )) {
                    writeField(childPtr, a.animCompStampOff, uint64_t{0});
                    ++invalidated;
                }
            }
        }
        return invalidated;
    };

    int g0Count = 0;
    int g5Count = 0;
    uintptr_t seenRoot = 0;
    if (canToggleAnimFlag) setAnimFlag(false);
    void* const root0 = getAnim(player);
    if (isSanePtr(root0)) {
        seenRoot = mc::stripTag(root0);
        g0Count = invalidateRoot(root0);
    }
    if (canToggleAnimFlag) {
        setAnimFlag(true);
        void* const root5 = getAnim(player);
        setAnimFlag(false);
        if (isSanePtr(root5) && mc::stripTag(root5) != seenRoot) {
            g5Count = invalidateRoot(root5);
        }
    }
    return {g0Count, g5Count};
}

void applySkin(void* player, Anchors const& a, ScopedMcSharedPtr const& skin) {
    using Update = void (*)(void*, Runtime::RawSharedPtr const&, int);
    reinterpret_cast<Update>(mc::stripTag(a.playerUpdateSkinVa))(player, skin.sp, readClientSubId(player, a));
    invalidateFirstPersonChildAnims(player, a);
    lastFirstPersonAnimInvalidation.reset();
}

struct InventoryView {
    void *player{}, *supplies{}, *container{};
    void const* (*get)(void*, int){};
    void (*setItem)(void*, int, void const*){};
    void (*setCarried)(void*, void const*){};
    void (*setOffhand)(void*, void const*){};
    void (*setArmor)(void*, int, void const*){};
    void (*setMode)(void*, int){};
    int selected{}, mode{};

    bool resolve(void* p, Anchors const& a) {
        if (!isSanePtr(p)) return false;
        player   = p;
        supplies = playerField(p, a.playerGetSuppliesVa, a.playerSuppliesOff, a);
        if (!supplies) return false;
        container = readField<void*>(supplies, a.playerInventoryContainerOff);
        if (!matches(container, a.vtableInventory)) return false;
        get     = reinterpret_cast<decltype(get)>(resolveInstanceVtableFn(container, a.inventoryGetItemSlot, 0, a));
        setItem = reinterpret_cast<decltype(setItem)>(
            resolveInstanceVtableFn(container, a.inventorySetItemSlot, 0, a)
        );
        // LocalPlayer's override enforces forced game types and sends a packet. Use Player's entry directly.
        uintptr_t modeFn{};
        if (a.playerSetGameTypeSlot >= 0 && a.playerSetGameTypeSlot < a.playerSlotCount
            && isValidVtable(a.vtablePlayer, a)) {
            auto const table  = reinterpret_cast<void const*>(mc::stripTag(a.vtablePlayer));
            auto const offset = static_cast<size_t>(a.playerSetGameTypeSlot) * sizeof(uintptr_t);
            modeFn            = mc::stripTag(readField<uintptr_t>(table, offset));
        }
        if (isCodePtrInImage(modeFn, a)) setMode = reinterpret_cast<decltype(setMode)>(modeFn);
        setCarried = reinterpret_cast<decltype(setCarried)>(
            resolveInstanceVtableFn(p, a.actorSetCarriedItemSlot, a.actorSetCarriedItemVa, a)
        );
        if (a.actorSetOffhandSlotSlot >= 0 && isCodePtrInImage(a.actorSetOffhandSlotVa, a))
            setOffhand = reinterpret_cast<decltype(setOffhand)>(
                resolveInstanceVtableFn(p, a.actorSetOffhandSlotSlot, a.actorSetOffhandSlotVa, a)
            );
        if (a.actorSetArmorSlot >= 0 && isCodePtrInImage(a.actorSetArmorVa, a))
            setArmor = reinterpret_cast<decltype(setArmor)>(
                resolveInstanceVtableFn(p, a.actorSetArmorSlot, a.actorSetArmorVa, a)
            );
        selected = readField<int>(supplies, a.playerInventorySelectedOff);
        mode     = reinterpret_cast<int (*)(void*)>(mc::stripTag(a.playerGetGameTypeVa))(p);
        return get && selected >= 0 && selected < 9;
    }
    bool syncSelection(
        Anchors const& a, core::replay::RecorderHotbarOverride& selection, std::optional<int> slot,
        bool restoreWhenUnset = true
    ) const {
        auto current = [&] { return readField<int>(supplies, a.playerInventorySelectedOff); };
        return selection.sync(
            current(),
            slot,
            [&](int target) {
                if (!isCodePtrInImage(a.playerInventorySelectSlotVa, a)) return false;
                using Select    = bool (*)(void*, int, int8_t);
                auto selectSlot = reinterpret_cast<Select>(mc::stripTag(a.playerInventorySelectSlotVa));
                (void)selectSlot(supplies, target, 0);
                return current() == target;
            },
            restoreWhenUnset
        );
    }
};

std::optional<int> subjectMode(void* subject, Anchors const& a, bool recorder, bool hideHotbar) {
    int mode = reinterpret_cast<int (*)(void*)>(mc::stripTag(a.playerGetGameTypeVa))(subject);
    if (mode == 5) mode = core::protocol::resolvePlayerGameType(mode, replayDefaultGameType());
    if (!core::protocol::isExplicitPlayerGameType(mode)) mode = -1;
    return visuals::drivenReplayHudGameType(hideHotbar, mode, recorder);
}

int32_t subjectHandGameType(void* subject, Anchors const& a) {
    int const raw = reinterpret_cast<int (*)(void*)>(mc::stripTag(a.playerGetGameTypeVa))(subject);
    return core::replay::resolveHandPassGameType(raw, raw == 5 ? replayDefaultGameType() : -1);
}

namespace hudIds = core::protocol::PacketIds;
constexpr std::string_view airTag{"\x0a\0\0\0", 4};
using ArmorTags = std::array<McTagOwner, 4>;

struct CachedAirTag {
    void*     ptr{};
    uintptr_t vtable{};
    uintptr_t dtor{};
};

CachedAirTag& cachedAirTagState() noexcept {
    static CachedAirTag state{};
    return state;
}

void* cachedAirTagPtr() noexcept {
    return cachedAirTagState().ptr;
}

void noopTagDeleter(void*) {}

McTagOwner borrowAirTag(Anchors const& a) {
    auto const vtable = mc::stripTag(a.vtableCompoundTag);
    auto const dtor   = mc::stripTag(a.compoundTagDeletingDtorVa);
    auto&      state  = cachedAirTagState();
    if (state.ptr && state.vtable == vtable && state.dtor == dtor) {
        return {state.ptr, &noopTagDeleter};
    }
    auto fresh = readPersistentTag(a, airTag);
    if (!fresh) return {nullptr, nullptr};
    // Intentionally leak one empty CompoundTag (like nativeBaseline) so cached views never dangle at exit.
    state = {fresh.release(), vtable, dtor};
    return {state.ptr, &noopTagDeleter};
}

struct ItemStackHeader {
    std::array<uint8_t, 0x24> bytes{};
    bool                      valid{};
    bool                      isAir{};
    bool                      hasUserData{};

    bool canCache() const noexcept { return valid && !hasUserData; }

    bool operator==(ItemStackHeader const& other) const noexcept {
        if (valid != other.valid || isAir != other.isAir || hasUserData != other.hasUserData) return false;
        if (!valid || hasUserData) return false;
        if (isAir) return true;
        // Verified across 1.26.10.4-1.26.66.1: mItem (+0x08), mUserData (+0x10), mBlock (+0x18),
        // mAuxValue (+0x20), mCount (+0x22), mValid (+0x23). Cache hits require mUserData == nullptr
        // so in-place NBT mutations cannot alias a stale fingerprint.
        return std::memcmp(bytes.data() + 0x08, other.bytes.data() + 0x08, 0x24 - 0x08) == 0;
    }
};

ItemStackHeader readItemStackHeader(void const* item) noexcept {
    ItemStackHeader out{};
    if (!isSanePtr(item)) return out;
    auto const addr = mc::stripTag(reinterpret_cast<uintptr_t>(item));
    if (!isSaneAddr(addr) || !readProcessMemory(addr, out.bytes.size(), out.bytes.data())) return out;
    out.valid = true;
    void*   itemPtr  = nullptr;
    void*   userData = nullptr;
    uint8_t count    = out.bytes[0x22];
    uint8_t stackOk  = out.bytes[0x23];
    std::memcpy(&itemPtr, out.bytes.data() + 0x08, sizeof(itemPtr));
    std::memcpy(&userData, out.bytes.data() + 0x10, sizeof(userData));
    out.hasUserData = (userData != nullptr);
    out.isAir       = !stackOk || (!itemPtr && !count);
    return out;
}

std::optional<bool> tryIsStackNull(void const* item, Anchors const& a) noexcept;

McTagOwner saveStack(void const* item, Anchors const& a) {
    auto destroy      = reinterpret_cast<McDestructor>(mc::stripTag(a.compoundTagDeletingDtorVa));
    auto const isNull = tryIsStackNull(item, a);
    if (!isNull) return {nullptr, destroy};
    // World.cpp uses an empty compound for air; native save requires a live stack.
    try {
        if (*isNull) return borrowAirTag(a);
        if (!isCodePtrInImage(a.itemStackBaseSaveVa, a)) return {nullptr, destroy};
        using Save              = McCompoundTagSret (*)(void const*, uint8_t const*);
        constexpr uint8_t clone = 2;
        auto tag = reinterpret_cast<Save>(mc::stripTag(a.itemStackBaseSaveVa))(item, &clone);
        return {isSanePtr(tag.ptr) ? tag.ptr : nullptr, destroy};
    } catch (...) {
        return {nullptr, destroy};
    }
}

struct NativeStack {
    McItemStackSret stack;
    McTagOwner destroy;

    NativeStack(Anchors const& a, McTagOwner const& tag)
    : stack(reinterpret_cast<McItemStackSret (*)(void const*)>(mc::stripTag(a.itemStackFromTagVa))(tag.get())),
      destroy(stack.bytes, reinterpret_cast<McDestructor>(mc::stripTag(a.itemStackDtorVa))) {}
    NativeStack(NativeStack const&) = delete;
    NativeStack& operator=(NativeStack const&) = delete;
};

uint64_t actorRuntimeId(void* actor) {
    uint64_t id{};
    auto base = checkedPointer(reinterpret_cast<uintptr_t>(actor));
    if (!base) return 0;
    auto probe = platform::android::probeEntityComponentBytes(
        readComponentMemory, reinterpret_cast<uintptr_t>(base), platform::android::kRuntimeIdComponentId,
        sizeof(id), 0, &id, sizeof(id)
    );
    return probe.stage == platform::android::ProbeStage::ok ? id : 0;
}

core::replay::ObserverOwnerIdentity makeObserverOwner(Context const& c, void const* player, uint64_t runtimeId) {
    if (!c.presentationGuard) return {};
    auto const& guard = *c.presentationGuard;
    return {guard.sessionId, guard.dimensionId, runtimeId, mc::stripTag(player)};
}

// The caller holds the observation lock. For animation, compare just the item bytes;
// native stack decoding needs the entire packet, even when the item is explicit air.
template <class Extract>
std::string_view handPacket(
    core::protocol::ActorEquipmentCache const& items, uint64_t id, bool offhand, Extract extract
) {
    constexpr auto equipment = core::protocol::PacketIds::PlayerEquipment;
    uint8_t const  container = offhand ? 119 : 0;
    auto read = [&](uint16_t key) -> std::string_view {
        auto it = items.find({key, id});
        if (it == items.end() || it->second.payload.empty() || it->second.payload.back() != container) return {};
        return extract(it->second.payload, container);
    };
    auto const primary = read(equipment);
    auto const cached  = offhand && primary.empty() ? read(equipment | 0x8000u) : std::string_view{};
    using Source = core::replay::ReplayHandPacketSource;
    switch (core::replay::resolveReplayHandPacketSource(offhand, !primary.empty(), !cached.empty())) {
    case Source::Primary: return primary;
    case Source::OffhandCache: return cached;
    case Source::Missing: return {};
    }
    return {};
}

// Session-matched equipment observation fallback (including explicit air) when no live
// getter is used; never hold the observation lock during native decoding.
std::optional<McTagOwner>
observedHand(Context& c, void* actor, Anchors const& a, bool offhand, uint64_t knownId = 0) {
    constexpr auto equipment = core::protocol::PacketIds::PlayerEquipment;
    auto const     guard     = currentGuard(c);
    auto const     id        = knownId ? knownId : actorRuntimeId(actor);
    if (!id) return std::nullopt;
    std::string payload;
    {
        std::lock_guard lock(c.mutex);
        if (c.observed.session != guard.sessionId) return std::nullopt;
        payload = handPacket(c.observed.equipment, id, offhand, [](std::string_view packet, uint8_t) {
            return packet;
        });
        if (payload.empty()) return std::nullopt;
    }
    auto decoded = world::readPersistentUpdates(c, guard, equipment, payload);
    if (errorOf(decoded)) return std::nullopt;
    auto const& items = std::get<0>(decoded).items;
    using Slot        = core::format::PersistentItemSlotKind;
    if (items.size() != 1 || items.front().actorRuntimeId != id
        || items.front().slot != (offhand ? Slot::Offhand : Slot::MainHand))
        return std::nullopt;
    auto const& item = items.front();
    auto        tag  = item.wasNonEmpty ? readPersistentTag(a, item.itemNbt) : borrowAirTag(a);
    if (!tag) return std::nullopt;
    return tag;
}

std::optional<McTagOwner> observedOffhand(Context& c, void* actor, Anchors const& a, uint64_t knownId = 0) {
    return observedHand(c, actor, a, true, knownId);
}

void applyOffhand(InventoryView const& local, Anchors const& a, McTagOwner const& tag) {
    NativeStack stack(a, tag);
    local.setOffhand(local.player, stack.stack.bytes);
}

std::optional<bool> tryIsStackNull(void const* item, Anchors const& a) noexcept {
    if (!isSanePtr(item)) return std::nullopt;
    auto const addr = mc::stripTag(reinterpret_cast<uintptr_t>(item));
    uint8_t    valid = 0;
    if (!isSaneAddr(addr) || !readProcessMemory(addr + 0x23, sizeof(valid), &valid)) return std::nullopt;
    if (isCodePtrInImage(a.itemStackIsNullVa, a))
        return reinterpret_cast<bool (*)(void const*)>(mc::stripTag(a.itemStackIsNullVa))(item);
    void*   itemPtr = nullptr;
    uint8_t count   = 0;
    if (!readProcessMemory(addr + 0x08, sizeof(itemPtr), &itemPtr)
        || !readProcessMemory(addr + 0x22, sizeof(count), &count))
        return std::nullopt;
    return !valid || (!itemPtr && !count);
}

void logObserverWarnThrottled(char const* scope, char const* reason, int slot = -1) noexcept {
    static thread_local std::chrono::steady_clock::time_point nextWarning{};
    static thread_local char const* lastScope{};
    static thread_local char const* lastReason{};
    static thread_local int         lastSlot{-2};
    auto const now = std::chrono::steady_clock::now();
    if (now < nextWarning) {
        if (scope == lastScope && reason == lastReason && slot == lastSlot) return;
        if (now + std::chrono::seconds(4) < nextWarning) return;
    }
    lastScope   = scope;
    lastReason  = reason;
    lastSlot    = slot;
    nextWarning = now + std::chrono::seconds(5);
    if (slot >= 0) {
        __android_log_print(ANDROID_LOG_WARN, "Playback", "%s (slot %d): %s", scope, slot, reason);
    } else {
        __android_log_print(ANDROID_LOG_WARN, "Playback", "%s: %s", scope, reason);
    }
}

bool canSerializeTag(Anchors const& a) {
    return isValidVtable(a.vtableCompoundTag, a)
        && (isCodePtrInImage(a.compoundTagWriteVa, a) || isCodePtrInImage(a.nbtIoWriteVa, a));
}

using ItemFingerprintKind = core::replay::HudItemFingerprintKind;
using ItemFingerprint     = core::replay::HudItemFingerprint;

inline bool sameItemFingerprint(ItemFingerprint const& left, ItemFingerprint const& right) noexcept {
    return core::replay::sameHudItemFingerprint(left, right);
}

ItemFingerprint fingerprintTag(McTagOwner const& tag, Anchors const& a) {
    if (!tag || !canSerializeTag(a)) return {ItemFingerprintKind::Unknown, {}};
    if (tag.get() == cachedAirTagPtr()) return {ItemFingerprintKind::Air, {}};
    std::string bytes;
    try {
        bytes = world::internal::saveCompound(runtime(), tag.get());
    } catch (...) {
        return {ItemFingerprintKind::Unknown, {}};
    }
    if (bytes.empty()) return {ItemFingerprintKind::Unknown, {}};
    if (bytes == airTag) return {ItemFingerprintKind::Air, {}};
    return {ItemFingerprintKind::ValidItem, std::move(bytes)};
}

struct SavedItemTag {
    McTagOwner          tag{nullptr, nullptr};
    std::string         bytes;
    ItemFingerprintKind kind{ItemFingerprintKind::Unknown};

    bool isAir() const noexcept { return kind == ItemFingerprintKind::Air; }
    bool isKnown() const noexcept { return kind != ItemFingerprintKind::Unknown; }
    ItemFingerprint fingerprint() const { return {kind, bytes}; }
};

bool makeAirIfNull(SavedItemTag& item, Anchors const& a) {
    if (item.tag) return true;
    if (!item.isAir()) return false;
    item.tag = borrowAirTag(a);
    return bool(item.tag);
}

SavedItemTag saveItemTag(void const* item, Anchors const& a) {
    auto const isNull = tryIsStackNull(item, a);
    if (!isNull) return {};
    if (*isNull) return {{nullptr, nullptr}, {}, ItemFingerprintKind::Air};
    auto tag = saveStack(item, a);
    if (!tag) return {};
    auto fp = fingerprintTag(tag, a);
    if (!fp.isKnown()) return {};
    return {std::move(tag), std::move(fp.bytes), fp.kind};
}

// Bumped on pause/seek/reset transitions so bare-hand pose refreshes cleanly and remote hotbar cache invalidates.
std::atomic<uint64_t> handSimUnpauseResetToken{1};

// MobEquipment exposes only the remote player's held item and slot. Retain observed slots by runtime id.
struct ReplayHotbar {
    std::array<SavedItemTag, core::replay::kHotbarSlotCount> items{};
    int                                                      selected{-1};
};

struct ReplayHotbarStore {
    core::replay::ReplayHotbarCache<ReplayHotbar> cache{};

    void syncEpoch(Context& c) {
        std::shared_ptr<core::replay::EntityRenderPoseStore const> store;
        {
            std::lock_guard lock(c.mutex);
            store = c.entityPoseSampler.store;
        }
        core::replay::ReplayHotbarCacheEpoch const epoch{
            .worldSessionId    = runtime().worldSessionId(),
            .seekGeneration    = core::replay::ReplayCameraController::previewSeekFinishCount(),
            .poseStoreToken    = mc::stripTag(store.get()),
            .lastCommittedTick = store ? store->lastCommittedTick() : -1,
            .resetToken        = handSimUnpauseResetToken.load(std::memory_order_acquire),
        };
        (void)cache.syncEpoch(epoch);
    }
    void clear() noexcept { cache.clear(); }
};

std::optional<ArmorTags>
observedArmor(Context& c, WorldGuard guard, uint64_t id, Anchors const& a, std::string_view payload) {
    auto decoded = world::readPersistentUpdates(c, guard, hudIds::MobArmorEquipment, payload);
    if (errorOf(decoded)) return std::nullopt;
    using Slot = core::format::PersistentItemSlotKind;
    std::array<std::string_view, 4> nbt{airTag, airTag, airTag, airTag};
    for (auto const& item : std::get<0>(decoded).items) {
        if (item.actorRuntimeId != id) return std::nullopt;
        if (item.slot < Slot::ArmorHead || item.slot > Slot::ArmorFeet) continue;
        auto slot = static_cast<size_t>(item.slot) - static_cast<size_t>(Slot::ArmorHead);
        if (item.wasNonEmpty) nbt[slot] = item.itemNbt;
    }
    auto makeTag = [&](std::string_view slotNbt) {
        return slotNbt == airTag ? borrowAirTag(a) : readPersistentTag(a, slotNbt);
    };
    ArmorTags tags{makeTag(nbt[0]), makeTag(nbt[1]), makeTag(nbt[2]), makeTag(nbt[3])};
    for (auto const& tag : tags)
        if (!tag) return std::nullopt;
    return tags;
}

std::optional<ArmorTags> captureLiveArmorBaseline(
    void* player, Anchors const& a,
    std::array<core::replay::HudSlotMirrorState, core::replay::kArmorSlotCount> const& armorState,
    int overrideSlot = -1, McTagOwner overrideTag = {nullptr, nullptr}, ItemFingerprint const& overrideFp = {},
    std::array<ItemFingerprint, core::replay::kArmorSlotCount>* outFps = nullptr
) {
    ArmorTags tags{
        McTagOwner{nullptr, nullptr},
        McTagOwner{nullptr, nullptr},
        McTagOwner{nullptr, nullptr},
        McTagOwner{nullptr, nullptr},
    };
    std::array<ItemFingerprint, core::replay::kArmorSlotCount> liveFps{};
    for (int i = 0; i < core::replay::kArmorSlotCount; ++i) {
        if (i == overrideSlot) {
            if (!overrideTag) return std::nullopt;
            liveFps[i] = overrideFp.isKnown() ? overrideFp : fingerprintTag(overrideTag, a);
            if (!liveFps[i].isKnown()) return std::nullopt;
            tags[i] = std::move(overrideTag);
            continue;
        }
        // Never fabricate an air baseline for an already-dirty slot or read mirrored live state as baseline.
        if (armorState[i].dirty) return std::nullopt;
        auto const* livePtr = mc::readActorArmorSlotItem(player, i, a);
        if (!livePtr) return std::nullopt;
        auto savedItem = saveItemTag(livePtr, a);
        if (!savedItem.isKnown() || !makeAirIfNull(savedItem, a)) return std::nullopt;
        liveFps[i] = savedItem.fingerprint();
        tags[i]    = std::move(savedItem.tag);
    }
    if (!core::replay::canCaptureBaselineArray(armorState, liveFps, overrideSlot, true)) return std::nullopt;
    if (outFps) *outFps = std::move(liveFps);
    return tags;
}

using core::protocol::ActorAir;

// Read raw DataItems: playerMetadata() also enables both nametag flags for snapshots.
struct SynchedItems {
    uintptr_t begin{}, end{}, capacity{};
    uint64_t masks[6]{};

    explicit SynchedItems(void* player) {
        auto base = checkedPointer(reinterpret_cast<uintptr_t>(player));
        if (!base) return;
        auto probe = platform::android::probeEntityComponentBytes(
            readComponentMemory, reinterpret_cast<uintptr_t>(base), fnv1a32("SynchedActorDataComponent"),
            sizeof(*this), 0, this, sizeof(*this)
        );
        begin = mc::stripTag(begin);
        end = mc::stripTag(end);
        capacity = mc::stripTag(capacity);
        if (probe.stage != platform::android::ProbeStage::ok || !checkedPointer(begin) || !checkedPointer(end)
            || !checkedPointer(capacity) || end < begin || capacity < end || (end - begin) % sizeof(uintptr_t))
            begin = 0;
    }

    template <class T>
    std::optional<T> read(uint16_t key) const {
        struct Entry {
            uintptr_t vtable;
            uint8_t type;
            uint16_t id;
            T value;
        } entry{};
        static_assert(offsetof(Entry, value) == (sizeof(T) == 8 ? 16 : 12));
        constexpr uint8_t type = sizeof(T) == 8 ? 7 : 1; // Long / Short
        uintptr_t ptr{};
        if (!begin || key >= (end - begin) / sizeof(ptr)
            || !readComponentMemory(begin + key * sizeof(ptr), sizeof(ptr), &ptr)
            || !readComponentMemory(ptr, sizeof(entry), &entry) || entry.id != key || entry.type != type) return {};
        return entry.value;
    }
};

std::optional<uint64_t> componentFlags(void* player) {
    auto base = checkedPointer(reinterpret_cast<uintptr_t>(player));
    if (!base) return {};
    uint64_t flags{};
    auto probe = platform::android::probeEntityComponentBytes(
        readComponentMemory, reinterpret_cast<uintptr_t>(base), fnv1a32("ActorDataFlagComponent"),
        sizeof(std::array<uint64_t, 3>), 0, &flags, sizeof(flags)
    );
    if (probe.stage != platform::android::ProbeStage::ok) return {};
    return flags;
}

// Replay injection bypasses inbound capture. Read the live state after native dispatch.
ActorAir liveAir(void* player) {
    SynchedItems items(player);
    ActorAir air{items.read<int16_t>(core::protocol::kActorDataKeyAirSupply),
                 items.read<int16_t>(core::protocol::kActorDataKeyAirSupplyMax)};
    auto flags = componentFlags(player);
    if (!flags) flags = items.read<uint64_t>(core::protocol::kActorDataKeyFlags);
    if (flags) air.breathing = (*flags & core::protocol::kActorFlagBreathingMask) != 0;
    return air;
}

struct AirMirror {
    ActorAir baseline, written;
    bool captured{};
    bool dirty{};
    std::optional<bool> duplicateType;
    uint64_t subject{};
    int drivenMode{};

    struct Diagnostic {
        WorldGuard guard;
        uint64_t localId, id;
        int mode;
        ActorAir before, target;
        bool applied;
        bool operator==(Diagnostic const&) const = default;
    };
    int writtenMode{};

    void capture(Context& c, void* player, uint64_t id) {
        if (captured) return; // Never promote a post-mode-change value to the original baseline.
        captured = true;
        auto guard = currentGuard(c);
        {
            std::lock_guard lock(c.mutex);
            auto it = c.observed.air.find(id);
            if (c.observed.session == guard.sessionId && it != c.observed.air.end()) baseline = it->second;
        }
        // The observer's actual pre-mode state takes priority over older inbound packets.
        baseline.merge(liveAir(player));
    }

    bool inject(Context& c, void* player, uint64_t id, ActorAir air) const {
        if (!duplicateType || !c.presentationGuard || currentGuard(c) != *c.presentationGuard
            || localPlayer(c, runtime().anchors()) != player || actorRuntimeId(player) != id) return false;
        std::optional<uint64_t> flags;
        if (air.breathing) {
            // Re-read even on restore: changing mode can change unrelated bits.
            flags = componentFlags(player);
            if (!flags) flags = SynchedItems(player).read<uint64_t>(core::protocol::kActorDataKeyFlags);
            if (!flags) return false;
        }
        auto wire = core::protocol::buildActorAirSetActorData(id, air, *duplicateType, flags);
        return runtime().injectPacketOnGameThread(hudIds::SetActorData, wire);
    }

    bool restore(Context& c, void* player, uint64_t id) {
        if (!dirty && written == ActorAir{}) return true;
        if (!dirty) {
            written = {};
            subject = 0;
            return true;
        }
        auto original = baseline;
        if (!written.breathing) original.breathing.reset();
        auto const live = liveAir(player);
        bool const differs = (original.airSupply && live.airSupply != original.airSupply)
                          || (original.airSupplyMax && live.airSupplyMax != original.airSupplyMax)
                          || (original.breathing && live.breathing != original.breathing);
        if (differs && !inject(c, player, id, original)) return false;
        written = {};
        subject = 0;
        dirty   = false;
        return true;
    }

    bool mirror(Context& c, void* player, uint64_t localId, void* target, uint64_t id) {
        auto guard = currentGuard(c);
        auto air = liveAir(target);
        {
            std::lock_guard lock(c.mutex);
            if (c.observed.session == guard.sessionId) {
                if (air != ActorAir{}) c.observed.air[id].merge(air);
                if (auto it = c.observed.air.find(id); it != c.observed.air.end()) air = it->second;
            }
        }
        bool const hasBaseline = baseline.airSupply && baseline.airSupplyMax;
        bool const ready = hasBaseline && air.airSupply && air.airSupplyMax;
        bool ok = true;
        auto desired = air;
        if (!baseline.breathing) desired.breathing.reset();
        // Release the previous subject's bit before following one with unknown breathing.
        if (!ready || (written.breathing && !desired.breathing)) ok = restore(c, player, localId);
        if (ready && ok && (subject != id || written != desired || writtenMode != drivenMode || drifted(player))) {
            if (!duplicateType) {
                try {
                    duplicateType = world::internal::duplicateDataItemType(runtime());
                } catch (world::internal::BadUpdate const&) {
                    ok = false;
                }
            }
            if (ok) {
                // Publish ownership before dispatch so a failed write can also be rolled back.
                bool const changedBaseline = (desired.airSupply && desired.airSupply != baseline.airSupply)
                                          || (desired.airSupplyMax && desired.airSupplyMax != baseline.airSupplyMax)
                                          || (desired.breathing && desired.breathing != baseline.breathing);
                subject = id;
                written = desired;
                writtenMode = drivenMode;
                if (!dirty && !changedBaseline && !drifted(player)) {
                    ok = true;
                } else {
                    dirty = true;
                    ok = inject(c, player, localId, desired);
                }
            }
        }
        // Keep diagnostics across failed apply/rollback retries. No native pointers or ownership here.
        static thread_local std::optional<Diagnostic> last;
        Diagnostic state{guard, localId, id, drivenMode, baseline, air, ready && ok};
        if (last != state) {
            auto text = [](auto v) { return v ? std::to_string(*v) : "?"; };
            __android_log_print(ANDROID_LOG_INFO, "Playback",
                "HUD air localId=%llu subjectId=%llu mode=%d localAirBefore=%s/%s subjectAir=%s/%s "
                "localBreathingBefore=%s subjectBreathing=%s applied=%d hasBaseline=%d",
                static_cast<unsigned long long>(localId), static_cast<unsigned long long>(id), drivenMode,
                text(baseline.airSupply).c_str(), text(baseline.airSupplyMax).c_str(),
                text(air.airSupply).c_str(), text(air.airSupplyMax).c_str(),
                text(baseline.breathing).c_str(), text(air.breathing).c_str(), state.applied, hasBaseline);
            last = state;
        }
        return ok;
    }

    bool drifted(void* player) const {
        auto live = liveAir(player);
        return (live.airSupply && live.airSupply != written.airSupply)
            || (live.airSupplyMax && live.airSupplyMax != written.airSupplyMax)
            || (written.breathing && live.breathing && live.breathing != written.breathing);
    }
};

using HudStep = core::replay::ObserverHudStep;
using EquipmentAction = core::replay::ObserverEquipmentAction;

// Keep armor and attribute packets from the same observation, across both HUD steps.
struct HudEquipment {
    WorldGuard  guard{};
    uint64_t    subjectId{};
    std::string attributes, ownAttributes;
};

struct SavedHud {
    struct CachedSlotHeader {
        uintptr_t       container{};
        ItemStackHeader header{};
        ItemFingerprint fp{};
    };

    AirMirror                                                airMirror;
    int                                                      mode{};
    core::replay::RecorderHotbarOverride                     selection;
    core::replay::FollowedHudMirrorState                     mirror{};
    std::array<SavedItemTag, core::replay::kHotbarSlotCount> savedHotbar{};
    std::array<CachedSlotHeader, core::replay::kHotbarSlotCount> liveHotbarCache{}, remoteHotbarCache{};
    std::optional<McTagOwner>                                offhand;
    std::optional<ArmorTags>                                 baselineArmor;
    std::string                                              baselineAttributes;
    std::string                                              lastArmorPayload, lastHudAttributesPayload;
    std::string                                              lastRawAttributesPayload;
    uint64_t                                                 lastRawAttributesLocalId{};
    uint64_t                                                 lastMainHandSession{}, lastMainHandSubjectId{};
    std::string                                              lastMainHandPayload;
    ItemFingerprint                                          lastMainHandFp{};
    bool                                                     attributesDirty{};
    bool                                                     hotbarWritable{true};
    bool                                                     armorWritable{true};
    uint64_t                                                 localId{}, attributeSubject{};

    void clearHotbarCaches() noexcept {
        liveHotbarCache       = {};
        remoteHotbarCache     = {};
        lastMainHandSession   = 0;
        lastMainHandSubjectId = 0;
        lastMainHandPayload.clear();
        lastMainHandFp = {};
    }

    char const* mirrorHotbar(
        Context& c, InventoryView const& local, void* subject, uint64_t knownSubjectId, Anchors const& a,
        ReplayHotbarStore& hotbars, std::optional<int> recordedHotbarSlot
    ) {
        hotbars.syncEpoch(c);
        if (!local.setItem) {
            hotbarWritable = false;
            logObserverWarnThrottled("mirrorHotbar", "hotbar setter unavailable");
            return nullptr;
        }
        hotbarWritable        = true;
        mirror.hotbarMirrored = true;
        uint64_t const subjectId = knownSubjectId ? knownSubjectId : (subject ? actorRuntimeId(subject) : 0);
        InventoryView  remote;
        bool const     hasRemote = subject && remote.resolve(subject, a) && remote.container != local.container;
        int const      remoteSlot = !recordedHotbarSlot && hasRemote ? remote.selected : -1;
        auto const     plan = core::replay::evaluateReplayHotbar(false, recordedHotbarSlot, remoteSlot);
        int const      selected = plan.selected;
        int const      liveSelected = readField<int>(local.supplies, a.playerInventorySelectedOff);
        if (!mirror.selection.dirty || liveSelected != mirror.selection.written) {
            mirror.selection.baseline    = liveSelected;
            mirror.selection.hasBaseline = core::replay::isValidHotbarSlot(liveSelected);
        }

        auto const guard = currentGuard(c);
        std::string mainHandPayload;
        if (subject && subjectId) {
            std::lock_guard lock(c.mutex);
            if (c.observed.session == guard.sessionId) {
                mainHandPayload = handPacket(c.observed.equipment, subjectId, false, [](std::string_view packet, uint8_t) {
                    return packet;
                });
            }
        }
        bool const hasObservedMainHand = !mainHandPayload.empty();
        bool const mainHandCacheHit = hasObservedMainHand && lastMainHandFp.isKnown()
                                   && lastMainHandSession == guard.sessionId
                                   && lastMainHandSubjectId == subjectId
                                   && lastMainHandPayload == mainHandPayload;
        std::optional<SavedItemTag> heldItem;
        bool                        heldDecoded = false;
        ItemFingerprint             heldFp      = mainHandCacheHit ? lastMainHandFp : ItemFingerprint{};
        auto ensureHeldDecoded = [&]() -> SavedItemTag* {
            if (!heldDecoded) {
                heldDecoded = true;
                if (hasObservedMainHand) {
                    auto decoded = world::readPersistentUpdates(
                        c, guard, core::protocol::PacketIds::PlayerEquipment, mainHandPayload
                    );
                    if (!errorOf(decoded)) {
                        auto const& items = std::get<0>(decoded).items;
                        using Slot        = core::format::PersistentItemSlotKind;
                        if (items.size() == 1 && items.front().actorRuntimeId == subjectId
                            && items.front().slot == Slot::MainHand) {
                            auto const& item = items.front();
                            auto tag = item.wasNonEmpty ? readPersistentTag(a, item.itemNbt) : borrowAirTag(a);
                            if (tag) {
                                auto fp               = fingerprintTag(tag, a);
                                heldFp                = fp;
                                heldItem              = SavedItemTag{std::move(tag), std::move(fp.bytes), fp.kind};
                                lastMainHandSession   = guard.sessionId;
                                lastMainHandSubjectId = subjectId;
                                lastMainHandPayload   = mainHandPayload;
                                lastMainHandFp        = heldFp;
                            }
                        }
                    }
                } else if (hasRemote) {
                    heldItem = saveItemTag(remote.get(remote.container, remote.selected), a);
                    if (heldItem) heldFp = heldItem->fingerprint();
                }
            }
            return heldItem ? &*heldItem : nullptr;
        };
        if (subject && !hasObservedMainHand && !heldFp.isKnown() && hasRemote) {
            (void)ensureHeldDecoded();
        } else if (subject && hasObservedMainHand && !mainHandCacheHit) {
            (void)ensureHeldDecoded();
        }

        auto const localContainerToken  = mc::stripTag(local.container);
        auto const remoteContainerToken = hasRemote ? mc::stripTag(remote.container) : 0;
        ReplayHotbar* hotbar = subjectId ? hotbars.cache.find(subjectId) : nullptr;
        for (int slot = 0; slot < core::replay::kHotbarSlotCount; ++slot) {
            auto const  index = static_cast<size_t>(slot);
            auto&       slotState = mirror.hotbar[index];
            void const* const livePtr = local.get(local.container, slot);
            auto const  liveHeader = readItemStackHeader(livePtr);
            auto&       liveCache  = liveHotbarCache[index];
            ItemFingerprint liveFp{};
            std::optional<SavedItemTag> live;
            if (liveHeader.canCache() && liveHeader.isAir) {
                liveFp    = {ItemFingerprintKind::Air, {}};
                liveCache = {localContainerToken, liveHeader, liveFp};
            } else if (liveHeader.canCache() && liveCache.container == localContainerToken
                       && liveCache.header == liveHeader && liveCache.fp.isKnown()) {
                liveFp = liveCache.fp;
            } else {
                live   = saveItemTag(livePtr, a);
                liveFp = live->fingerprint();
                if (liveHeader.canCache() && liveFp.isKnown()) liveCache = {localContainerToken, liveHeader, liveFp};
                else liveCache = {};
            }
            auto ensureLiveSaved = [&]() -> SavedItemTag& {
                if (!live) {
                    if (liveHeader.canCache() && liveHeader.isAir)
                        live.emplace(SavedItemTag{{nullptr, nullptr}, {}, ItemFingerprintKind::Air});
                    else live = saveItemTag(livePtr, a);
                }
                return *live;
            };

            bool const isSelected = (slot == selected);
            void const* remotePtr = nullptr;
            ItemStackHeader remoteHeader{};
            ItemFingerprint remoteFp{};
            std::optional<SavedItemTag> remoteItem;
            bool remoteEmpty = true;
            if (hasRemote && !isSelected) {
                remotePtr    = remote.get(remote.container, slot);
                remoteHeader = readItemStackHeader(remotePtr);
                auto& remoteCache = remoteHotbarCache[index];
                if (remoteHeader.canCache() && remoteHeader.isAir) {
                    remoteFp    = {ItemFingerprintKind::Air, {}};
                    remoteCache = {remoteContainerToken, remoteHeader, remoteFp};
                } else if (remoteHeader.canCache() && remoteCache.container == remoteContainerToken
                           && remoteCache.header == remoteHeader && remoteCache.fp.isKnown()) {
                    remoteFp = remoteCache.fp;
                } else {
                    remoteItem = saveItemTag(remotePtr, a);
                    remoteFp   = remoteItem->fingerprint();
                    if (remoteHeader.canCache() && remoteFp.isKnown())
                        remoteCache = {remoteContainerToken, remoteHeader, remoteFp};
                    else remoteCache = {};
                }
                remoteEmpty = remoteFp.isAir();
            }
            auto const src = core::replay::resolveReplayHotbarItemSource(isSelected, remoteEmpty, hotbar != nullptr);
            ItemFingerprint targetFp{};
            SavedItemTag  airFallback{{nullptr, nullptr}, {}, ItemFingerprintKind::Air};
            auto resolveTargetTag = [&]() -> SavedItemTag* {
                if (src == core::replay::ReplayHotbarItemSource::HeldItem) return ensureHeldDecoded();
                if (src == core::replay::ReplayHotbarItemSource::EquipmentCache) {
                    if (!hotbar) return nullptr;
                    return hotbar->items[index].tag ? &hotbar->items[index] : &airFallback;
                }
                if (!hasRemote) return nullptr;
                if (!remoteItem) {
                    if (remoteHeader.canCache() && remoteHeader.isAir)
                        remoteItem.emplace(SavedItemTag{{nullptr, nullptr}, {}, ItemFingerprintKind::Air});
                    else remoteItem = saveItemTag(remotePtr, a);
                }
                return &*remoteItem;
            };
            if (src == core::replay::ReplayHotbarItemSource::HeldItem) {
                if (!heldFp.isKnown() && !ensureHeldDecoded()) continue;
                targetFp = heldFp;
            } else if (src == core::replay::ReplayHotbarItemSource::EquipmentCache) {
                if (!hotbar) continue;
                targetFp = hotbar->items[index].tag ? hotbar->items[index].fingerprint() : airFallback.fingerprint();
            } else {
                if (!hasRemote) continue;
                targetFp = remoteFp;
            }
            if (!targetFp.isKnown()) continue;
            if (sameItemFingerprint(liveFp, targetFp)) {
                slotState.written = liveFp;
                continue;
            }
            if (!liveFp.isKnown()) continue;
            SavedItemTag* target = resolveTargetTag();
            if (!target || !target->isKnown()) continue;
            if (core::replay::shouldRefreshBaselineOnExternalChange(slotState, liveFp)) {
                auto& savedLive = ensureLiveSaved();
                if (!makeAirIfNull(savedLive, a)) {
                    logObserverWarnThrottled("mirrorHotbar", "hotbar baseline unavailable", slot);
                    continue;
                }
                savedHotbar[index]    = std::move(savedLive);
                slotState.baseline    = liveFp;
                slotState.hasBaseline = true;
            }
            if (!makeAirIfNull(*target, a)) {
                logObserverWarnThrottled("mirrorHotbar", "hotbar target unavailable", slot);
                continue;
            }
            NativeStack stack(a, target->tag);
            local.setItem(local.container, slot, stack.stack.bytes);
            liveCache = {};
            core::replay::recordSlotWrite(slotState, targetFp);
        }
        if (plan.cacheHeld && subjectId && heldFp.isKnown()) {
            auto&      bar     = hotbars.cache.getOrCreate(subjectId);
            auto const selIdx  = static_cast<size_t>(selected);
            bool const upToDate = bar.selected == selected && bar.items[selIdx].tag
                               && sameItemFingerprint(bar.items[selIdx].fingerprint(), heldFp);
            if (!upToDate) {
                if (auto* held = ensureHeldDecoded(); held && held->isKnown() && makeAirIfNull(*held, a)) {
                    bar.selected      = selected;
                    bar.items[selIdx] = std::move(*held);
                }
            }
        }
        if (liveSelected != selected) {
            if (!isCodePtrInImage(a.playerInventorySelectSlotVa, a)) {
                logObserverWarnThrottled("mirrorHotbar", "selectSlot unavailable");
            } else {
                using Select = bool (*)(void*, int, int8_t);
                (void)reinterpret_cast<Select>(mc::stripTag(a.playerInventorySelectSlotVa))(local.supplies, selected, 0);
                if (readField<int>(local.supplies, a.playerInventorySelectedOff) != selected) {
                    logObserverWarnThrottled("mirrorHotbar", "selection rejected");
                } else if (mirror.selection.hasBaseline) {
                    mirror.selection.written = selected;
                    mirror.selection.dirty   = true;
                }
            }
        }
        return nullptr;
    }

    bool restoreHotbar(InventoryView const& local, Anchors const& a) {
        clearHotbarCaches();
        if (!mirror.hotbarMirrored) return local.syncSelection(a, selection, std::nullopt);
        if (mirror.anyHotbarDirty() && !local.setItem) return false;
        for (int slot = 0; slot < core::replay::kHotbarSlotCount; ++slot) {
            auto const index = static_cast<size_t>(slot);
            auto&      slotState = mirror.hotbar[index];
            if (!slotState.dirty) continue;
            auto const live = saveItemTag(local.get(local.container, slot), a);
            if (!core::replay::shouldRestoreSlot(slotState, live.fingerprint())) {
                core::replay::clearSlotDirty(slotState);
                continue;
            }
            if (!savedHotbar[index].isKnown() || !makeAirIfNull(savedHotbar[index], a)) return false;
            NativeStack stack(a, savedHotbar[index].tag);
            local.setItem(local.container, slot, stack.stack.bytes);
            core::replay::clearSlotDirty(slotState);
        }
        int const liveSelected = readField<int>(local.supplies, a.playerInventorySelectedOff);
        if (mirror.selection.shouldRestore(liveSelected)) {
            if (!isCodePtrInImage(a.playerInventorySelectSlotVa, a)) return false;
            using Select = bool (*)(void*, int, int8_t);
            (void)reinterpret_cast<Select>(mc::stripTag(a.playerInventorySelectSlotVa))(
                local.supplies, mirror.selection.baseline, 0
            );
            if (readField<int>(local.supplies, a.playerInventorySelectedOff) != mirror.selection.baseline) return false;
        }
        mirror.selection.clearDirty();
        mirror.hotbarMirrored = false;
        return true;
    }

    bool restoreArmor(Context& c, InventoryView const& local, Anchors const& a) {
        bool const anyDirty = mirror.anyArmorDirty();
        if (lastArmorPayload.empty() && !anyDirty) return true;
        if (!anyDirty) {
            lastArmorPayload.clear();
            baselineArmor.reset();
            for (auto& s : mirror.armor) s = {};
            return true;
        }
        if (!baselineArmor) {
            auto const      guard = currentGuard(c);
            std::lock_guard lock(c.mutex);
            auto            it = c.observed.inventory.lower_bound(120u << 8);
            if (c.observed.session == guard.sessionId && it != c.observed.inventory.end() && (it->first >> 8) == 120) {
                // Native armor inventory has taken over since the last mirrored write.
                lastArmorPayload.clear();
                for (auto& s : mirror.armor) s = {};
                return true;
            }
        }
        if (!local.setArmor || !baselineArmor) return false;
        for (int slot = 0; slot < core::replay::kArmorSlotCount; ++slot)
            if (mirror.armor[slot].dirty && !(*baselineArmor)[slot]) return false;
        for (int slot = 0; slot < core::replay::kArmorSlotCount; ++slot) {
            auto& slotState = mirror.armor[slot];
            if (!slotState.dirty) continue;
            auto const& targetTag = (*baselineArmor)[slot];
            auto const  targetFp  = fingerprintTag(targetTag, a);
            if (!slotState.hasBaseline && targetFp.isKnown()) {
                slotState.baseline    = targetFp;
                slotState.hasBaseline = true;
            }
            ItemFingerprint liveFp{};
            if (auto const* livePtr = mc::readActorArmorSlotItem(local.player, slot, a)) {
                liveFp = saveItemTag(livePtr, a).fingerprint();
            }
            if (core::replay::hasRestorableBaseline(slotState)) {
                if (!core::replay::shouldRestoreSlot(slotState, liveFp)) {
                    core::replay::clearSlotDirty(slotState);
                    continue;
                }
            } else if (!liveFp.isKnown()) {
                logObserverWarnThrottled("restoreArmor", "skipping restore with unknown live slot and baseline", slot);
                core::replay::clearSlotDirty(slotState);
                continue;
            } else if (sameItemFingerprint(liveFp, targetFp)) {
                core::replay::clearSlotDirty(slotState);
                continue;
            }
            NativeStack stack(a, targetTag);
            local.setArmor(local.player, slot, stack.stack.bytes);
            core::replay::clearSlotDirty(slotState);
        }
        lastArmorPayload.clear();
        baselineArmor.reset();
        for (auto& s : mirror.armor) s = {};
        return true;
    }

    bool resetAttributes() {
        if (lastHudAttributesPayload.empty()) {
            lastRawAttributesPayload.clear();
            lastRawAttributesLocalId = 0;
            return true;
        }
        if (!attributesDirty || baselineAttributes == lastHudAttributesPayload) {
            attributeSubject = 0;
            lastHudAttributesPayload.clear();
            lastRawAttributesPayload.clear();
            lastRawAttributesLocalId = 0;
            baselineAttributes.clear();
            attributesDirty = false;
            return true;
        }
        if (baselineAttributes.empty()
            || !runtime().injectPacketOnGameThread(hudIds::UpdateAttributes, baselineAttributes))
            return false;
        attributeSubject = 0;
        lastHudAttributesPayload.clear();
        lastRawAttributesPayload.clear();
        lastRawAttributesLocalId = 0;
        baselineAttributes.clear();
        attributesDirty = false;
        return true;
    }

    char const* mirrorAir(
        Context& c, InventoryView const& local, void* subject, uint64_t knownObserverId, uint64_t knownSubjectId,
        HudEquipment& snapshot
    ) {
        snapshot.guard      = currentGuard(c);
        auto const id       = knownSubjectId ? knownSubjectId : actorRuntimeId(subject);
        auto const observer = knownObserverId ? knownObserverId : actorRuntimeId(local.player);
        if (!id || !observer || id == observer || (localId && localId != observer))
            return "inventory: runtime identity";
        snapshot.subjectId = id;
        localId            = observer;
        if (!airMirror.mirror(c, local.player, observer, subject, id)) return "inventory: air injection";
        return nullptr;
    }

    char const* mirrorArmor(Context& c, InventoryView const& local, Anchors const& a, HudEquipment& snapshot) {
        armorWritable = local.setArmor != nullptr;
        auto& [guard, id, attributes, ownAttributes] = snapshot;
        if (core::replay::shouldResetObserverAttributes(attributeSubject, id) && !resetAttributes())
            return "inventory: attributes restore";
        std::string armor, ownArmor;
        bool        hasArmorInventory{};
        {
            std::lock_guard lock(c.mutex);
            auto const&     equipment = c.observed.equipment;
            if (c.observed.session == guard.sessionId) {
                auto copy = [&](uint16_t type, uint64_t actor, std::string& dst) {
                    auto it = equipment.find({type, actor});
                    if (it != equipment.end()) dst = it->second.payload;
                };
                copy(hudIds::MobArmorEquipment, id, armor);
                copy(hudIds::UpdateAttributes, id, attributes);
                if (lastArmorPayload.empty()) copy(hudIds::MobArmorEquipment, localId, ownArmor);
                bool const attrsUnchanged = !attributes.empty() && localId == lastRawAttributesLocalId
                                         && attributeSubject == id && attributes == lastRawAttributesPayload;
                if (!attributes.empty() && !attrsUnchanged) copy(hudIds::UpdateAttributes, localId, ownAttributes);
                auto it           = c.observed.inventory.lower_bound(120u << 8);
                hasArmorInventory = it != c.observed.inventory.end() && (it->first >> 8) == 120;
            }
        }
        auto const action = core::replay::evaluateObserverArmor(
            !armor.empty(), armor != lastArmorPayload, hasArmorInventory, !ownArmor.empty(), baselineArmor.has_value()
        );
        if (action == EquipmentAction::Restore) {
            if (!restoreArmor(c, local, a)) return "inventory: armor restore";
        } else if (action == EquipmentAction::Apply) {
            if (!local.setArmor) {
                logObserverWarnThrottled("mirrorArmor", "armor setter unavailable");
                return nullptr;
            }
            auto items = observedArmor(c, guard, id, a, armor);
            if (!items) {
                logObserverWarnThrottled("mirrorArmor", "armor decode failed");
                return nullptr;
            }
            if (!baselineArmor) {
                if (ownArmor.empty()) {
                    std::array<ItemFingerprint, core::replay::kArmorSlotCount> capturedFps{};
                    baselineArmor = captureLiveArmorBaseline(
                        local.player, a, mirror.armor, -1, {nullptr, nullptr}, {}, &capturedFps
                    );
                    if (baselineArmor) {
                        for (int slot = 0; slot < core::replay::kArmorSlotCount; ++slot) {
                            auto& slotState = mirror.armor[slot];
                            if (slotState.dirty || slotState.hasBaseline) continue;
                            slotState.baseline    = std::move(capturedFps[slot]);
                            slotState.hasBaseline = slotState.baseline.isKnown();
                        }
                    }
                } else {
                    baselineArmor = observedArmor(c, guard, localId, a, ownArmor);
                    if (baselineArmor) {
                        for (int slot = 0; slot < core::replay::kArmorSlotCount; ++slot) {
                            auto& slotState = mirror.armor[slot];
                            if (slotState.dirty || slotState.hasBaseline) continue;
                            auto fp               = fingerprintTag((*baselineArmor)[slot], a);
                            slotState.baseline    = std::move(fp);
                            slotState.hasBaseline = slotState.baseline.isKnown();
                        }
                    }
                }
                if (!baselineArmor) {
                    logObserverWarnThrottled("mirrorArmor", "armor baseline capture failed");
                    return nullptr;
                }
            }
            for (int slot = 0; slot < core::replay::kArmorSlotCount; ++slot) {
                if (!(*baselineArmor)[slot]) {
                    logObserverWarnThrottled("mirrorArmor", "armor baseline slot empty", slot);
                    return nullptr;
                }
            }
            for (int slot = 0; slot < core::replay::kArmorSlotCount; ++slot) {
                auto&      slotState = mirror.armor[slot];
                auto const next      = fingerprintTag((*items)[slot], a);
                if (!slotState.hasBaseline) {
                    auto fp               = fingerprintTag((*baselineArmor)[slot], a);
                    slotState.baseline    = std::move(fp);
                    slotState.hasBaseline = slotState.baseline.isKnown();
                }
                ItemFingerprint liveFp{};
                if (auto const* livePtr = mc::readActorArmorSlotItem(local.player, slot, a)) {
                    liveFp = saveItemTag(livePtr, a).fingerprint();
                }
                if (!liveFp.isKnown() && !slotState.hasBaseline) {
                    logObserverWarnThrottled("mirrorArmor", "armor live slot unknown without baseline", slot);
                    continue;
                }
                if (!core::replay::shouldWriteSlot(slotState, liveFp, next)) continue;
                NativeStack stack(a, (*items)[slot]);
                local.setArmor(local.player, slot, stack.stack.bytes);
                core::replay::recordSlotWrite(slotState, next);
            }
            lastArmorPayload = std::move(armor);
        }
        return nullptr;
    }

    char const* mirrorAttributes(HudEquipment const& snapshot) {
        auto const& attributes = snapshot.attributes;
        if (!attributes.empty() && localId == lastRawAttributesLocalId && attributeSubject == snapshot.subjectId
            && attributes == lastRawAttributesPayload) {
            return nullptr;
        }
        auto rewritten = attributes.empty()
                           ? std::nullopt
                           : core::protocol::rewriteHudUpdateAttributesPacket(attributes, localId, true);
        auto const action = core::replay::evaluateObserverAttributes(
            rewritten.has_value(), rewritten && *rewritten != lastHudAttributesPayload
        );
        if (action == EquipmentAction::Restore) {
            if (!resetAttributes()) return "inventory: attributes restore";
        } else if (action == EquipmentAction::Apply) {
            auto restore = core::protocol::extendHudRestorePacket(
                baselineAttributes, snapshot.ownAttributes, *rewritten
            );
            if (!restore) return "inventory: attributes baseline";
            if (attributesDirty || *rewritten != *restore) {
                if (!runtime().injectPacketOnGameThread(hudIds::UpdateAttributes, *rewritten))
                    return "inventory: attributes injection";
                attributesDirty = true;
            }
            attributeSubject         = snapshot.subjectId;
            baselineAttributes       = std::move(*restore);
            lastHudAttributesPayload = std::move(*rewritten);
            lastRawAttributesPayload = attributes;
            lastRawAttributesLocalId = localId;
        }
        return nullptr;
    }

    void mirrorOffhand(InventoryView const& local, Anchors const& a, std::optional<McTagOwner> const& target) {
        auto& slotState = mirror.offhand;
        switch (core::replay::evaluateObserverOffhand(target.has_value(), offhand.has_value())) {
        case EquipmentAction::Keep: break;
        case EquipmentAction::Apply: {
            auto const next = fingerprintTag(*target, a);
            if (!slotState.hasBaseline && offhand) {
                auto fp               = fingerprintTag(*offhand, a);
                slotState.baseline    = std::move(fp);
                slotState.hasBaseline = slotState.baseline.isKnown();
            }
            ItemFingerprint liveFp{};
            if (auto const* livePtr = mc::readActorOffhandSlotItem(local.player, a)) {
                liveFp = saveItemTag(livePtr, a).fingerprint();
            }
            if (!core::replay::shouldWriteSlot(slotState, liveFp, next)) break;
            applyOffhand(local, a, *target);
            core::replay::recordSlotWrite(slotState, next);
            break;
        }
        case EquipmentAction::Restore: {
            if (offhand && !slotState.hasBaseline) {
                auto fp               = fingerprintTag(*offhand, a);
                slotState.baseline    = std::move(fp);
                slotState.hasBaseline = slotState.baseline.isKnown();
            }
            ItemFingerprint liveFp{};
            if (auto const* livePtr = mc::readActorOffhandSlotItem(local.player, a)) {
                liveFp = saveItemTag(livePtr, a).fingerprint();
            }
            bool const needRestore = slotState.hasBaseline
                                       ? core::replay::shouldRestoreSlot(
                                             slotState, liveFp.isKnown() ? liveFp : slotState.written
                                         )
                                       : slotState.dirty;
            if (needRestore) applyOffhand(local, a, *offhand);
            offhand.reset();
            slotState = {};
            break;
        }
        }
    }
};

struct GameTypeComponentSnapshot {
    platform::android::ProbeResult probe{};
    int32_t*                       component{};
    int32_t                        value{};

    [[nodiscard]] bool valid() const noexcept {
        return probe.stage == platform::android::ProbeStage::ok && component != nullptr;
    }
    [[nodiscard]] bool sameEntity(GameTypeComponentSnapshot const& other) const noexcept {
        return isSaneAddr(probe.registry) && probe.registry == other.probe.registry
            && probe.entityId == other.probe.entityId;
    }
};

// ActorGameTypeComponent holds a single int32_t game type at offset 0 (verified on Android 1.26.66.1
// gameTypeComponentRead 0x101c39b0: hash 0x88d3eddf, `ldr w0, [group, index, lsl #2]`).
GameTypeComponentSnapshot gameTypeComponent(void* actor) {
    GameTypeComponentSnapshot result{};
    if (!isSanePtr(actor)) return result;
    auto reader = [&](uintptr_t address, size_t size, void* out) {
        if (!readComponentMemory(address, size, out)) return false;
        if (out == &result.value && mc::stripTag(address) % alignof(int32_t) == 0)
            result.component = reinterpret_cast<int32_t*>(address);
        return true;
    };
    result.probe = platform::android::probeEntityComponentBytes(
        reader,
        mc::stripTag(reinterpret_cast<uintptr_t>(actor)),
        kActorGameTypeComponentId,
        sizeof(int32_t),
        0,
        &result.value,
        sizeof(result.value)
    );
    if (!result.valid()) result.component = nullptr;
    return result;
}

// Game-thread only. Remember identities for comparison; re-resolve every native receiver before use.
struct NativeBaseline {
    core::replay::ObserverModeLease    modeLease{};
    std::optional<int>                 handMode;
    std::optional<McTagOwner>          handItem;
    int                                handSlot{};
    void*                              player{};
    unsigned                           restoreAttempts{};
    std::optional<int>                 perspective;
    std::unique_ptr<ScopedMcSharedPtr> skin;
    std::unique_ptr<SavedHud>          hud;
    ReplayHotbarStore                  hotbars;

    void clearPlayer() {
        modeLease.reset();
        player = nullptr;
        skin.reset();
        hud.reset();
        hotbars.clear();
        handMode.reset();
        handItem.reset();
    }
    void clear() {
        clearPlayer();
        perspective.reset();
        restoreAttempts = 0;
    }
    void discardReplacedPlayer(void* live, uint64_t liveId) {
        // A missing Android receiver can be transient; retain the lease for the pending restore.
        if (!live) return;
        auto const token = mc::stripTag(live);
        auto const& owner = modeLease.owner();
        if (!core::replay::shouldDiscardObserverBaseline({
                .livePlayerPresent       = live != nullptr,
                .hasSavedPlayer          = player != nullptr,
                .savedPlayerTokenMatches = mc::stripTag(player) == token,
                .hasSavedHud             = hud != nullptr,
                .savedHudLocalIdMatches  = !hud || !hud->localId || !liveId || hud->localId == liveId,
                .leaseActive             = modeLease.hasAnyLease(),
                .leaseOwnerMatches       = owner.playerToken == token && (!liveId || owner.localRuntimeId == liveId),
            })) return;
        __android_log_write(ANDROID_LOG_WARN, "Playback", "Discarding observer baseline: local player replaced");
        clearPlayer();
    }
    char const* handRestoreError() const {
        if (handMode) return "hand: mode restore";
        return handItem ? "hand: selection changed during render" : nullptr;
    }
    bool restoreHand(InventoryView& local, Anchors const& a) {
        if (handMode) {
            auto current = gameTypeComponent(local.player);
            if (!current.valid()) return false;
            writeField(current.component, 0, static_cast<int32_t>(*handMode));
            auto const verify = gameTypeComponent(local.player);
            if (!verify.valid() || verify.value != *handMode) return false;
            handMode.reset();
        }
        if (!handItem) return true;
        NativeStack item(a, *handItem);
        if (local.selected == handSlot && local.setCarried) local.setCarried(local.player, item.stack.bytes);
        else {
            // Restore the original slot without changing the user's new selection.
            using SetItem = void (*)(void*, int, void const*);
            auto set =
                reinterpret_cast<SetItem>(resolveInstanceVtableFn(local.container, a.inventorySetItemSlot, 0, a));
            if (!set) return false;
            set(local.container, handSlot, item.stack.bytes);
        }
        handItem.reset();
        return true;
    }

    char const* restoreMirror(Context& c, void* live, InventoryView const& local, Anchors const& a) {
        if (hud && hud->localId && actorRuntimeId(local.player) != hud->localId) return "inventory: observer changed";
        if (hud && hud->offhand && !local.setOffhand) return "hand: offhand restore";
        for (auto step : core::replay::kObserverHudRestoreOrder) {
            if (!hud && step != HudStep::Skin) continue;
            switch (step) {
            case HudStep::Mode:
                // Keep the local player in Spectator; HUD mode is driven via drivenHudGameType.
                break;
            case HudStep::Air:
                if (!hud->airMirror.restore(c, local.player, hud->localId)) return "inventory: air restore";
                break;
            case HudStep::HotbarAndSelection:
                if (!hud->restoreHotbar(local, a)) return "inventory: hotbar restore";
                break;
            case HudStep::Offhand: hud->mirrorOffhand(local, a, std::nullopt); break;
            case HudStep::Armor:
                if (!hud->restoreArmor(c, local, a)) return "inventory: armor restore";
                break;
            case HudStep::Attributes:
                if (!hud->resetAttributes()) return "inventory: attributes restore";
                break;
            case HudStep::Skin:
                // All HUD writes succeeded. Failed steps leave the lease for the shared retry budget.
                if (hud) {
                    hud.reset();
                    modeLease.endHud(true);
                }
                if (skin) {
                    auto current = playerField(live, a.playerGetSkinVa, a.playerSkinOff, a);
                    if (!current || mc::stripTag(readField<void*>(current, 0)) != mc::stripTag(skin->sp.ptr))
                        applySkin(live, a, *skin);
                    skin.reset();
                }
                break;
            }
        }
        lastFirstPersonAnimInvalidation.reset();
        return nullptr;
    }
};
NativeBaseline& nativeBaseline() {
    static auto* saved = new NativeBaseline;
    return *saved;
}

struct Perspective {
    void*                 options{};
    OptionsSetViewPerspFn set{};
    int                   original{};

    bool resolve(Context& c, Anchors const& a, bool capture) {
        auto ci = c.clientInstance.load();
        if (!isSanePtr(ci) || a.ciOptionsOff < 0) return false;
        options = readField<void*>(ci, a.ciOptionsOff);
        if (!isSanePtr(options)) return false;
        set = reinterpret_cast<OptionsSetViewPerspFn>(
            resolveInstanceVtableFn(options, a.optionsSetPlayerViewPerspectiveSlot, a.optionsSetPlayerViewPerspectiveVa, a)
        );
        if (!set) return false;
        if (!capture) return true;
        auto get = resolveInstanceVtableFn(
            options, a.optionsGetPlayerViewPerspectiveSlot, a.optionsGetPlayerViewPerspectiveVa, a
        );
        if (!get) return false;
        original = reinterpret_cast<int (*)(void*)>(get)(options);
        return original >= 0 && original <= 2;
    }
};

void* presentationLevel(Context& c, WorldGuard guard, Anchors const& a, char const** error = nullptr) {
    auto fail = [error](char const* reason) -> void* {
        if (error) *error = reason;
        return nullptr;
    };
    auto ci = c.clientInstance.load();
    if (!isSanePtr(ci)) return fail("Invalid ClientInstance");
    if (guard.sessionId != c.levelSession.load()) return fail("Published level session changed");
    auto get = resolveInstanceVtableFn(ci, matches(ci, a.vtableClientInstance) ? a.ciGetLevelSlot : -1, a.ciGetLevelVa, a);
    if (!get) return fail("ClientInstance::getLevel unavailable");
    auto level = reinterpret_cast<CiPtrFn>(get)(ci);
    if (!isSanePtr(level)) return fail("ClientInstance::getLevel returned invalid level");
    if (level != c.level.load()) return fail("ClientInstance level differs from published level");
    return level;
}

bool subjectSleeping(void* subject, Anchors const& a) {
    return mc::isActorSleeping(subject, a);
}

std::optional<core::replay::CameraOffsetSample> sampleRecorderCamera(Context& c) {
    std::shared_ptr<core::replay::EntityRenderPoseStore const> store;
    {
        std::lock_guard lock(c.mutex);
        store = c.entityPoseSampler.store;
    }
    if (!store) return std::nullopt;
    auto const frame = keyframe::currentCameraTimelineRenderContext();
    auto const& overrideTime = platform::android::detail::gOverlayEntityTimeOverride;
    auto const time  = overrideTime && overrideTime->isValid()
                         ? *overrideTime
                         : (frame && frame->time.isValid()
                                ? frame->time
                                : core::replay::ReplaySampleTime{std::max<int64_t>(0, store->lastCommittedTick()), 1});
    return store->sampleCameraOffset(time);
}

OverlayFollowState publishOverlayFollow(Context& c, void* subject, bool sleeping) {
    static thread_local core::replay::SubjectSleepFadeState fade;
    auto const& o = c.presentation.observer;
    OverlayFollowState state{};
    state.following = presentationHooks.active && o.followActive;
    state.thirdPersonFollow = o.followActive && c.presentation.camera.thirdPerson;
    if (state.following && subject && o.followingRecorder) {
        // Match Windows ReplayEntityInterpolator::sampleReplaySubjectViewWeight: prioritize recorded view.
        fade = {};
        auto const camera  = sampleRecorderCamera(c);
        bool const hasView = camera && camera->view.has_value();
        state.viewWeight   = hasView ? camera->viewWeight : 0.0f;
        state.sleepTicks   = hasView ? camera->sleepTicks : 0.0f;
    } else {
        int64_t tick = -1;
        if (state.following && subject && sleeping) {
            tick = committedOverlayTick();
            // A restore or dimension change can reset the published overlay between samples.
            if (!presentationHooks.overlayFollow.load(std::memory_order_acquire).following) fade = {};
        }
        core::replay::stepSubjectSleepFade(
            fade, subject, state.following, state.thirdPersonFollow, sleeping, /*allowSleepFade=*/sleeping, tick
        );
        state.viewWeight = fade.viewWeight;
        state.sleepTicks = fade.sleepTicks;
    }
    // Match Windows ReplayEntityInterpolator::isReplaySubjectThirdPerson: sleeping view overrides 3P.
    if (state.viewWeight > 0.0f) state.thirdPersonFollow = false;
    presentationHooks.overlayFollow.store(state, std::memory_order_release);
    return state;
}

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
// The hooks are installed on first follow and drained by HookOwner via gDispatch.installed.
void* handRenderOriginal{};
void* bobViewOriginal{};

using platform::android::ProbeResult;
using platform::android::ProbeStage;

struct HandUse {
    uintptr_t item{};
    int32_t duration{};
    bool operator==(HandUse const&) const = default;
};

struct UseSnapshot {
    ProbeResult probe;
    HandUse value{};
    void* component{};

    bool missing() const {
        return probe.stage == ProbeStage::typeNotRegistered || probe.stage == ProbeStage::pageNull
            || probe.stage == ProbeStage::pageOutOfRange || probe.stage == ProbeStage::versionMismatch;
    }
    bool sameEntity(UseSnapshot const& other) const {
        return isSaneAddr(probe.registry) && probe.registry == other.probe.registry && probe.entityId == other.probe.entityId;
    }
    void write(Anchors const& a, HandUse const& use) const {
        writeField(component, a.itemInUseItemOff, use.item);
        writeField(component, a.itemInUseDurationOff, use.duration);
    }
};

UseSnapshot useComponent(void* actor, Anchors const& a) {
    UseSnapshot result{};
    if (!isSanePtr(actor) || !a.hasItemInUseComponentAnchors() || a.itemInUseTypeHash != fnv1a32("ItemInUseComponent")
        || a.itemInUseStride != sizeof(HandUse) || a.itemInUseItemOff != offsetof(HandUse, item)
        || a.itemInUseDurationOff != offsetof(HandUse, duration)) return result;
    auto reader = [&](uintptr_t address, size_t size, void* out) {
        if (!readComponentMemory(address, size, out)) return false;
        if (out == &result.value && mc::stripTag(address) % alignof(HandUse) == 0)
            result.component = reinterpret_cast<void*>(address);
        return true;
    };
    result.probe = platform::android::probeEntityComponentBytes(
        reader, mc::stripTag(actor), a.itemInUseTypeHash, a.itemInUseStride, 0, &result.value, sizeof(result.value)
    );
    return result;
}

// 1.26.66.1 sparse_set header. Iterators reference the packed vector itself.
struct UseStorage {
    uintptr_t table, pages, pagesEnd, reserved, packed;
};
using EraseFn = void (*)(void*, void*, std::size_t, void*, std::size_t);

EraseFn readErase(void* storage, Anchors const& a, UseStorage& header) {
    uintptr_t fn{};
    if (!a.imageSize || !a.textStart || a.textEnd <= a.textStart || !isSanePtr(storage)
        || mc::stripTag(storage) % alignof(UseStorage) || !readComponentMemory(mc::stripTag(storage), sizeof(header), &header)
        || !isValidVtable(header.table, a) || !readComponentMemory(mc::stripTag(header.table) + 2 * sizeof(fn), sizeof(fn), &fn)
        || !isCodePtrInImage(fn, a) || mc::stripTag(fn) % alignof(uint32_t)) return nullptr;
    return reinterpret_cast<EraseFn>(mc::stripTag(fn));
}

void* assureUse(UseSnapshot const& use, Anchors const& a) {
    if (!a.textStart || a.textEnd <= a.textStart || !a.imageSize
        || !isCodePtrInImage(a.itemInUseAssureVa, a) || !isCodePtrInImage(a.itemInUseEmplaceRawVa, a)
        || !isSaneAddr(use.probe.registry) || use.probe.registry % alignof(void*)) return nullptr;
    using Assure = void* (*)(void*, uint32_t);
    return reinterpret_cast<Assure>(mc::stripTag(a.itemInUseAssureVa))(
        reinterpret_cast<void*>(use.probe.registry), a.itemInUseTypeHash);
}

bool eraseUse(void* storage, UseSnapshot const& use, Anchors const& a) {
    if (!use.component || use.probe.stage != ProbeStage::ok || assureUse(use, a) != storage) return false;
    UseStorage header{};
    auto erase = readErase(storage, a, header);
    auto const begin = mc::stripTag(header.pages), end = mc::stripTag(header.pagesEnd);
    if (!erase || !isSaneAddr(begin) || end <= begin || begin % alignof(uintptr_t) || end % alignof(uintptr_t)
        || use.probe.pageCount != (end - begin) / sizeof(uintptr_t) || use.probe.pageIndex >= use.probe.pageCount)
        return false;
    uintptr_t page{};
    uint32_t raw{}, entity{};
    auto const id = use.probe.entityId;
    constexpr uint32_t indexMask = 0x3ffffu;
    if (!readComponentMemory(begin + use.probe.pageIndex * sizeof(page), sizeof(page), &page)
        || !isSaneAddr(page) || page % alignof(uint32_t)
        || !readComponentMemory(mc::stripTag(page) + (id & 0x7ffu) * sizeof(raw), sizeof(raw), &raw)
        || raw != use.probe.raw || ((raw ^ id) & ~indexMask) != 0 || (raw & indexMask) == indexMask) return false;
    size_t const index = raw & indexMask;
    if (!isSaneAddr(header.packed) || header.packed % alignof(uint32_t)
        || !readComponentMemory(mc::stripTag(header.packed) + index * sizeof(entity), sizeof(entity), &entity)
        || entity != id) return false;
    auto* base = static_cast<std::byte*>(storage) + offsetof(UseStorage, packed);
    erase(storage, base, index + 1, base, index);
    return true;
}

std::string_view equipmentItemPayload(std::string_view payload, uint8_t containerId) {
    if (payload.size() < 4 || static_cast<uint8_t>(payload.back()) != containerId) return {};
    if (!core::protocol::readVarUInt(payload) || payload.size() < 3) return {};
    payload.remove_suffix(3); // Inventory slot, hotbar slot, container ID.
    return payload;
}

bool isEmptyEquipmentItem(std::string_view item) {
    // ManualOnly encodes an empty NetworkItemStackDescriptor as 1 zero byte; CerealOnly uses 8 zero bytes.
    return item == std::string_view("\0", 1) || item == std::string_view("\0\0\0\0\0\0\0\0", 8);
}

struct HandAnimation {
    WorldGuard guard{};
    void* subject{};
    int64_t tick{-1};
    core::replay::HandSwayState sway;
    core::replay::ReplayHandArm main, off;
    std::string mainItem, offItem;
};

thread_local HandAnimation handAnimation;

struct ScopedHandPass {
    Context& context;
    WorldGuard guard;
    Anchors const& anchors;
    InventoryView const& local;
    std::optional<NativeStack>       saved;
    std::optional<McTagOwner>        savedTag;
    std::optional<McTagOwner> offhand;
    core::replay::ObserverOwnerIdentity owner{};
    bool changedMode{};
    GameTypeComponentSnapshot savedGameType{};
    std::optional<ActorRotationData> rotation;
    std::optional<Vec3Data> velocity;
    UseSnapshot originalUse{};
    void* createdStorage{};
    bool erasedOriginal{};
    HandUse borrowedUse{};
    std::array<float, 4> savedHeights{};
    void* heightOwner{};
    void* flagContext{};
    void* localFlagContext{};
    void (*setFlag)(void*, int, bool){};
    bool invisible{}, hiddenWhenInvisible{};
    bool savedUsingItem{}, changedUsingItem{};
    bool savedSneaking{}, changedSneaking{};
    bool savedBlocking{}, changedBlocking{};
    bool savedTransitionBlocking{}, changedTransitionBlocking{};
    void* swappedUseSubject{};
    uint64_t swappedUseRuntimeId{};
    uintptr_t appliedSkinPtr{};
    std::array<std::byte, 0xa0> savedLocalUse{}, savedSubjectUse{};
    static constexpr int usingItemFlag = static_cast<int>(core::protocol::kActorFlagUsingItem);
    static constexpr int sneakingFlag = static_cast<int>(core::protocol::kActorFlagSneaking);
    static constexpr int blockingFlag = static_cast<int>(core::protocol::kActorFlagBlocking);
    static constexpr int transitionBlockingFlag = static_cast<int>(core::protocol::kActorFlagTransitionBlocking);
    static constexpr int invisibleFlag = core::protocol::kActorFlagInvisible;
    static constexpr int hiddenFlag = core::protocol::kActorFlagHiddenWhenInvisible;

    std::array<int32_t, 4> heightOffsets() const {
        return {anchors.itemInHandHeightOff, anchors.itemInHandOldHeightOff,
                anchors.itemInHandOffHandHeightOff, anchors.itemInHandOldOffHandHeightOff};
    }

    void* liveRenderer() const {
        auto const& sample = handRenderer;
        auto const tick = context.clientTick.load();
        int64_t stamp{};
        if (!isSanePtr(sample.renderer) || sample.session != guard.sessionId || tick < sample.tick || tick - sample.tick > 1
            || anchors.itemInHandLastTimeOff < 0 || !presentationHooks.itemInHandRendererTickHooked
            || !readProcessMemory(mc::stripTag(sample.renderer) + anchors.itemInHandLastTimeOff, sizeof(stamp), &stamp)
            || stamp != sample.stamp) return nullptr;
        return sample.renderer;
    }

    bool readHeights(void* renderer, std::array<float, 4>& values) const {
        if (!isSanePtr(renderer)) return false;
        auto const offsets = heightOffsets();
        for (size_t i = 0; i < offsets.size(); ++i) {
            auto const offset = offsets[i];
            if (offset < 0 || offset % alignof(float) || std::count(offsets.begin(), offsets.end(), offset) != 1
                || !readProcessMemory(mc::stripTag(renderer) + offset, sizeof(float), &values[i])
                || !std::isfinite(values[i]) || values[i] < 0.f || values[i] > 1.f) return false;
        }
        return true;
    }

    void writeHeights(std::array<float, 4> const& values) const {
        auto const offsets = heightOffsets();
        for (size_t i = 0; i < offsets.size(); ++i) writeField(heightOwner, offsets[i], values[i]);
    }

    void applyHeights(void* subject, uint64_t knownSubjectId, core::replay::ReplaySampleTime time, bool changed) {
        auto* renderer = liveRenderer();
        if (!renderer || !readHeights(renderer, savedHeights)) return;
        auto const& observer = context.presentation.observer;
        auto const source = core::replay::resolveReplayHandSlotSource(
            observer.followingRecorder, observer.recordedHotbarSlot.has_value()
        );
        int selected = local.selected;
        if (source == core::replay::ReplayHandSlotSource::Remote) {
            InventoryView remote;
            if (!remote.resolve(subject, anchors)) return;
            selected = remote.selected;
        }
        // Never animate a clamped substitute for an invalid recorded slot.
        if (observer.recordedHotbarSlot && !core::replay::isValidHotbarSlot(*observer.recordedHotbarSlot)) return;
        auto const hotbar = core::replay::evaluateReplayHotbar(
            observer.followingRecorder, observer.recordedHotbarSlot, selected
        );
        int const slot = hotbar.selected;
        uint64_t const rid = knownSubjectId ? knownSubjectId : actorRuntimeId(subject);
        if (!rid) return;
        std::string mainItem, offItem;
        {
            std::lock_guard lock(context.mutex);
            if (context.observed.session != guard.sessionId) return;
            auto const& items = context.observed.equipment;
            mainItem = handPacket(items, rid, false, equipmentItemPayload);
            offItem  = handPacket(items, rid, true, equipmentItemPayload);
        }
        auto&             state      = handAnimation;
        constexpr auto    offSlot    = core::replay::HandOffhandSlot;
        constexpr int64_t maxCatchUp = 20;
        auto const ticks = core::replay::evaluateReplayHandTicks(state.tick, time, changed, maxCatchUp);
        if (ticks.snap) {
            state.main.snap(slot);
            state.off.snap(offSlot);
            state.mainItem = mainItem;
            state.offItem  = offItem;
        }
        for (int64_t i = 0; i < ticks.steps; ++i) {
            if (state.main.step(state.mainItem == mainItem, isEmptyEquipmentItem(mainItem), slot))
                state.mainItem = mainItem;
            if (state.off.step(state.offItem == offItem, isEmptyEquipmentItem(offItem), offSlot))
                state.offItem = offItem;
        }
        state.tick = ticks.tick;
        float const main = state.main.height(ticks.partial);
        float const off  = state.off.height(ticks.partial);
        heightOwner = renderer;
        writeHeights({main, main, off, off});
    }

    void ensureUse(UseSnapshot& dst) {
        if (!originalUse.sameEntity(dst) || !dst.missing()) return;
        uint64_t rid{};
        auto const live = platform::android::probeEntityComponentBytes(
            readComponentMemory, mc::stripTag(local.player), platform::android::kRuntimeIdComponentId,
            sizeof(rid), 0, &rid, sizeof(rid));
        if (live.stage != ProbeStage::ok || !rid || rid == UINT64_MAX || live.registry != dst.probe.registry
            || live.entityId != dst.probe.entityId) return;
        auto* storage = assureUse(dst, anchors);
        UseStorage header{};
        if (!readErase(storage, anchors, header) || !mc::vacantReplaySlot(storage, live.entityId, anchors)) return;
        dst = useComponent(local.player, anchors);
        if (!originalUse.sameEntity(dst) || !dst.missing() || dst.probe.stage == ProbeStage::typeNotRegistered) return;
        using Emplace = void* (*)(void*, uint32_t*, uint32_t);
        auto id = live.entityId;
        reinterpret_cast<Emplace>(mc::stripTag(anchors.itemInUseEmplaceRawVa))(storage, &id, 0);
        if (originalUse.missing()) createdStorage = storage;
        dst = useComponent(local.player, anchors);
    }

    void borrowUse(void* subject, uint64_t knownSubjectId, bool localMutated) {
        if (mc::stripTag(subject) == mc::stripTag(local.player)) return;
        auto const src = useComponent(subject, anchors);
        if (src.component || src.missing()) {
            // Reuse originalUse when no native setter mutated local.player since capture; otherwise re-acquire.
            auto dst = localMutated ? useComponent(local.player, anchors) : originalUse;
            if (originalUse.sameEntity(dst) && (originalUse.component || originalUse.missing())) {
                if (src.component && isSaneAddr(src.value.item) && src.value.duration > 0) borrowedUse = src.value;
                if (borrowedUse.item) {
                    ensureUse(dst);
                    if ((originalUse.component || createdStorage) && originalUse.sameEntity(dst) && dst.component)
                        dst.write(anchors, borrowedUse);
                } else if (originalUse.component && dst.component) {
                    auto* storage = assureUse(dst, anchors);
                    if (storage && eraseUse(storage, dst, anchors)) {
                        erasedOriginal = true;
                    } else {
                        __android_log_write(
                            ANDROID_LOG_WARN, "Playback", "Hand pass: unverified ItemInUse erase; zeroing fallback"
                        );
                        dst.write(anchors, borrowedUse);
                    }
                }
            }
        }
        // Match Windows unconditional mItemInUse swap: do not gate on ItemInUseComponent duration.
        if (anchors.playerItemInUseOff >= 0 && (anchors.playerItemInUseOff % alignof(uintptr_t)) == 0
            && anchors.vtableItemStack != 0
            && matches(local.player, anchors.vtableLocalPlayer)
            && (matches(subject, anchors.vtableRemotePlayer) || matches(subject, anchors.vtablePlayer))) {
            auto const off = static_cast<size_t>(anchors.playerItemInUseOff);
            auto* const localUse = checkedPointer(mc::stripTag(local.player) + off);
            auto* const subjectUse = checkedPointer(mc::stripTag(subject) + off);
            auto const expectedVptr = mc::stripTag(anchors.vtableItemStack);
            uintptr_t localVptr{}, subjectVptr{};
            if (localUse && subjectUse && localUse != subjectUse
                && readProcessMemory(mc::stripTag(localUse), savedLocalUse.size(), savedLocalUse.data())
                && readProcessMemory(mc::stripTag(subjectUse), savedSubjectUse.size(), savedSubjectUse.data())) {
                std::memcpy(&localVptr, savedLocalUse.data(), sizeof(localVptr));
                std::memcpy(&subjectVptr, savedSubjectUse.data(), sizeof(subjectVptr));
                if (mc::stripTag(localVptr) == expectedVptr && mc::stripTag(subjectVptr) == expectedVptr) {
                    bool const bothNull = tryIsStackNull(localUse, anchors) == true
                        && tryIsStackNull(subjectUse, anchors) == true;
                    if (!bothNull) {
                        swappedUseSubject = subject;
                        swappedUseRuntimeId = knownSubjectId ? knownSubjectId : actorRuntimeId(subject);
                        std::memcpy(localUse, savedSubjectUse.data(), savedSubjectUse.size());
                        std::memcpy(subjectUse, savedLocalUse.data(), savedLocalUse.size());
                    }
                }
            }
        }
    }

    struct Swing {
        uint8_t swinging{};
        uint8_t hand{};
        int32_t time{};
        float attack{};
        float oldAttack{};
    };
    std::optional<Swing> savedSwing;

    std::optional<Swing> readSwing(void* player) const {
        if (!isSanePtr(player)) return std::nullopt;
        auto read = [&](int32_t offset, auto& value) {
            return readProcessMemory(mc::stripTag(player) + offset, sizeof(value), &value);
        };
        Swing s;
        bool const hasHand = anchors.mobSwingingHandOff >= 0;
        if (!read(anchors.mobSwingingOff, s.swinging) || (hasHand && !read(anchors.mobSwingingHandOff, s.hand))
            || !read(anchors.mobSwingTimeOff, s.time) || !read(anchors.mobAttackAnimOff, s.attack)
            || !read(anchors.mobOAttackAnimOff, s.oldAttack)) return std::nullopt;
        return s;
    }

    void writeSwing(Swing const& s) const {
        writeField(local.player, anchors.mobSwingingOff, s.swinging);
        bool const hasHand = anchors.mobSwingingHandOff >= 0;
        if (hasHand) writeField(local.player, anchors.mobSwingingHandOff, s.hand);
        writeField(local.player, anchors.mobSwingTimeOff, s.time);
        writeField(local.player, anchors.mobAttackAnimOff, s.attack);
        writeField(local.player, anchors.mobOAttackAnimOff, s.oldAttack);
    }

    ScopedHandPass(Context& c, InventoryView const& inventory, Anchors const& a)
    : context(c),
      guard(currentGuard(c)),
      anchors(a),
      local(inventory) {}

    char const* apply(void* subject, uint64_t knownSubjectId, void const* carried, int mode, Anchors const& a) {
        // Snapshot values before native setters, which can themselves move or reset components.
        bool const sameActor = mc::stripTag(subject) == mc::stripTag(local.player);
        bool const hasSwingOffsets = a.mobSwingingOff >= 0 && a.mobSwingTimeOff >= 0
            && a.mobAttackAnimOff >= 0 && a.mobOAttackAnimOff >= 0;
        std::optional<Swing> subjectSwing;
        if (hasSwingOffsets && !sameActor) {
            savedSwing = readSwing(local.player);
            subjectSwing = readSwing(subject);
            if (!savedSwing || !subjectSwing) {
                savedSwing.reset();
                saved.reset();
                return "hand: swing snapshot";
            }
        }
        originalUse = useComponent(local.player, a);
        auto& baseline = nativeBaseline();
        auto const observer = actorRuntimeId(local.player);
        auto const current = makeObserverOwner(context, local.player, observer);
        if (!current.valid() || guard != currentGuard(context) || context.presentationGuard != guard)
            return "hand: observer identity";
        baseline.discardReplacedPlayer(local.player, observer);
        if (baseline.modeLease.discardIfOwnerChanged(current)) baseline.clearPlayer();
        if (auto error = baseline.handRestoreError()) return error;
        owner = current;
        baseline.modeLease.beginHand(owner, local.mode);
        auto gameType = gameTypeComponent(local.player);
        if (!gameType.valid()) {
            saved.reset();
            return "hand: game type component";
        }
        savedGameType = gameType;
        if (gameType.value != mode) {
            writeField(gameType.component, 0, static_cast<int32_t>(mode));
            changedMode = true;
        }
        bool localMutated = changedMode;
        if (carried && saved) {
            local.setCarried(local.player, carried);
            localMutated = true;
        }
        auto const& hud = baseline.hud;
        uint64_t const subjectId = knownSubjectId ? knownSubjectId : actorRuntimeId(subject);
        if (!context.presentation.observer.followingRecorder && local.setOffhand && !(hud && hud->offhand)) {
            if (auto target = observedOffhand(context, subject, a, subjectId)) {
                offhand = observedOffhand(context, local.player, a, observer);
                if (offhand) {
                    applyOffhand(local, a, *target);
                    localMutated = true;
                }
            }
        }
        borrowUse(subject, subjectId, localMutated);
        appliedSkinPtr = 0;
        if (a.playerSkinOff >= 0) {
            if (auto ref = readField<void*>(local.player, a.playerSkinOff); isSanePtr(ref))
                appliedSkinPtr = mc::stripTag(readField<uintptr_t>(ref, 0));
        }
        FirstPersonAnimInvalidationKey const animKey{
            .guard      = guard,
            .player     = mc::stripTag(local.player),
            .subject    = mc::stripTag(subject),
            .skin       = appliedSkinPtr,
            .resetToken = handSimUnpauseResetToken.load(std::memory_order_acquire),
        };
        if (!lastFirstPersonAnimInvalidation || *lastFirstPersonAnimInvalidation != animKey) {
            invalidateFirstPersonChildAnims(local.player, a);
            lastFirstPersonAnimInvalidation = animKey;
        }
        auto const frame = keyframe::currentCameraTimelineRenderContext();
        auto const time = frame ? frame->time : core::replay::ReplaySampleTime{committedOverlayTick(), 1};
        auto const selection = core::replay::evaluateHandPassSelection({
            .sameActor           = sameActor,
            .hasSwingOffsets     = hasSwingOffsets,
            .swingSnapshotsValid = savedSwing && subjectSwing,
            .animContextChanged  = handAnimation.guard != guard || handAnimation.subject != subject,
            .sampleTimeValid     = time.isValid(),
        });
        if (selection.copySwing) writeSwing(*subjectSwing);
        if (selection.resetHandAnimation) {
            handAnimation = {};
            handAnimation.guard = guard;
            handAnimation.subject = subject;
        }
        applyHeights(subject, subjectId, time, selection.resetHandAnimation);
        // Feed native sway and bob with subject angles and motion, leaving camera position untouched.
        auto borrow = [&](int32_t offset, auto&& copy) {
            auto to = actorComponent(local.player, offset);
            auto from = actorComponent(subject, offset);
            if (to && from && to != from) copy(to, from);
        };
        borrow(a.actorRotationOff, [&](void* to, void* from) {
            auto r = readField<ActorRotationData>(from, 0);
            if (std::isfinite(r.pitch) && std::isfinite(r.yaw) && std::isfinite(r.prevPitch) && std::isfinite(r.prevYaw)) {
                rotation = readField<ActorRotationData>(to, 0);
                if (time.isValid()) {
                    auto& sway = handAnimation.sway;
                    core::replay::stepHandSway(sway, subject, time.value(), {r.pitch, r.yaw});
                    // Keep the native screen clock authoritative. Only borrow the verified rotation fields.
                    if (std::isfinite(sway.hand.x) && std::isfinite(sway.hand.y)) {
                        r.prevPitch = r.pitch - sway.hand.x;
                        r.prevYaw = r.yaw - sway.hand.y;
                    } else sway.invalidate();
                }
                writeField(to, 0, r);
            }
        });
        if (!rotation) handAnimation.sway.invalidate();
        borrow(a.actorStateVectorOff, [&](void* to, void* from) {
            constexpr auto delta = offsetof(StateVectorData, posDelta);
            auto v = readField<Vec3Data>(from, delta);
            if (std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z)) {
                velocity = readField<Vec3Data>(to, delta);
                writeField(to, delta, v);
            }
        });
        if (!sameActor && isCodePtrInImage(a.entityGetStatusFlagVa, a)
            && isCodePtrInImage(a.entitySetStatusFlagVa, a)) {
            auto getFlag = reinterpret_cast<bool (*)(void const*, int)>(mc::stripTag(a.entityGetStatusFlagVa));
            setFlag = reinterpret_cast<decltype(setFlag)>(mc::stripTag(a.entitySetStatusFlagVa));
            // The embedded EntityContext follows the Actor vptr, as in Entities.cpp.
            flagContext = static_cast<std::byte*>(subject) + sizeof(void*);
            invisible = getFlag(flagContext, invisibleFlag);
            hiddenWhenInvisible = getFlag(flagContext, hiddenFlag);
            setFlag(flagContext, invisibleFlag, false);
            setFlag(flagContext, hiddenFlag, false);
            localFlagContext = static_cast<std::byte*>(local.player) + sizeof(void*);
            savedUsingItem = getFlag(localFlagContext, usingItemFlag);
            savedSneaking = getFlag(localFlagContext, sneakingFlag);
            savedBlocking = getFlag(localFlagContext, blockingFlag);
            savedTransitionBlocking = getFlag(localFlagContext, transitionBlockingFlag);
            auto const flagSelection = core::replay::evaluateHandPassSelection({
                .sameActor                 = sameActor,
                .subjectUsingItemFlag      = getFlag(flagContext, usingItemFlag),
                .hasBorrowedUse            = borrowedUse.item != 0,
                .borrowedUseDuration       = borrowedUse.duration,
                .subjectSneaking           = getFlag(flagContext, sneakingFlag),
                .subjectBlocking           = getFlag(flagContext, blockingFlag),
                .subjectTransitionBlocking = getFlag(flagContext, transitionBlockingFlag),
            });
            auto mirrorFlag = [&](int flag, bool savedValue, bool wantValue, bool& changed) {
                if (wantValue != savedValue) {
                    setFlag(localFlagContext, flag, wantValue);
                    changed = true;
                }
            };
            mirrorFlag(usingItemFlag, savedUsingItem, flagSelection.copyUsingItem, changedUsingItem);
            mirrorFlag(sneakingFlag, savedSneaking, flagSelection.mirrorSneaking, changedSneaking);
            mirrorFlag(blockingFlag, savedBlocking, flagSelection.mirrorBlocking, changedBlocking);
            mirrorFlag(
                transitionBlockingFlag,
                savedTransitionBlocking,
                flagSelection.mirrorTransitionBlocking,
                changedTransitionBlocking
            );
        }
        return nullptr;
    }
    ~ScopedHandPass() {
        if (!owner.valid()) return;
        auto& baseline = nativeBaseline();
        if (!baseline.modeLease.owner().matches(owner)) return;
        if (!runtime().isInWorld() || guard != currentGuard(context)) {
            baseline.clearPlayer();
            return;
        }
        if (flagContext) {
            setFlag(flagContext, hiddenFlag, hiddenWhenInvisible);
            setFlag(flagContext, invisibleFlag, invisible);
        }
        auto const live = localPlayer(context, anchors);
        auto const liveId = live ? actorRuntimeId(live) : 0;
        if (mc::stripTag(live) != owner.playerToken || liveId != owner.localRuntimeId) {
            baseline.discardReplacedPlayer(live, liveId);
            if (baseline.modeLease.owner().matches(owner)) {
                // An unavailable receiver is not evidence of replacement. Retry when it returns.
                baseline.player = local.player;
                if (changedMode && !baseline.handMode) baseline.handMode = savedGameType.value;
                if (saved && savedTag) {
                    baseline.handSlot = local.selected;
                    baseline.handItem = std::move(savedTag);
                }
                baseline.modeLease.endHand(false);
            }
            return;
        }
        if (localFlagContext) {
            if (changedTransitionBlocking)
                setFlag(localFlagContext, transitionBlockingFlag, savedTransitionBlocking);
            if (changedBlocking) setFlag(localFlagContext, blockingFlag, savedBlocking);
            if (changedSneaking) setFlag(localFlagContext, sneakingFlag, savedSneaking);
            if (changedUsingItem) setFlag(localFlagContext, usingItemFlag, savedUsingItem);
        }
        if (swappedUseSubject && anchors.playerItemInUseOff >= 0 && (anchors.playerItemInUseOff % alignof(uintptr_t)) == 0
            && anchors.vtableItemStack != 0) {
            auto const off = static_cast<size_t>(anchors.playerItemInUseOff);
            auto const expectedVptr = mc::stripTag(anchors.vtableItemStack);
            auto const matchesItemStack = [expectedVptr](void* ptr) {
                uintptr_t vptr{};
                return ptr && readProcessMemory(mc::stripTag(ptr), sizeof(vptr), &vptr)
                    && mc::stripTag(vptr) == expectedVptr;
            };
            if (auto* const localUse = checkedPointer(mc::stripTag(local.player) + off);
                matchesItemStack(localUse)) {
                std::memcpy(localUse, savedLocalUse.data(), savedLocalUse.size());
            }
            bool const sameSubject = (matches(swappedUseSubject, anchors.vtableRemotePlayer)
                || matches(swappedUseSubject, anchors.vtablePlayer))
                && (!swappedUseRuntimeId || actorRuntimeId(swappedUseSubject) == swappedUseRuntimeId);
            if (sameSubject) {
                if (auto* const subjectUse = checkedPointer(mc::stripTag(swappedUseSubject) + off);
                    matchesItemStack(subjectUse)) {
                    std::memcpy(subjectUse, savedSubjectUse.data(), savedSubjectUse.size());
                }
            }
        }
        std::array<float, 4> current{};
        if (heightOwner && liveRenderer() == heightOwner && readHeights(heightOwner, current)) writeHeights(savedHeights);
        if (createdStorage) {
            auto const dst = useComponent(local.player, anchors);
            if (originalUse.sameEntity(dst) && dst.component && dst.value == borrowedUse
                && !eraseUse(createdStorage, dst, anchors)) {
                auto const currentUse = useComponent(local.player, anchors);
                if (dst.sameEntity(currentUse) && currentUse.component && currentUse.value == borrowedUse)
                    currentUse.write(anchors, {});
                __android_log_write(ANDROID_LOG_WARN, "Playback", "Hand pass: unverified ItemInUse erase; skipped");
            }
        }
        if (changedMode) {
            // Re-acquire in case native rendering or setters relocated the component storage.
            auto const restore = savedGameType;
            auto       current = gameTypeComponent(local.player);
            if (current.valid() && restore.sameEntity(current)) {
                writeField(current.component, 0, restore.value);
                auto const verify = gameTypeComponent(local.player);
                if (!verify.valid() || verify.value != restore.value) {
                    baseline.player = local.player;
                    if (!baseline.handMode) baseline.handMode = restore.value;
                }
            } else {
                baseline.player = local.player;
                if (!baseline.handMode) baseline.handMode = restore.value;
            }
        }
        if (offhand) applyOffhand(local, anchors, *offhand);
        if (saved) {
            if (readField<int>(local.supplies, anchors.playerInventorySelectedOff) == local.selected)
                local.setCarried(local.player, saved->stack.bytes);
            else {
                baseline.player = local.player;
                if (!baseline.handItem) {
                    baseline.handSlot = local.selected;
                    baseline.handItem = std::move(savedTag);
                }
            }
        }
        if (savedSwing) writeSwing(*savedSwing);
        // Reacquire each component after both native rendering and all restoring setters.
        if (velocity) {
            if (auto dst = actorComponent(local.player, anchors.actorStateVectorOff))
                writeField(dst, offsetof(StateVectorData, posDelta), *velocity);
        }
        if (rotation) {
            if (auto dst = actorComponent(local.player, anchors.actorRotationOff)) writeField(dst, 0, *rotation);
        }
        if (originalUse.component) {
            auto dst = useComponent(local.player, anchors);
            ensureUse(dst);
            if (originalUse.sameEntity(dst) && dst.component) dst.write(anchors, originalUse.value);
            else if (erasedOriginal)
                __android_log_write(ANDROID_LOG_WARN, "Playback", "Hand pass: failed to restore erased ItemInUse");
        }
        if (baseline.modeLease.owner().matches(owner)) {
            bool const restoredOk = !baseline.handRestoreError();
            baseline.modeLease.endHand(restoredOk);
        }
    }
};

struct NativeHashedString {
    uint64_t                hash{};
    std::array<uint8_t, 24> str{};
    void const*             lastMatch{};
};
static_assert(sizeof(NativeHashedString) == 40);
static_assert(std::is_trivially_copyable_v<NativeHashedString>);

constexpr uint64_t fnv1HashedString64(std::string_view s) noexcept {
    if (s.empty()) return 0;
    uint64_t h = 0xcbf29ce484222325ULL;
    for (char c : s) {
        h *= 0x100000001b3ULL;
        h ^= static_cast<uint8_t>(c);
    }
    return h;
}
static_assert(fnv1HashedString64("") == 0);
static_assert(fnv1HashedString64("minecraft:player") == 0xa4b5dc4b6c37981bULL);

NativeHashedString makeDefaultPlayerRendererId() noexcept {
    constexpr std::string_view kId{"minecraft:player"};
    static_assert(kId.size() <= 22);
    NativeHashedString out{};
    out.hash   = fnv1HashedString64(kId);
    out.str[0] = static_cast<uint8_t>(kId.size() << 1);
    std::memcpy(out.str.data() + 1, kId.data(), kId.size());
    return out;
}

static_assert(sizeof(ScopedMcSharedPtr) == 16);
static_assert(!std::is_trivially_destructible_v<ScopedMcSharedPtr>);

class ScopedObserverHandRenderer {
public:
    ScopedObserverHandRenderer(void* disp, void* player, void* subject, Anchors const& a) : mPlayer(player) {
        if (!isSanePtr(disp) || !isSanePtr(player) || !isSanePtr(subject)
            || !isCodePtrInImage(a.actorRenderDispatcherGetRendererVa, a) || a.actorRendererIdOff < 0) {
            return;
        }
        auto const getRenderer = reinterpret_cast<Runtime::RawSharedPtr (*)(void*, void*)>(
            mc::stripTag(a.actorRenderDispatcherGetRendererVa)
        );
        auto const hasRenderer = [getRenderer](void* d, void* actor) {
            ScopedMcSharedPtr renderer(getRenderer(d, actor));
            return isSanePtr(renderer.sp.ptr);
        };
        bool const subjectHas  = hasRenderer(disp, subject);
        bool const observerHas = hasRenderer(disp, player);
        if (!subjectHas && observerHas) return;

        auto const        off        = static_cast<size_t>(a.actorRendererIdOff);
        auto* const       observerId = reinterpret_cast<NativeHashedString*>(static_cast<uint8_t*>(player) + off);
        auto const* const subjectId =
            reinterpret_cast<NativeHashedString const*>(static_cast<uint8_t const*>(subject) + off);
        if (!isSanePtr(observerId)) return;

        uint64_t obsHash = 0;
        if (!readProcessMemory(mc::stripTag(observerId), sizeof(obsHash), &obsHash)) return;

        uint64_t   subHash = 0;
        bool const subOk =
            isSanePtr(subjectId) && readProcessMemory(mc::stripTag(subjectId), sizeof(subHash), &subHash);

        NativeHashedString target{};
        bool const         useNativeSetter =
            isCodePtrInImage(a.actorSetActorRendererIdVa, a) && isCodePtrInImage(a.hashedStringMoveAssignVa, a);
        if (useNativeSetter) {
            if (subjectHas && isCodePtrInImage(a.hashedStringCopyAssignVa, a)) {
                if (!subOk || obsHash == subHash) return;
                auto const copyAssign =
                    reinterpret_cast<NativeHashedString* (*)(NativeHashedString*, NativeHashedString const*)>(
                        mc::stripTag(a.hashedStringCopyAssignVa)
                    );
                copyAssign(&target, subjectId);
            } else {
                target = makeDefaultPlayerRendererId();
                if (obsHash == target.hash) return;
            }
            auto const moveAssign =
                reinterpret_cast<NativeHashedString* (*)(NativeHashedString*, NativeHashedString*)>(
                    mc::stripTag(a.hashedStringMoveAssignVa)
                );
            mSetActorRendererId = reinterpret_cast<SetActorRendererIdFn>(mc::stripTag(a.actorSetActorRendererIdVa));
            moveAssign(&mSaved, observerId);
            mSetActorRendererId(mPlayer, &target);
            mSwapped = true;
            return;
        }

        // Legacy 1.26.10.4-33.1 fallback where HashedString move-assign / setter are inlined:
        // zero-allocation 40-byte raw swap restored verbatim across the synchronous hand render call.
        if (subjectHas) {
            if (!subOk || obsHash == subHash) return;
            if (!readProcessMemory(mc::stripTag(subjectId), sizeof(target), &target)) return;
        } else if (!observerHas) {
            target = makeDefaultPlayerRendererId();
            if (obsHash == target.hash) return;
        } else {
            return;
        }
        std::memcpy(&mSaved, observerId, sizeof(NativeHashedString));
        std::memcpy(observerId, &target, sizeof(NativeHashedString));
        mObserverId = observerId;
        mRawSwap    = true;
        mSwapped    = true;
    }

    ~ScopedObserverHandRenderer() {
        if (!mSwapped) return;
        if (mRawSwap) {
            if (mObserverId) std::memcpy(mObserverId, &mSaved, sizeof(NativeHashedString));
        } else if (mSetActorRendererId) {
            mSetActorRendererId(mPlayer, &mSaved);
        }
    }

    ScopedObserverHandRenderer(ScopedObserverHandRenderer const&)            = delete;
    ScopedObserverHandRenderer& operator=(ScopedObserverHandRenderer const&) = delete;

private:
    using SetActorRendererIdFn = void (*)(void*, NativeHashedString*);

    void*                mPlayer{};
    NativeHashedString*  mObserverId{};
    SetActorRendererIdFn mSetActorRendererId{};
    NativeHashedString   mSaved{};
    bool                 mSwapped{};
    bool                 mRawSwap{};
};

// Bare-handed AnimationComponent updates early-return in 1.26.66.1 when Level::isSimPaused() is true,
// leaving a freshly rebound player skin invisible until playback resumes and freezing mid-swing poses.
// Temporarily clear mSimPaused only across _renderItemInHand via the shared verified accessor helper.
class ScopedLevelHandSimUnpause {
public:
    ScopedLevelHandSimUnpause(void* level, Anchors const& a, bool needed) : mLevel(level) {
        if (needed) (void)platform::android::detail::tryBeginLevelSimUnpause(level, a, &mSetter);
    }
    ~ScopedLevelHandSimUnpause() {
        if (mSetter && mLevel) mSetter(mLevel, true);
    }
    ScopedLevelHandSimUnpause(ScopedLevelHandSimUnpause const&)            = delete;
    ScopedLevelHandSimUnpause& operator=(ScopedLevelHandSimUnpause const&) = delete;

private:
    void* mLevel{};
    void (*mSetter)(void*, bool){};
};

// Temporarily set the observer's ActorGameTypeComponent to Spectator (6) so native
// _renderItemInHand skips the observer hand while still running ItemInHandRenderer::overlayRender
// and FullScreenEffectRenderer::render (matching Windows).
class ScopedObserverSpectatorGameType {
public:
    explicit ScopedObserverSpectatorGameType(void* player) noexcept : mPlayer(player) {
        if (!isSanePtr(player)) return;
        auto const snap = gameTypeComponent(player);
        if (!snap.valid()) return;
        mSaved = snap;
        mValid = true;
        if (snap.value != platform::android::detail::kGameTypeSpectator) {
            writeField(snap.component, 0, platform::android::detail::kGameTypeSpectator);
        }
    }
    ~ScopedObserverSpectatorGameType() noexcept {
        if (!mValid || mSaved.value == platform::android::detail::kGameTypeSpectator) return;
        auto const cur = gameTypeComponent(mPlayer);
        if (cur.valid() && mSaved.sameEntity(cur)) {
            writeField(cur.component, 0, mSaved.value);
        }
    }
    [[nodiscard]] bool valid() const noexcept { return mValid; }

    ScopedObserverSpectatorGameType(ScopedObserverSpectatorGameType const&)            = delete;
    ScopedObserverSpectatorGameType& operator=(ScopedObserverSpectatorGameType const&) = delete;

private:
    void*                     mPlayer{};
    GameTypeComponentSnapshot mSaved{};
    bool                      mValid{};
};

// Mirrors Windows ReplayFirstPersonHandHooks.cpp::ScopedObserverBob: swap WalkDistComponent,
// PlayerBobComponent, and Mob::mOTilt / mTilt from subject onto observer for one bobView call.
class ScopedObserverBob {
public:
    struct PairData {
        float a{};
        float b{};
    };
    static_assert(sizeof(PairData) == 8);
    static constexpr uint32_t kWalkDistComponentId  = 0xCF59BFCFu;
    static constexpr uint32_t kPlayerBobComponentId = 0x21AB4526u;
    static_assert(fnv1a32("WalkDistComponent") == kWalkDistComponentId);
    static_assert(fnv1a32("PlayerBobComponent") == kPlayerBobComponentId);

    ScopedObserverBob(void* observer, void* subject, Anchors const& a) noexcept
    : mObserver(observer), mOTiltOff(a.mobOTiltOff), mTiltOff(a.mobTiltOff) {
        if (!isSanePtr(observer) || !isSanePtr(subject) || mOTiltOff < 0 || mTiltOff < 0) return;
        PairData obsWalk{}, obsBob{}, subWalk{}, subBob{};
        void* const obsWalkPtr = probePair(observer, kWalkDistComponentId, obsWalk);
        void* const obsBobPtr  = probePair(observer, kPlayerBobComponentId, obsBob);
        if (!obsWalkPtr || !obsBobPtr) return;
        if (!probePair(subject, kWalkDistComponentId, subWalk)
            || !probePair(subject, kPlayerBobComponentId, subBob)) return;
        if (!validPair(obsWalk) || !validPair(obsBob) || !validPair(subWalk) || !validPair(subBob)) return;
        float obsOTilt{}, obsTilt{}, subOTilt{}, subTilt{};
        if (!readComponentMemory(mc::stripTag(observer) + static_cast<uintptr_t>(mOTiltOff), sizeof(float), &obsOTilt)
            || !readComponentMemory(mc::stripTag(observer) + static_cast<uintptr_t>(mTiltOff), sizeof(float), &obsTilt)
            || !readComponentMemory(mc::stripTag(subject) + static_cast<uintptr_t>(mOTiltOff), sizeof(float), &subOTilt)
            || !readComponentMemory(mc::stripTag(subject) + static_cast<uintptr_t>(mTiltOff), sizeof(float), &subTilt))
            return;
        if (!std::isfinite(obsOTilt) || !std::isfinite(obsTilt) || !std::isfinite(subOTilt)
            || !std::isfinite(subTilt)) return;
        mSavedWalk  = obsWalk;
        mSavedBob   = obsBob;
        mSavedOTilt = obsOTilt;
        mSavedTilt  = obsTilt;
        mActive     = true;
        writeField(obsWalkPtr, 0, subWalk);
        writeField(obsBobPtr, 0, subBob);
        writeField(observer, mOTiltOff, subOTilt);
        writeField(observer, mTiltOff, subTilt);
    }

    ~ScopedObserverBob() noexcept {
        if (!mActive || !isSanePtr(mObserver)) return;
        PairData unused{};
        if (void* obsWalkPtr = probePair(mObserver, kWalkDistComponentId, unused))
            writeField(obsWalkPtr, 0, mSavedWalk);
        if (void* obsBobPtr = probePair(mObserver, kPlayerBobComponentId, unused))
            writeField(obsBobPtr, 0, mSavedBob);
        writeField(mObserver, mOTiltOff, mSavedOTilt);
        writeField(mObserver, mTiltOff, mSavedTilt);
    }

    ScopedObserverBob(ScopedObserverBob const&)            = delete;
    ScopedObserverBob& operator=(ScopedObserverBob const&) = delete;

private:
    static bool validPair(PairData const& p) noexcept {
        return std::isfinite(p.a) && std::isfinite(p.b);
    }
    static void* probePair(void* actor, uint32_t id, PairData& out) noexcept {
        void* ptr{};
        auto const reader = [&](uintptr_t address, size_t size, void* dst) {
            if (!readComponentMemory(address, size, dst)) return false;
            if (dst == &out && mc::stripTag(address) % alignof(float) == 0)
                ptr = reinterpret_cast<void*>(address);
            return true;
        };
        auto const probe = platform::android::probeEntityComponentBytes(
            reader, mc::stripTag(actor), id, sizeof(PairData), 0, &out, sizeof(PairData)
        );
        return probe.stage == ProbeStage::ok ? ptr : nullptr;
    }

    void*    mObserver{};
    int32_t  mOTiltOff{-1};
    int32_t  mTiltOff{-1};
    PairData mSavedWalk{};
    PairData mSavedBob{};
    float    mSavedOTilt{};
    float    mSavedTilt{};
    bool     mActive{};
};

void bobViewDetour(void* lrp, void* view, float alpha) {
    auto orig = reinterpret_cast<decltype(&bobViewDetour)>(loadOrigPtr(bobViewOriginal));
    if (!orig) return;
    auto& rt = runtime();
    if (!presentationHooks.active || presentationHooks.closing || presentationHooks.restorePending
        || rt.isStopping() || !rt.isOnGameThread() || !rt.isInWorld()) {
        orig(lrp, view, alpha);
        return;
    }
    auto&       c      = activeContext();
    auto const& a      = rt.anchors();
    auto const& o      = c.presentation.observer;
    if (!c.presentationGuard || !o.followActive || c.presentation.camera.thirdPerson
        || *c.presentationGuard != currentGuard(c) || a.mobOTiltOff < 0 || a.mobTiltOff < 0) {
        orig(lrp, view, alpha);
        return;
    }
    void* const player  = localPlayer(c, a);
    void* const level   = presentationLevel(c, *c.presentationGuard, a);
    void* const subject = level ? subjectPlayer(level, o, a) : nullptr;
    if (!isSanePtr(player) || !isSanePtr(subject) || mc::stripTag(player) == mc::stripTag(subject)) {
        orig(lrp, view, alpha);
        return;
    }
    // The subject's walk distance advances per replay tick; native alpha only matches replay at 1x.
    if (auto const context = keyframe::currentCameraTimelineRenderContext(); context && context->time.isValid()) {
        auto const tick = context->time.requiredAppliedTick();
        alpha = std::clamp(
            static_cast<float>(context->time.value() - static_cast<long double>(tick - 1)), 0.0f, 1.0f
        );
    }
    ScopedObserverBob swap(player, subject, a);
    orig(lrp, view, alpha);
}

void* renderHandsDetour(void* screen, void* context, void* arg2) {
    auto orig = reinterpret_cast<decltype(&renderHandsDetour)>(loadOrigPtr(handRenderOriginal));
    if (!orig) return nullptr;
    auto& rt = runtime();
    if (mInFirstPersonHandPass || !presentationHooks.active || presentationHooks.closing
        || presentationHooks.restorePending || rt.isStopping() || !rt.isOnGameThread() || !rt.isInWorld()
        || !isSanePtr(screen) || !isSanePtr(context)) {
        return orig(screen, context, arg2);
    }
    auto&       c      = activeContext();
    auto const& a      = rt.anchors();
    auto const& o      = c.presentation.observer;
    void* const player = localPlayer(c, a);
    if (!c.presentationGuard || !o.followActive || c.presentation.camera.thirdPerson || !observerBindingsReady(a)
        || !isSanePtr(player) || *c.presentationGuard != currentGuard(c)) {
        return orig(screen, context, arg2);
    }
    struct RenderGuard {
        RenderGuard() { mInFirstPersonHandPass = true; }
        ~RenderGuard() { mInFirstPersonHandPass = false; }
    } guard;
    auto hideHandKeepOverlays = [&]() -> void* {
        ScopedObserverSpectatorGameType spectator(player);
        if (!spectator.valid()) return nullptr;
        return orig(screen, context, arg2);
    };
    if (presentationHooks.mHideFirstPersonHands) return hideHandKeepOverlays();
    auto fail = [&](char const* reason) -> void* {
        static thread_local std::chrono::steady_clock::time_point nextWarning{};
        auto const now = std::chrono::steady_clock::now();
        if (now >= nextWarning) {
            nextWarning = now + std::chrono::seconds(5);
            __android_log_print(ANDROID_LOG_WARN, "Playback", "%s; using native hands", reason);
        }
        return orig(screen, context, arg2);
    };
    void* const level = presentationLevel(c, *c.presentationGuard, a);
    auto subject = subjectPlayer(level, o, a);
    bool const sleeping = subject && subjectSleeping(subject, a);
    auto const overlay  = publishOverlayFollow(c, subject, sleeping);
    if (core::replay::evaluateHandPassSelection({.subjectSleeping = sleeping || overlay.viewWeight > 0.0f}).hideHand)
        return hideHandKeepOverlays();
    if (!subject) return fail("hand: subject identity");
    InventoryView local;
    if (!local.resolve(player, a)) return fail("hand: inventory");
    auto const mode = subjectHandGameType(subject, a);
    if (core::replay::evaluateHandPassSelection({.subjectGameType = mode}).hideHand)
        return hideHandKeepOverlays();
    std::optional<NativeStack>    recordedHand;
    std::optional<ScopedHandPass> pass(std::in_place, c, local, a);
    void const*                   carried{};
    // The recorder uses the observer's packet-fed inventory and the confirmed HUD selection.
    if (!o.followingRecorder && !local.setCarried) return fail("hand: carried setter");
    uint64_t const subjectId = actorRuntimeId(subject);
    auto item = o.followingRecorder ? std::nullopt : observedHand(c, subject, a, false, subjectId);
    using ItemSource = core::replay::ReplayHandItemSource;
    auto const source = core::replay::resolveReplayHandItemSource(o.followingRecorder, item.has_value());
    if (source != ItemSource::LocalInventory) {
        if (source == ItemSource::ObservedEquipment) {
            recordedHand.emplace(a, *item);
            carried = recordedHand->stack.bytes;
            item.reset();
        } else {
            InventoryView remote;
            if (!remote.resolve(subject, a) || local.container == remote.container)
                return fail("hand: subject inventory");
            carried = remote.get(remote.container, remote.selected);
        }
        auto tag = saveStack(local.get(local.container, local.selected), a);
        if (!isSanePtr(carried) || !tag) return fail("hand: carried item");
        pass->saved.emplace(a, tag);
        pass->savedTag.emplace(std::move(tag));
    }
    if (auto error = pass->apply(subject, subjectId, carried, mode, a)) {
        pass.reset(); // Roll back any partial mode change before calling the native renderer.
        return fail(error);
    }
    ScopedObserverHandRenderer handRendererGuard(
        cachedActorRenderDispatcher(c.presentationGuard->sessionId), player, subject, a
    );
    void const* const activeHand = carried ? carried : local.get(local.container, local.selected);
    bool const bareHand = tryIsStackNull(activeHand, a).value_or(true);
    bool subjectUsingItem = pass->borrowedUse.item != 0 && pass->borrowedUse.duration > 0;
    bool subjectBlocking = false;
    bool subjectTransitionBlocking = false;
    if (isCodePtrInImage(a.entityGetStatusFlagVa, a)) {
        auto const getFlag = reinterpret_cast<bool (*)(void const*, int)>(mc::stripTag(a.entityGetStatusFlagVa));
        void const* const subjectFlagCtx = static_cast<std::byte const*>(subject) + sizeof(void*);
        subjectUsingItem = subjectUsingItem
            || getFlag(subjectFlagCtx, static_cast<int>(core::protocol::kActorFlagUsingItem));
        subjectBlocking = getFlag(subjectFlagCtx, static_cast<int>(core::protocol::kActorFlagBlocking));
        subjectTransitionBlocking =
            getFlag(subjectFlagCtx, static_cast<int>(core::protocol::kActorFlagTransitionBlocking));
    }
    static thread_local core::replay::HandSimUnpauseGate handSimUnpauseGate{};
    bool needSimUnpause = false;
    if (bareHand || subjectUsingItem || subjectBlocking || subjectTransitionBlocking) {
        bool simPaused = false, levelPaused = false, seekPending = false;
        {
            std::lock_guard lock(c.mutex);
            if (auto* editor = c.editorContext) {
                auto const flags = editor->previewFlags();
                simPaused        = flags.paused;
                seekPending      = flags.seekPending;
            }
            simPaused   = simPaused || c.simulation.paused;
            levelPaused = c.simulation.levelPaused;
            seekPending = seekPending || c.seekPending.value_or(false);
        }
        core::replay::HandSimUnpauseKey key{
            .session            = c.presentationGuard->sessionId,
            .resetToken         = handSimUnpauseResetToken.load(std::memory_order_acquire),
            .player             = mc::stripTag(player),
            .subject            = mc::stripTag(subject),
            .bareHand           = bareHand,
            .usingItem          = subjectUsingItem,
            .blocking           = subjectBlocking,
            .transitionBlocking = subjectTransitionBlocking,
            .paused             = simPaused,
            .levelPaused        = levelPaused,
            .seekPending        = seekPending,
        };
        key.skin = pass->appliedSkinPtr;
        if (a.mobSwingingOff >= 0 && a.mobSwingTimeOff >= 0 && a.mobAttackAnimOff >= 0 && a.mobOAttackAnimOff >= 0) {
            if (auto swing = pass->readSwing(subject)) {
                key.swinging  = swing->swinging;
                key.hand      = swing->hand;
                key.swingTime = swing->time;
                key.attack    = swing->attack;
            }
        }
        needSimUnpause = handSimUnpauseGate.shouldUnpause(key);
    } else {
        handSimUnpauseGate.reset();
    }
    ScopedLevelHandSimUnpause simUnpauseGuard(level, a, needSimUnpause);
    return orig(screen, context, arg2);
}
#endif

bool ensureHandRenderHook(Anchors const& a) {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    static HookHandle hook;
    static std::atomic_bool installed{};
    static HookHandle bobHook;
    static std::atomic_bool bobInstalled{};
    if (isCodePtrInImage(a.levelRendererPlayerBobViewVa, a) && a.mobOTiltOff >= 0 && a.mobTiltOff >= 0
        && !loadOrigPtr(bobViewOriginal)) {
        (void)installDetour(a.levelRendererPlayerBobViewVa, a, hookEntry<&bobViewDetour>(),
                            bobViewOriginal, bobHook, bobInstalled, "LevelRendererPlayer::bobView");
    }
    if (!isCodePtrInImage(a.inGamePlayScreenRenderItemInHandVa, a)
        || a.inGamePlayScreenRenderItemInHandVa == a.inGamePlayScreenShouldRenderItemInHandVa) return false;
    if (loadOrigPtr(handRenderOriginal)) return true;
    return installDetour(a.inGamePlayScreenRenderItemInHandVa, a, hookEntry<&renderHandsDetour>(),
                         handRenderOriginal, hook, installed, "InGamePlayScreen::_renderItemInHand");
#else
    return false;
#endif
}

char const* mirrorObserver(
    Context& c, ObserverState const& o, Anchors const& a, void** outSubject = nullptr
) {
    if (outSubject) *outSubject = nullptr;
    auto& saved = nativeBaseline();
    if (!o.mirrorHud && !o.mirrorSkin && !saved.player) return nullptr;
    auto player = localPlayer(c, a);
    if (!player) return "inventory: local player";
    auto const observer = o.mirrorHud || saved.hud || saved.modeLease.hasAnyLease() ? actorRuntimeId(player) : 0;
    saved.discardReplacedPlayer(player, observer);
    auto const owner = makeObserverOwner(c, player, observer);
    if ((o.mirrorHud || saved.hud || saved.modeLease.hasAnyLease()) && !owner.valid())
        return "inventory: observer identity";
    if (saved.modeLease.discardIfOwnerChanged(owner)) saved.clearPlayer();
    if (!o.mirrorHud && !o.mirrorSkin && !saved.player) return nullptr;
    InventoryView local;
    if ((o.mirrorHud || saved.hud || saved.handRestoreError()) && !local.resolve(player, a))
        return "inventory: observer slots";
    if (saved.handRestoreError()) {
        if (!saved.restoreHand(local, a)) return saved.handRestoreError();
        saved.modeLease.markHandRestored();
    }
    if (saved.skin || saved.hud) {
        auto const& previous = c.presentation.observer;
        auto const reuse = core::replay::evaluateObserverMirrorReuse({
            .ownerMatches    = mc::stripTag(saved.player) == mc::stripTag(player)
                            && (!saved.hud || saved.modeLease.owner().matches(owner)),
            .subjectMatches  = previous.subjectActorId == o.subjectActorId
                            && previous.followedRuntimeId == o.followedRuntimeId,
            .recorderMatches = previous.followingRecorder == o.followingRecorder,
            .skinFlagMatches = bool(saved.skin) == o.mirrorSkin,
            .hudFlagMatches  = bool(saved.hud) == o.mirrorHud,
        });
        if (reuse == core::replay::ObserverMirrorReuseAction::FullRestoreThenApply) {
            auto const guard = c.presentationGuard;
            if (auto error = saved.restoreMirror(c, player, local, a)) return error;
            // Native restore can re-enter and change the receiver, mode or selected slot.
            if (o.mirrorHud || o.mirrorSkin) {
                if (guard != c.presentationGuard || guard != currentGuard(c) || localPlayer(c, a) != player
                    || (observer && actorRuntimeId(player) != observer)) return "inventory: observer changed";
                local = {};
                if (o.mirrorHud && !local.resolve(player, a)) return "inventory: observer slots";
            }
        }
    }
    auto subject = o.mirrorHud || o.mirrorSkin ? subjectPlayer(c.level.load(), o, a) : nullptr;
    if ((o.mirrorHud || o.mirrorSkin) && !subject) return "subject: unresolved or conflicting IDs";
    uint64_t const subjectId = (o.mirrorHud && subject) ? actorRuntimeId(subject) : 0;
    ScopedMcSharedPtr                  targetSkin{Runtime::RawSharedPtr{}};
    std::unique_ptr<ScopedMcSharedPtr> skin;
    std::optional<McTagOwner>          targetOffhand;
    if (o.mirrorSkin) {
        if (!retainSkin(subject, a, targetSkin)) return "skin: subject";
        if (!saved.skin) {
            skin = std::make_unique<ScopedMcSharedPtr>(Runtime::RawSharedPtr{});
            if (!retainSkin(player, a, *skin)) return "skin: observer baseline";
        }
    }
    if (o.mirrorHud) {
        if (!local.setMode) return "mode: Player setter unavailable";
        if (local.setOffhand && !o.followingRecorder) targetOffhand = observedOffhand(c, subject, a, subjectId);
        if (saved.hud && saved.hud->offhand && !local.setOffhand) return "hand: offhand setter";
        if (!saved.hud) {
            saved.hud                 = std::make_unique<SavedHud>();
            saved.hud->mode           = saved.modeLease.logicalBaseline(owner).value_or(local.mode);
            saved.hud->hotbarWritable = local.setItem != nullptr;
            saved.hud->armorWritable  = local.setArmor != nullptr;
        }
        // Publish the owner and baseline before any native selection or stack mutation.
        saved.player = player;
        if (local.setOffhand && !o.followingRecorder && !saved.hud->offhand)
            saved.hud->offhand = observedOffhand(c, player, a, observer);
        auto const hidden     = visuals::isHudElementHiddenNow(visuals::HudElement::Hotbar);
        auto       targetMode = subjectMode(subject, a, o.followingRecorder, hidden);
        saved.hud->localId = observer;
        auto& air = saved.hud->airMirror;
        air.capture(c, player, observer);
        air.drivenMode = targetMode.value_or(saved.hud->mode);
        saved.modeLease.beginHud(owner, local.mode);
    }
    HudEquipment snapshot;
    for (auto step : core::replay::kObserverHudApplyOrder) {
        if (!o.mirrorHud && step != HudStep::Skin) continue;
        switch (step) {
        case HudStep::Mode:
            // Keep the local player in Spectator; flipping Player::setPlayerGameType toggles
            // HasCollision and rebuilds LevelCuller (blank frames + chunk rebuild).
            break;
        case HudStep::Skin:
            if (skin) saved.skin = std::move(skin);
            saved.player = subject ? player : nullptr;
            if (o.mirrorSkin) {
                auto current = playerField(player, a.playerGetSkinVa, a.playerSkinOff, a);
                if (!current) return "skin: observer reference";
                if (mc::stripTag(readField<void*>(current, 0)) != mc::stripTag(targetSkin.sp.ptr))
                    applySkin(player, a, targetSkin);
            }
            break;
        case HudStep::Offhand: saved.hud->mirrorOffhand(local, a, targetOffhand); break;
        case HudStep::Air:
            if (auto error = saved.hud->mirrorAir(c, local, subject, observer, subjectId, snapshot)) return error;
            break;
        case HudStep::HotbarAndSelection:
            if (o.followingRecorder) {
                if (!local.syncSelection(a, saved.hud->selection, o.recordedHotbarSlot, false))
                    return "inventory: selection rejected";
            } else if (auto error = saved.hud->mirrorHotbar(
                           c, local, subject, subjectId, a, saved.hotbars, o.recordedHotbarSlot
                       )) {
                return error;
            }
            break;
        case HudStep::Armor:
            if (auto error = saved.hud->mirrorArmor(c, local, a, snapshot)) return error;
            break;
        case HudStep::Attributes:
            if (auto error = saved.hud->mirrorAttributes(snapshot)) return error;
            break;
        }
    }
    if (outSubject) *outSubject = subject;
    return nullptr;
}

bool usesCerealDescriptor(Runtime& rt) {
    static std::atomic<int> cached{-1};
    int const               val = cached.load(std::memory_order_acquire);
    if (val >= 0) return val != 0;
    ScopedMcSharedPtr sp(rt.createNativePacket(core::protocol::PacketIds::PlayerEquipment));
    if (!isSanePtr(sp.sp.ptr)) return false;
    auto const empty  = rt.writeNativePacket(sp.sp.ptr);
    bool const cereal = empty.size() >= 12;
    cached.store(cereal ? 1 : 0, std::memory_order_release);
    return cereal;
}

std::optional<std::pair<bool, std::string>> inventorySlotLayout(Runtime& rt, bool cereal) {
    static std::mutex                                  mutex;
    static std::optional<std::pair<bool, std::string>> cached;
    std::lock_guard                                    lock(mutex);
    if (cached) return cached;
    ScopedMcSharedPtr sp(rt.createNativePacket(50));
    if (!isSanePtr(sp.sp.ptr)) return std::nullopt;
    auto const             body = rt.writeNativePacket(sp.sp.ptr);
    std::string_view const air  = cereal ? std::string_view("\0\0\0\0\0\0\0\0", 8) : std::string_view("\0", 1);
    auto                   tryParse = [&](bool fixedContainerByte) -> std::optional<std::pair<bool, std::string>> {
        try {
            world::internal::UpdateReader in{body};
            if (fixedContainerByte) (void)in.fixed<uint8_t>();
            else (void)in.word();
            (void)in.word();
            if (!in.bytes.ends_with(air)) return std::nullopt;
            in.bytes.remove_suffix(air.size());
            return std::pair<bool, std::string>{fixedContainerByte, std::string(in.bytes)};
        } catch (world::internal::BadUpdate const&) {
            return std::nullopt;
        }
    };
    cached = tryParse(false);
    if (!cached) cached = tryParse(true);
    return cached;
}

std::optional<std::string> inventoryContentTrailer(Runtime& rt, bool cereal) {
    static std::mutex                                mutex;
    static std::array<std::optional<std::string>, 2> cached{};
    size_t const                                     idx = cereal ? 1u : 0u;
    std::lock_guard                                  lock(mutex);
    if (cached[idx]) return cached[idx];
    ScopedMcSharedPtr sp(rt.createNativePacket(49));
    if (!isSanePtr(sp.sp.ptr)) return std::nullopt;
    auto const body = rt.writeNativePacket(sp.sp.ptr);
    try {
        world::internal::UpdateReader in{body};
        (void)in.word();
        if (in.word() != 0) return std::nullopt;
        size_t const expected = cereal ? 10u : 3u;
        if (in.bytes.size() != expected) return std::nullopt;
        cached[idx] = std::string(in.bytes);
    } catch (world::internal::BadUpdate const&) {
        return std::nullopt;
    }
    return cached[idx];
}

SavedItemTag decodeDivertedDescriptor(
    Context& c, WorldGuard g, Runtime& rt, void* level, world::internal::UpdateReader& in, bool cereal,
    Anchors const& a
) {
    using world::internal::appendFixed;
    using world::internal::appendNbtString;
    using world::internal::BadUpdate;
    using world::internal::compoundHeader;
    using world::internal::transcodeTag;
    int32_t                       id      = 0;
    uint16_t                      count   = 0;
    uint32_t                      damage  = 0;
    uint32_t                      blockId = 0;
    world::internal::UpdateReader extra{{}};
    if (cereal) {
        id                             = static_cast<int32_t>(in.fixed<int16_t>());
        count                          = in.fixed<uint16_t>();
        damage                         = in.word();
        auto const hasStackNetworkId   = in.fixed<uint8_t>();
        if (hasStackNetworkId > 1) throw BadUpdate{};
        if (hasStackNetworkId) in.integer();
        blockId = in.word();
        extra   = world::internal::UpdateReader{in.take(in.word())};
        if (!id) {
            if (count || damage || hasStackNetworkId || blockId || !extra.bytes.empty()) throw BadUpdate{};
            return {{nullptr, nullptr}, {}, ItemFingerprintKind::Air};
        }
    } else {
        id = in.integer();
        if (!id) return {{nullptr, nullptr}, {}, ItemFingerprintKind::Air};
        count                        = in.fixed<uint16_t>();
        damage                       = in.word();
        auto const hasStackNetworkId = in.fixed<uint8_t>();
        if (hasStackNetworkId > 1) throw BadUpdate{};
        if (hasStackNetworkId) in.integer();
        blockId = static_cast<uint32_t>(in.integer());
        extra   = world::internal::UpdateReader{in.take(in.word())};
    }
    auto const name = world::internal::itemName(c, g, id);
    if (name.empty() || !count || count > UINT8_MAX || damage > UINT16_MAX) throw BadUpdate{};
    std::string bytes("\x0a\x00\x00", 3);
    auto        field = [&](uint8_t type, std::string_view key) {
        appendFixed(bytes, type);
        appendNbtString(bytes, key);
    };
    field(8, "Name");
    appendNbtString(bytes, name);
    field(1, "Count");
    appendFixed(bytes, static_cast<uint8_t>(count));
    field(2, "Damage");
    appendFixed(bytes, static_cast<uint16_t>(damage));
    if (blockId) {
        if (!isSanePtr(level)) throw BadUpdate{};
        auto const block = world::internal::saveBlock(rt, level, blockId);
        if (block.size() < 4) throw BadUpdate{};
        field(10, "Block");
        bytes.append(block, 3);
    }
    if (!extra.bytes.empty()) {
        auto const marker = extra.fixed<uint16_t>();
        if (marker) {
            if (marker == UINT16_MAX && extra.fixed<uint8_t>() != 1) throw BadUpdate{};
            compoundHeader(extra, false);
            field(10, "tag");
            transcodeTag(extra, bytes, 10, false);
        }
        for (auto const key : {"CanPlaceOn", "CanDestroy"}) {
            auto n = extra.fixed<uint32_t>();
            if (!n) continue;
            if (n > extra.bytes.size() / 2) throw BadUpdate{};
            field(9, key);
            appendFixed(bytes, uint8_t{8});
            appendFixed(bytes, n);
            while (n--) appendNbtString(bytes, extra.take(extra.fixed<uint16_t>()));
        }
        if (name == "minecraft:shield" && extra.bytes.size() == 8) (void)extra.fixed<int64_t>();
        if (!extra.bytes.empty()) throw BadUpdate{};
    }
    bytes.push_back('\0');
    auto source = readPersistentTag(a, bytes);
    if (!source) return {};
    NativeStack stack(a, source);
    if (auto const isNull = tryIsStackNull(stack.stack.bytes, a); !isNull || *isNull) return {};
    auto tag = saveStack(stack.stack.bytes, a);
    if (!tag) return {};
    auto fp = fingerprintTag(tag, a);
    if (!fp.isKnown()) return {};
    return {std::move(tag), std::move(fp.bytes), fp.kind};
}

std::optional<bool> divertRecordedHudPacketImpl(Context& c, WorldGuard g, uint16_t id, std::string_view payload) {
    constexpr uint16_t kPlayerHotbarId = 48, kInventoryContentId = 49, kInventorySlotId = 50;
    if (id != kPlayerHotbarId && id != kInventoryContentId && id != kInventorySlotId) return std::nullopt;
    auto& saved = nativeBaseline();
    if (!saved.hud || !saved.player) return std::nullopt;
    {
        std::lock_guard lock(c.mutex);
        if (c.presentationGuard != g || !c.presentation.observer.mirrorHud
            || c.presentation.observer.followingRecorder)
            return std::nullopt;
    }
    auto&       rt = runtime();
    auto const& a  = rt.anchors();
    if (!rt.isOnGameThread() || !observerBindingsReady(a)) return std::nullopt;
    void* const player = localPlayer(c, a);
    if (!player || mc::stripTag(player) != mc::stripTag(saved.player)) return std::nullopt;
    auto& hud = *saved.hud;
    if (hud.localId && actorRuntimeId(player) != hud.localId) return std::nullopt;

    auto applyHotbarSlot = [&](int slot, SavedItemTag item) {
        auto const      index     = static_cast<size_t>(slot);
        auto&           slotState = hud.mirror.hotbar[index];
        ItemFingerprint liveFp{};
        if (!slotState.dirty) {
            InventoryView local;
            if (local.resolve(player, a))
                liveFp = saveItemTag(local.get(local.container, slot), a).fingerprint();
        }
        auto targetFp             = item.fingerprint();
        hud.savedHotbar[index]    = std::move(item);
        hud.mirror.hotbarMirrored = true;
        core::replay::recordDivertedBaseline(slotState, liveFp, std::move(targetFp));
    };

    auto markArmorDiverted = [&](int slot, ItemFingerprint baselineFp) {
        auto&           slotState = hud.mirror.armor[slot];
        ItemFingerprint liveFp{};
        if (!slotState.dirty) {
            if (auto const* livePtr = mc::readActorArmorSlotItem(player, slot, a))
                liveFp = saveItemTag(livePtr, a).fingerprint();
        }
        return core::replay::recordDivertedBaseline(slotState, liveFp, std::move(baselineFp));
    };

    auto markOffhandDiverted = [&](ItemFingerprint baselineFp) {
        auto&           slotState = hud.mirror.offhand;
        ItemFingerprint liveFp{};
        if (!slotState.dirty) {
            if (auto const* livePtr = mc::readActorOffhandSlotItem(player, a))
                liveFp = saveItemTag(livePtr, a).fingerprint();
        }
        return core::replay::recordDivertedBaseline(slotState, liveFp, std::move(baselineFp));
    };

    auto captureArmorBaseline = [&](int targetSlot, McTagOwner&& tag, ItemFingerprint const& fp,
                                    std::array<ItemFingerprint, core::replay::kArmorSlotCount>* outFps)
        -> std::optional<ArmorTags> {
        return captureLiveArmorBaseline(player, a, hud.mirror.armor, targetSlot, std::move(tag), fp, outFps);
    };

    auto appendWord = [](std::string& out, uint32_t value) {
        do {
            uint8_t byte = static_cast<uint8_t>(value & 0x7fu);
            value >>= 7u;
            if (value) byte |= 0x80u;
            out.push_back(static_cast<char>(byte));
        } while (value);
    };

    try {
        world::internal::UpdateReader in{payload};
        if (id == kPlayerHotbarId) {
            auto const selected  = in.word();
            auto const container = in.fixed<uint8_t>();
            auto const shouldSel = in.fixed<uint8_t>();
            auto const plan      = core::replay::evaluatePlayerHotbarDiversion(
                container, shouldSel, static_cast<int64_t>(selected), in.bytes.empty()
            );
            if (plan.outcome == core::replay::HudDiversionOutcome::Failed) return false;
            if (plan.outcome == core::replay::HudDiversionOutcome::FallThrough) return std::nullopt;
            if (!hud.hotbarWritable && !hud.mirror.anyHotbarDirty()) return std::nullopt;
            InventoryView local;
            int const     liveSelected = local.resolve(player, a) ? local.selected : -1;
            hud.mirror.selection.recordDivertedBaseline(liveSelected, plan.clampedSelected);
            hud.mirror.hotbarMirrored = true;
            return true;
        }

        bool const  cereal = usesCerealDescriptor(rt);
        void* const level  = c.level.load();
        if (id == kInventorySlotId) {
            auto const layout = inventorySlotLayout(rt, cereal);
            if (!layout) {
                auto       peekBytes = in.bytes;
                auto const cidOpt    = core::protocol::readVarUInt(peekBytes);
                if (!cidOpt || *cidOpt > UINT32_MAX) {
                    if (!hud.hotbarWritable && !hud.mirror.anyHotbarDirty() && !hud.armorWritable
                        && !hud.mirror.anyArmorDirty())
                        return std::nullopt;
                    return false;
                }
                auto const cid = static_cast<uint32_t>(*cidOpt);
                if (!core::replay::isHudDivertedContainer(cid)) return std::nullopt;
                if (cid == core::replay::kHudContainerInventory && !hud.hotbarWritable
                    && !hud.mirror.anyHotbarDirty())
                    return std::nullopt;
                if (cid == core::replay::kHudContainerArmor && !hud.armorWritable && !hud.mirror.anyArmorDirty())
                    return std::nullopt;
                return false;
            }
            auto const container = layout->first ? static_cast<uint32_t>(in.fixed<uint8_t>()) : in.word();
            auto const slot      = in.word();
            auto const kind      = core::replay::classifyInventorySlotDiversion(container, slot);
            if (kind == core::replay::HudDiversionKind::None) return std::nullopt;
            if (kind == core::replay::HudDiversionKind::Hotbar && !hud.hotbarWritable
                && !hud.mirror.anyHotbarDirty())
                return std::nullopt;
            if (kind == core::replay::HudDiversionKind::Armor && !hud.armorWritable && !hud.mirror.anyArmorDirty())
                return std::nullopt;
            if (in.take(layout->second.size()) != layout->second) return false;
            auto item = decodeDivertedDescriptor(c, g, rt, level, in, cereal, a);
            if (!in.bytes.empty() || !item.isKnown() || !makeAirIfNull(item, a)) return false;
            if (kind == core::replay::HudDiversionKind::Hotbar) {
                applyHotbarSlot(static_cast<int>(slot), std::move(item));
            } else if (kind == core::replay::HudDiversionKind::Armor) {
                auto const armorSlot = static_cast<int>(slot);
                auto       itemFp    = item.fingerprint();
                if (!hud.baselineArmor) {
                    std::array<ItemFingerprint, core::replay::kArmorSlotCount> capturedFps{};
                    auto baseline = captureArmorBaseline(armorSlot, std::move(item.tag), itemFp, &capturedFps);
                    if (!baseline) return false;
                    if (!markArmorDiverted(armorSlot, std::move(capturedFps[armorSlot]))) return false;
                    for (int s = 0; s < core::replay::kArmorSlotCount; ++s) {
                        if (s == armorSlot) continue;
                        hud.mirror.armor[s].baseline    = std::move(capturedFps[s]);
                        hud.mirror.armor[s].hasBaseline = hud.mirror.armor[s].baseline.isKnown();
                    }
                    hud.baselineArmor = std::move(*baseline);
                } else {
                    if (!markArmorDiverted(armorSlot, std::move(itemFp))) return false;
                    (*hud.baselineArmor)[slot] = std::move(item.tag);
                }
            } else {
                auto itemFp = item.fingerprint();
                if (!markOffhandDiverted(std::move(itemFp))) return false;
                hud.offhand = std::move(item.tag);
            }
            return true;
        }

        // InventoryContent (49): validate the entire batch before forwarding extra slots or mutating baseline.
        auto const container = in.word();
        if (!core::replay::isHudDivertedContainer(container)) return std::nullopt;
        auto const count = in.word();
        auto const split = core::replay::planInventoryContentDiversion(container, count);
        if (split.outcome == core::replay::HudDiversionOutcome::FallThrough) return std::nullopt;
        if (split.outcome == core::replay::HudDiversionOutcome::Failed) return false;
        if (split.kind == core::replay::HudDiversionKind::Hotbar && !hud.hotbarWritable
            && !hud.mirror.anyHotbarDirty())
            return std::nullopt;
        if (split.kind == core::replay::HudDiversionKind::Armor && !hud.armorWritable && !hud.mirror.anyArmorDirty())
            return std::nullopt;
        uint32_t const divertCount = split.divertedCount;
        std::vector<SavedItemTag>                          divertedItems;
        std::vector<std::pair<uint32_t, std::string_view>> forwardedSlots;
        divertedItems.reserve(divertCount);
        for (uint32_t slot = 0; slot < count; ++slot) {
            auto const slotStart = in.bytes;
            auto       item      = decodeDivertedDescriptor(c, g, rt, level, in, cereal, a);
            if (!item.isKnown()) return false;
            if (slot < divertCount) {
                if (!makeAirIfNull(item, a)) return false;
                divertedItems.push_back(std::move(item));
            } else {
                forwardedSlots.emplace_back(slot, slotStart.substr(0, slotStart.size() - in.bytes.size()));
            }
        }
        auto const trailer = inventoryContentTrailer(rt, cereal);
        if (!trailer || in.bytes != *trailer) return false;
        if (!forwardedSlots.empty()) {
            auto const slotLayout = inventorySlotLayout(rt, cereal);
            if (!slotLayout) return false;
            std::vector<std::string> packets;
            packets.reserve(forwardedSlots.size());
            for (auto const& [slot, raw] : forwardedSlots) {
                std::string pkt;
                pkt.reserve(2 + slotLayout->second.size() + raw.size());
                if (slotLayout->first) pkt.push_back(static_cast<char>(container));
                else appendWord(pkt, container);
                appendWord(pkt, slot);
                pkt.append(slotLayout->second);
                pkt.append(raw);
                packets.push_back(std::move(pkt));
            }
            for (auto const& pkt : packets) {
                if (!rt.injectPacketOnGameThread(kInventorySlotId, pkt)) return false;
            }
        }
        if (split.kind == core::replay::HudDiversionKind::Hotbar) {
            for (uint32_t slot = 0; slot < divertCount; ++slot)
                applyHotbarSlot(static_cast<int>(slot), std::move(divertedItems[slot]));
        } else if (split.kind == core::replay::HudDiversionKind::Armor) {
            std::array<ItemFingerprint, core::replay::kArmorSlotCount> fps{
                divertedItems[0].fingerprint(),
                divertedItems[1].fingerprint(),
                divertedItems[2].fingerprint(),
                divertedItems[3].fingerprint(),
            };
            for (auto const& fp : fps) {
                if (!fp.isKnown()) return false;
            }
            ArmorTags tags{
                std::move(divertedItems[0].tag),
                std::move(divertedItems[1].tag),
                std::move(divertedItems[2].tag),
                std::move(divertedItems[3].tag),
            };
            for (int slot = 0; slot < core::replay::kArmorSlotCount; ++slot) {
                if (!markArmorDiverted(slot, std::move(fps[slot]))) return false;
            }
            hud.baselineArmor = std::move(tags);
        } else {
            auto itemFp = divertedItems[0].fingerprint();
            if (!markOffhandDiverted(std::move(itemFp))) return false;
            hud.offhand = std::move(divertedItems[0].tag);
        }
        return true;
    } catch (world::internal::BadUpdate const&) {
        return false;
    } catch (...) {
        return false;
    }
}

bool finite(Vec3 p) { return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z); }
bool positionValid(Vec3 p, float yaw, float pitch) {
    return finite(p) && std::isfinite(yaw) && std::isfinite(pitch) && std::abs(pitch) <= 90;
}
Error invalid(char const* name) { return failure(ErrorCode::InvalidArgument, name, "Invalid presentation value"); }
core::replay::EnvironmentPresentationInput environmentInput(EnvironmentState const& e) {
    auto const rgb = e.solidSkyColor.value_or(Vec3{});
    return {
        .timeOfDay           = e.timeOfDay,
        .rainLevel           = e.rainLevel,
        .lightningLevel      = e.lightningLevel,
        .partialTickOverride = e.partialTickOverride,
        .hasSolidSky         = e.solidSkyColor.has_value(),
        .skyR                = rgb.x,
        .skyG                = rgb.y,
        .skyB                = rgb.z,
        .disableFog          = e.disableFog,
        .stopDaylightCycle   = e.stopDaylightCycle,
        .lockWeather         = e.lockWeather,
        .weatherMode         = e.weatherMode,
    };
}
void environmentVisuals(core::replay::EnvironmentPresentationInput const& e, bool envActive) {
    visuals::setReplayWeatherOverride(core::replay::resolveEffectiveWeatherMode(
        e.weatherMode, e.lockWeather, e.rainLevel.value_or(0.f), e.lightningLevel.value_or(0.f)
    ));
    visuals::setReplaySolidSky(e.hasSolidSky, core::replay::packSolidSkyRgb(e.skyR, e.skyG, e.skyB));
    if (e.timeOfDay)
        visuals::setReplayWorldTimeState(*e.timeOfDay, !e.stopDaylightCycle, e.partialTickOverride.value_or(0));
    visuals::setReplayWorldTimeOverride(e.timeOfDay);
    presentationHooks.partialTick = e.partialTickOverride.value_or(-1.f);
    visuals::setReplayWorldEnvActive(envActive);
}

// AndroidWeatherPin exposes only a bool. Inspect its registry invariants only on failure, without retrying the write.
char const* clockFailure(void* level, Anchors const& a) {
    auto manager = readField<void*>(level, a.levelTimeManagerOff);
    if (!isSanePtr(manager)) return "Invalid client time manager";
    if (a.tickTimeManagerClockCtrlOff >= 0
        && !isControlBlockAlive(readField<void*>(manager, a.tickTimeManagerClockCtrlOff)))
        return "Expired clock registry control block";
    auto registry = readField<void*>(manager, a.tickTimeManagerClockRegistryOff);
    if (!isSanePtr(registry)) return "Invalid client clock registry";
    struct Span { uintptr_t begin, end; };
    auto keys = readField<Span>(registry, a.worldClockRegistryKeysOff);
    if (!keys.begin || !keys.end) return "Null clock keys span";
    if (keys.end <= keys.begin) return "Empty or reversed clock keys span";
    if ((keys.end - keys.begin) % 8) return "Misaligned clock keys span";
    auto count = (keys.end - keys.begin) / 8;
    if (count > 4096) return "Clock key count exceeds limit";
    auto values = readField<Span>(registry, a.worldClockRegistryValuesOff);
    if (!values.begin || !values.end) return "Null clock values span";
    if (values.end <= values.begin) return "Empty or reversed clock values span";
    if ((values.end - values.begin) % 16) return "Misaligned clock values span";
    if ((values.end - values.begin) / 16 < count) return "Fewer clock values than keys";
    auto keyAt = [&](uintptr_t i) { return readField<uint64_t>(reinterpret_cast<void*>(keys.begin + i * 8), 0); };
    uintptr_t lo = 0, hi = count;
    while (lo < hi) {
        auto mid = lo + (hi - lo) / 2;
        if (keyAt(mid) < platform::android::kOverworldClockHash) lo = mid + 1;
        else hi = mid;
    }
    if (lo == count || keyAt(lo) != platform::android::kOverworldClockHash) return "Overworld clock key missing";
    auto entry = reinterpret_cast<void*>(values.begin + lo * 16);
    if (!isControlBlockAlive(readField<void*>(entry, 0))) return "Expired Overworld clock control block";
    if (!readField<void*>(entry, 8)) return "Null Overworld clock";
    return "Clock registry changed during failed write";
}

// Apply and restore inline so a queued override cannot outlive its baseline.
char const* writeEnvironment(
    Context& c, WorldGuard guard, core::replay::EnvironmentPresentationInput const& e, WorldSample const& baseline
) {
    auto& rt = runtime();
    if (!rt.isOnGameThread()) return "Game thread required";
    if (!rt.isInWorld()) return "No active world";
    if (guard != currentGuard(c)) return "World guard changed";
    if (rt.isDimensionTransitionScreenVisible()) return "Dimension transition screen visible";
    auto const& a = rt.anchors();
    char const* reason{};
    auto level = presentationLevel(c, guard, a, &reason);
    if (!level) return reason;

    // Include outgoing overrides for restoration. Sampling a baseline does not imply ownership of every field.
    auto const owned = core::replay::computeEnvironmentFieldOwnership(e, environmentInput(c.presentation.environment));
    void* weather{};
    if (owned.rain || owned.lightning) {
        if (owned.rain && a.weatherRainTargetOff < 0) return "Rain target offset unresolved";
        if (owned.lightning && a.weatherLightningTargetOff < 0) return "Lightning target offset unresolved";
        if (a.dimensionWeatherOff < 0) return "Dimension weather offset unresolved";
        auto lookup = reinterpret_cast<platform::android::GetDimensionFn>(
            resolveInstanceVtableFn(level, a.clientLevelGetDimensionSlot, a.clientLevelGetDimensionVa, a)
        );
        if (!lookup) return "ClientLevel::getDimension unavailable";
        auto dim = lookup(level, guard.dimensionId);
        if (!isSanePtr(dim.ptr)) return "Invalid environment dimension";
        weather = readField<void*>(dim.ptr, a.dimensionWeatherOff);
        if (!isSanePtr(weather)) return "Invalid dimension weather";
    }
    if (owned.time || owned.daylightCycle) {
        if (a.levelTimeManagerOff < 0) return "Level time manager offset unresolved";
        if (!platform::android::timeManagerReady(level, a.levelTimeManagerOff)) return "Null level time manager";
    }
    LevelSetTimeFn setTime{};
    if (owned.time) {
        if (!a.mcpeFound) return "Game image unavailable";
        if (a.levelSetTimeSlot < 0 || a.levelSetTimeSlot >= a.levelSlotCount) return "Invalid Level::setTime slot";
        if (!a.levelSetTimeVa) return "Level::setTime address unresolved";
        setTime = reinterpret_cast<LevelSetTimeFn>(resolveInstanceVtableFn(
            level, matches(level, a.vtableLevel) ? a.levelSetTimeSlot : -1, a.levelSetTimeVa, a
        ));
        if (!setTime) return "Level::setTime unavailable";
    }
    if (owned.daylightCycle) {
        auto stop = isCodePtrInImage(a.worldClockSetStoppedVa, a)
                      ? reinterpret_cast<platform::android::SetWorldClockStoppedFn>(mc::stripTag(a.worldClockSetStoppedVa))
                      : nullptr;
        if (!stop && a.worldClockStoppedFlagOff < 0) return "WorldClock setter and stopped flag unavailable";
        if (a.tickTimeManagerClockRegistryOff < 0) return "Clock registry offset unresolved";
        if (a.worldClockRegistryKeysOff < 0) return "Clock registry keys offset unresolved";
        if (a.worldClockRegistryValuesOff < 0) return "Clock registry values offset unresolved";
        if (!platform::android::setDaylightCycleStoppedInLevel(
                level, a.levelTimeManagerOff, a.tickTimeManagerClockCtrlOff, a.tickTimeManagerClockRegistryOff,
                a.worldClockRegistryKeysOff, a.worldClockRegistryValuesOff, a.worldClockStoppedFlagOff, stop,
                e.stopDaylightCycle || !baseline.daylightCycle
            )) return clockFailure(level, a);
    }
    if (setTime) setTime(level, e.timeOfDay.value_or(static_cast<int32_t>(baseline.timeOfDay)));
    if (owned.rain) writeField(weather, a.weatherRainTargetOff, e.rainLevel.value_or(baseline.rainLevel));
    if (owned.lightning)
        writeField(weather, a.weatherLightningTargetOff, e.lightningLevel.value_or(baseline.lightningLevel));
    return nullptr;
}
// Multiple detach callers can join the same restoration, including later game-tick retries.
struct RestoreFence {
    std::mutex              mutex;
    std::condition_variable done;
    uint64_t                completed{};
    bool                    detachCancel{};
};

RestoreFence& restoreFence() {
    static auto* fence = new RestoreFence;
    return *fence;
}

// Under the fence mutex, enum order gives cancellation priority over preservation and parking.
bool deferRestoreLocked(Context& c, ClearCameraMode mode) {
    c.restorePendingMode = std::max(c.restorePendingMode, mode);
    return !presentationHooks.restorePending.exchange(true);
}

void releaseCamera(Context& c, Runtime& rt, ClearCameraMode mode, bool cancelObserver) {
    rt.clearCameraOverride(&c, mode, cancelObserver);
}

void restorePresentationImpl(
    Context& c, ClearCameraMode mode, bool dimensionChangeOnly = false, bool* cancelOnSuccess = nullptr
) {
    auto& rt = runtime();
    auto& fence = restoreFence();
    if (!rt.isOnGameThread() && &c == &activeContext()) {
        using namespace std::chrono;
        auto const deadline = steady_clock::now() + milliseconds(500);
        std::unique_lock lock(fence.mutex);
        if (!presentationHooks.active || rt.isStopping()) {
            lock.unlock();
            if (mode == ClearCameraMode::RestoreAndCancel) cancelObserverTeleport(c);
            return;
        }
        auto const completed = fence.completed;
        if (mode == ClearCameraMode::RestoreAndCancel) fence.detachCancel = true;
        if (deferRestoreLocked(c, mode)) {
            lock.unlock();
            rt.enqueueGameThreadCallback([] { retryPendingPresentation(activeContext()); });
            lock.lock();
        }
        while (completed == fence.completed && !rt.isStopping() && steady_clock::now() < deadline) {
            fence.done.wait_until(lock, std::min(deadline, steady_clock::now() + milliseconds(10)));
        }
        return;
    }
    // A queued rollback can retain RestoreAndCancel for the camera without owning a server cancellation.
    bool const cancelRequested = !cancelOnSuccess && mode == ClearCameraMode::RestoreAndCancel;
    auto mergePendingMode = [&] {
        std::lock_guard lock(fence.mutex);
        mode = std::max(mode, c.restorePendingMode);
    };
    auto finish = [&] {
        if (cancelRequested) cancelObserverTeleport(c);
        if (&c != &activeContext()) return;
        std::unique_lock lock(fence.mutex);
        // A joined detach owns its cancellation even if the enclosing apply later fails.
        if (fence.detachCancel && !cancelRequested) {
            lock.unlock();
            cancelObserverTeleport(c);
            lock.lock();
            if (cancelOnSuccess) *cancelOnSuccess = false;
        }
        fence.detachCancel = false;
        c.restorePendingMode = ClearCameraMode::ParkAtPose;
        presentationHooks.restorePending = false;
        presentationHooks.active = false;
        ++fence.completed;
        fence.done.notify_all();
    };
    auto& saved = nativeBaseline();
    if (!c.presentationGuard) {
        if (rt.isOnGameThread() && !rt.isInWorld()) saved.clear();
        resetWorldEnvFrameCaches();
        mergePendingMode();
        return finish();
    }
    auto guard = *c.presentationGuard;
    auto const& a = rt.anchors();
    bool const sameSession = rt.isOnGameThread() && guard.generation == c.generation
                          && guard.sessionId == rt.worldSessionId() && !rt.isStopping();
    if (sameSession && rt.isInWorld()) {
        auto const current = currentGuard(c);
        auto const dimension = core::replay::evaluateObserverDimension(
            current.sessionId == guard.sessionId,
            current.dimensionId != guard.dimensionId,
            saved.modeLease.hasAnyLease(),
            dimensionChangeOnly,
            presentationHooks.restorePending,
            presentationHooks.closing
        );
        if (dimension.rebindGuard) {
            // Observer identity and fog are dimension-scoped; keep the other session baselines.
            if (dimension.discardPlayer) saved.clearPlayer();
            saved.hotbars.clear();
            resetWorldEnvFrameCaches();
            handSimUnpauseResetToken.fetch_add(1, std::memory_order_release);
            presentationHooks.overlayFollow.store({}, std::memory_order_release);
            presentationHooks.drivenHudGameType.store(-1, std::memory_order_release);
            {
                std::scoped_lock lock(c.mutex);
                c.presentationGuard = guard = current;
            }
            // A detach may have joined while the new guard was being published.
            if (dimension.retainSessionBaselines && !presentationHooks.restorePending && !presentationHooks.closing)
                return;
        }
    }
    saved.hotbars.clear();
    handSimUnpauseResetToken.fetch_add(1, std::memory_order_release);
    presentationHooks.reset();
    bool pending = false;
    if (sameSession && (saved.player || hasSavedWeatherFog(guard))) {
        auto level = presentationLevel(c, guard, a);
        if (saved.player && (!level || mirrorObserver(c, {}, a))) pending = true;
        if (hasSavedWeatherFog(guard)) {
            auto weather = level ? liveWeather(level, guard.dimensionId, a) : nullptr;
            if (!weather) pending = true;
            else applyWeatherFog(guard, weather, a, false, visuals::ReplayWeatherMode::Recorded);
        }
    }
    mergePendingMode();
    releaseCamera(c, rt, mode, /*cancelObserver=*/false);
    rt.clearEntityVisibility();
    rt.setFollowedSubjectHidden(0, 0);
    visuals::setHudHiddenForExport(false);
    presentationHooks.drivenHudGameType.store(-1, std::memory_order_release);
    rt.setForceHideHud(c.baselineHud);
    if (saved.perspective && rt.isOnGameThread()) {
        Perspective perspective;
        if (perspective.resolve(c, a, false)) {
            perspective.set(perspective.options, *saved.perspective);
            saved.perspective.reset();
        } else pending = true;
    }
    bool containerKeepOpen = false;
    {
        std::scoped_lock lock(c.mutex);
        containerKeepOpen = c.presentation.visibility.containerKeepOpen;
    }
    if (!containerKeepOpen || rt.setContainerKeepOpen(c.baselinePreview)) {
        std::scoped_lock lock(c.mutex);
        c.presentation.visibility.screenPreview     = false;
        c.presentation.visibility.containerKeepOpen = false;
    } else pending = true;
    environmentVisuals({}, false);
    if (sameSession && c.baseline) {
        if (auto reason = writeEnvironment(c, guard, {}, *c.baseline)) {
            __android_log_write(ANDROID_LOG_WARN, "Playback", reason);
            pending = true;
        } else c.baseline.reset();
    }
    // All unresolved receivers share one budget for this restoration.
    bool const liveSession = sameSession && rt.isInWorld() && currentGuard(c) == guard;
    auto const restore = core::replay::evaluateObserverRestore(
        saved.restoreAttempts,
        pending,
        liveSession,
        presentationHooks.closing,
        saved.modeLease.hasAnyLease(),
        saved.player != nullptr
    );
    saved.restoreAttempts = restore.attempts;
    if (restore.defer) {
        std::lock_guard lock(fence.mutex);
        if (cancelRequested) fence.detachCancel = true;
        deferRestoreLocked(c, mode);
        return;
    }
    if (restore.markExhausted) {
        saved.modeLease.markRestoreExhausted();
        __android_log_write(ANDROID_LOG_WARN, "Playback", "Observer restore exhausted; retaining owner and baseline");
    } else if (!restore.keepLease && (pending || saved.player || hasSavedWeatherFog(guard) || c.baseline)) {
        __android_log_write(ANDROID_LOG_WARN, "Playback", "Discarding unresolved presentation baselines after teardown or retry limit");
    }
    resetWorldEnvFrameCaches();
    if (restore.keepLease) {
        saved.restoreAttempts = 0;
        saved.perspective.reset();
    } else saved.clear();
    {
        std::scoped_lock lock(c.mutex);
        // Keep the guard for an explicit retry, but stop automatic retries after the budget.
        if (!restore.keepGuard) c.presentationGuard.reset();
        c.presentation = {};
    }
    c.baseline.reset();
    finish();
}
} // namespace

namespace world::internal {
void publishOverlayFollowForRender(Runtime& rt, void* ci) {
    if (!presentationHooks.active || presentationHooks.closing || presentationHooks.restorePending
        || rt.isStopping() || !rt.isOnGameThread() || !rt.isInWorld() || !isSanePtr(ci)) {
        return;
    }
    auto& c = activeContext();
    if (!c.presentationGuard || *c.presentationGuard != currentGuard(c) || ci != c.clientInstance.load()) return;
    auto const& a = rt.anchors();
    auto const& o = c.presentation.observer;
    if (!o.followActive) {
        publishOverlayFollow(c, nullptr, false);
        return;
    }
    void* const level = presentationLevel(c, *c.presentationGuard, a);
    if (!level) return;
    void* const subject  = subjectPlayer(level, o, a);
    bool const  sleeping = subject && subjectSleeping(subject, a);
    publishOverlayFollow(c, subject, sleeping);
}
} // namespace world::internal

void cancelObserverTeleport(Context& c) {
    std::shared_ptr<std::atomic_bool> cancel;
    std::function<void(Status)>       done;
    {
        std::lock_guard lock(c.mutex);
        cancel.swap(c.observerCancel);
        done.swap(c.observerDone);
    }
    runtime().cancelObserverServerTeleport(cancel);
    reportObserverCancellation(done);
}

void restorePresentation(Context& c, bool dimensionChangeOnly) {
    restorePresentationImpl(c, ClearCameraMode::RestoreAndCancel, dimensionChangeOnly);
}

void retryPendingPresentation(Context& c) {
    // Retries cannot commit an apply. Explicit cancellation requests are held by the fence.
    if (presentationHooks.restorePending) restorePresentationImpl(c, ClearCameraMode::ParkAtPose);
}

namespace view {
namespace {
class AndroidViewDriver final : public game::ICameraPresentationCap {
    Context& mContext;

public:
    explicit AndroidViewDriver(Context& c) noexcept : mContext(c) {}
    Status applyPresentation(WorldGuard, Presentation const&) override;
    Result<PlayerPose> readPlayerPose(WorldGuard) override;
    Result<RenderedCamera> readRenderedCamera(WorldGuard) override;
    Result<float> readRenderedFov(WorldGuard, std::uint64_t) override;
    Status setObserverFeet(WorldGuard, Vec3, float, float) override;
    Result<Ticket> setServerObserverFeet(WorldGuard, Vec3, float, float, std::function<void(Status)>) override;
    Status resetMovementCorrection(WorldGuard) override;
    Status setInputAuthority(InputAuthorityState const&) override;
    Status clearParticles(WorldGuard) override;
};

Status AndroidViewDriver::applyPresentation(WorldGuard g, Presentation const& p) {
    auto& c = mContext;
    if (p.camera.clearMode > ClearCameraMode::RestoreAndCancel) return invalid(__func__);
    return onGameThread(c, "applyPresentation", g, [&](Runtime& rt) -> Status {
        auto const& camera = p.camera;
        auto const& o      = p.observer;
        auto const& v      = p.visibility;
        auto const  e      = environmentInput(p.environment);
        auto const& scene  = v.scene;
        auto const& a      = rt.anchors();
        if (presentationHooks.closing) return unavailable("applyPresentation", "Runtime shutting down");
        bool const nativeFree = camera.mode == CameraMode::NativeFree;
        bool const mirror = o.mirrorHud || o.mirrorSkin;
        bool const sceneFilter = !scene.isDefault();
        bool const filter = sceneFilter || !v.hiddenRuntimeIds.empty() || v.hideSubject;
        auto const handPass = core::replay::subjectHandPass(p, g);
        auto const plan = core::replay::evaluateEnvironmentPresentation(e);
        bool const emptyTarget = core::replay::isPresentationEmptyTarget({
            .nativeFree              = nativeFree,
            .hasCameraPose           = camera.pose.has_value(),
            .thirdPerson             = camera.thirdPerson,
            .hasObserverTarget       = o.subjectActorId || o.followedRuntimeId || o.followActive || o.followingRecorder,
            .mirrorSkin              = o.mirrorSkin,
            .mirrorHud               = o.mirrorHud,
            .hasSceneFilter          = sceneFilter,
            .hasHiddenRuntimeIds     = !v.hiddenRuntimeIds.empty(),
            .hideSubject             = v.hideSubject,
            .hideHud                 = v.hideHud,
            .firstPersonHandsVisible = v.firstPersonHandsVisible,
            .pauseParticleAging      = v.pauseParticleAging,
            .screenPreview           = v.screenPreview,
            .hasHandPass             = handPass.has_value(),
            .needsEnvBaseline        = plan.needsBaseline,
            .hasSolidSky             = e.hasSolidSky,
            .disableFog              = e.disableFog,
            .hasPartialTickOverride  = e.partialTickOverride.has_value(),
        });
        auto const transition = core::replay::evaluatePresentationTransition({
            .emptyTarget       = emptyTarget,
            .restoreAndCancel  = camera.clearMode == ClearCameraMode::RestoreAndCancel,
            .nativeFreeMode    = nativeFree,
            .hasActiveBaseline = c.presentationGuard.has_value(),
            .hasPreviousMirror = c.presentation.observer.mirrorHud || c.presentation.observer.mirrorSkin,
        });
        // A completed restore can still be followed by a failed presentation write.
        bool cancelOnSuccess = transition.cancelServerObserverOnCommit;
        auto restoreForApply = [&](ClearCameraMode mode) {
            restorePresentationImpl(c, mode, false, emptyTarget ? nullptr : &cancelOnSuccess);
        };
        bool const guardChanged = c.presentationGuard && *c.presentationGuard != g;
        if (presentationHooks.restorePending || guardChanged) {
            if (guardChanged) restoreForApply(ClearCameraMode::RestoreAndCancel);
            else restoreForApply(nativeFree ? camera.clearMode : ClearCameraMode::ParkAtPose);
            if (presentationHooks.restorePending || c.presentationGuard)
                return unavailable("applyPresentation", "Presentation restore pending");
            if (emptyTarget) return okStatus();
        }
        if (!nativeFree && !camera.pose) {
            releaseCamera(c, rt, ClearCameraMode::RestoreAndCancel, /*cancelObserver=*/false);
            return invalid("camera.pose");
        }
        std::optional<float> cameraPitch;
        if (!nativeFree) {
            auto const& pose = *camera.pose;
            cameraPitch      = core::camera::validateCameraPitch(pose.pitch);
            if (!pose.valid || !finite(pose.position) || !std::isfinite(pose.yaw) || !cameraPitch
                || !std::isfinite(pose.roll) || !core::camera::isValidCameraFov(pose.fov))
                return invalid("camera.pose");
            if (pose.roll != 0 && !presentationHooks.setup) return unavailable("cameraRoll");
            if (!rt.isCameraRenderInstalled()) return unavailable("observerPose");
        }
        if ((mirror || plan.overrideFog || hasSavedWeatherFog(g) || nativeBaseline().player)
            && g.sessionId != c.levelSession.load())
            return unavailable("applyPresentation", "Level changed");
        if (mirror && !o.subjectActorId && !o.followedRuntimeId) return invalid("observerSkinHud");
        if (mirror && !rt.hasActorEnumerationBinding()) return unavailable("observerSkinHud", "subject: enumeration");
        if (mirror && !observerBindingsReady(a)) {
            if (a.playerSetGameTypeSlot < 0 || !isCodePtrInImage(a.playerGetGameTypeVa, a))
                return unavailable("observerSkinHud", "mode: bindings");
            if ((!isCodePtrInImage(a.playerGetSkinVa, a) && a.playerSkinOff < 0)
                || !isCodePtrInImage(a.playerUpdateSkinVa, a))
                return unavailable("observerSkinHud", "skin: bindings");
            if (!a.hasItemInUseComponentAnchors() || !isCodePtrInImage(a.actorSetCarriedItemVa, a))
                return unavailable("firstPersonHands", "hand: bindings");
            return unavailable("observerSkinHud", "inventory: observer bindings");
        }
        if (!v.firstPersonHandsVisible && !presentationHooks.hands) return unavailable("firstPersonHands");
        if (handPass && (!observerBindingsReady(a) || !ensureHandRenderHook(a)))
            return unavailable("firstPersonHands", "Subject hand renderer unavailable");
        if (v.pauseParticleAging && !presentationHooks.particle) return unavailable("particleAging");
        if (v.hideSubject && !o.subjectActorId.value_or(0) && !o.followedRuntimeId) return invalid("hideSubject");
        if (!std::ranges::is_sorted(v.hiddenRuntimeIds)
            || std::adjacent_find(v.hiddenRuntimeIds.begin(), v.hiddenRuntimeIds.end()) != v.hiddenRuntimeIds.end())
            return invalid("hiddenRuntimeIds");
        if (!plan.validUnitRanges) {
            // Preserve Android's separate error for invalid sky channels.
            auto withoutSky = e;
            withoutSky.hasSolidSky = false;
            return invalid(core::replay::validateEnvironmentUnitRanges(withoutSky) ? "solidSky" : "environment");
        }
        if (e.hasSolidSky && !rt.isSolidSkyHooked()) return unavailable("solidSky");
        if (e.partialTickOverride && (!a.hasFrameAlphaAnchors() || !presentationHooks.frameReady()))
            return unavailable("partialTickOverride");
        if (plan.overrideFog && !a.hasWeatherFogAnchors()) return unavailable("weatherFog");
        if (plan.effectiveWeather != visuals::ReplayWeatherMode::Recorded && !rt.isWorldEnvHooked())
            return unavailable("weatherMode", "Weather hooks unavailable");
        if (v.screenPreview && !rt.hasScreenPreviewHooks()) return unavailable("screenPreview");
        if (filter && !rt.isEntityRenderHooksInstalled()) return unavailable("entityVisibility");
        if (emptyTarget) {
            if (!c.presentationGuard) {
                releaseCamera(c, rt, camera.clearMode, transition.cancelServerObserverBeforeApply);
            } else {
                restorePresentationImpl(c, camera.clearMode);
                if (c.presentationGuard) return unavailable("applyPresentation", "Presentation restore pending");
            }
            return okStatus();
        }
        bool const restoreBaseline = transition.restoreBeforeApply && transition.cancelServerObserverOnCommit
                                  && c.presentationGuard;
        core::replay::EntityVisibilityState visibility{
            {},
            scene.hidePlayers,
            scene.hideSpectators,
            scene.hideHostileMobs,
            scene.hidePassiveMobs,
            scene.hideItemDrops,
            scene.hideXpOrbs,
            scene.hideProjectiles,
            scene.hideOtherEntities,
            scene.hideParticles
        };
        if (!v.hiddenRuntimeIds.empty()) {
            auto keys = world::enumerateActors(c, g);
            if (auto error = errorOf(keys)) return *error;
            for (auto const& key : std::get<0>(keys))
                if (std::ranges::binary_search(v.hiddenRuntimeIds, key.runtimeId))
                    visibility.hiddenUniqueIds.insert(key.uniqueId);
        } else if (!scene.hiddenEntities.empty()) {
            // Unloaded or unresolved entity keys are kept in the scene filter until they appear in the world.
        }
        if (plan.needsBaseline && (restoreBaseline || !c.baseline) && !rt.isWorldEnvHooked())
            return unavailable("environment", "Time and rain hooks inactive");
        if (restoreBaseline) {
            restoreForApply(camera.clearMode);
            if (c.presentationGuard) return unavailable("applyPresentation", "Presentation restore pending");
        }
        // Sample the restored world, never the outgoing environment override.
        auto baseline = c.baseline;
        if (plan.needsBaseline && !baseline) {
            auto sample = world::sampleWorld(c, g);
            if (auto error = errorOf(sample)) return *error;
            baseline = std::get<WorldSample>(sample);
        }
        Presentation copy = p;
        // Publish before native writes so shutdown can fence an in-flight apply.
        struct Applying {
            Context& context;
            ~Applying() { presentationHooks.active = context.presentationGuard.has_value(); }
        } applying{c};
        presentationHooks.active = true;
        if (presentationHooks.closing) return unavailable("applyPresentation", "Runtime shutting down");
        auto& saved = nativeBaseline();
        bool const syncFog = plan.overrideFog || hasSavedWeatherFog(g);
        auto weather = syncFog ? liveWeather(c.level.load(), g.dimensionId, a) : nullptr;
        if (syncFog && (!weather || !std::isfinite(readField<float>(weather, a.weatherFogLevelOff)))) {
            if (!plan.overrideFog && hasSavedWeatherFog(g)) {
                std::lock_guard lock(restoreFence().mutex);
                deferRestoreLocked(c, nativeFree ? camera.clearMode : ClearCameraMode::RestoreAndCancel);
            }
            return unavailable("weatherFog");
        }
        Perspective perspective;
        bool const  wantsControlledPerspective = !nativeFree || camera.thirdPerson;
        if ((wantsControlledPerspective || saved.perspective) && !perspective.resolve(c, a, wantsControlledPerspective))
            return unavailable("perspective");
        bool const changeKeepOpen = c.presentation.visibility.containerKeepOpen != v.containerKeepOpen;
        bool const oldKeepOpen    = presentationHooks.previewEnabled.load();
        if (changeKeepOpen && v.containerKeepOpen) c.baselinePreview = oldKeepOpen;
        if (changeKeepOpen && !rt.setContainerKeepOpen(c.baselinePreview || v.containerKeepOpen)) {
            (void)rt.setContainerKeepOpen(oldKeepOpen);
            return unavailable("screenPreview");
        }
        bool const firstApply = !c.presentationGuard;
        if (firstApply) {
            c.baselineHud = rt.isForceHideHud();
            std::scoped_lock lock(c.mutex);
            c.presentationGuard = g;
        }
        // Native writes still need rollback on exit or switch.
        void* mirroredSubject{};
        auto  handError = saved.handRestoreError();
        auto  error     = handError ? handError : mirrorObserver(c, o, a, &mirroredSubject);
        if (error) {
            static thread_local std::chrono::steady_clock::time_point nextMirrorWarn{};
            static thread_local char const* lastMirrorError{};
            auto const now = std::chrono::steady_clock::now();
            if (now >= nextMirrorWarn
                || (error != lastMirrorError && now + std::chrono::seconds(4) >= nextMirrorWarn)) {
                lastMirrorError = error;
                nextMirrorWarn  = now + std::chrono::seconds(5);
                __android_log_print(
                    ANDROID_LOG_WARN, "Playback", "mirrorObserver failed (%s): %s",
                    handError ? "firstPersonHands" : "observerSkinHud", error
                );
            }
            if (changeKeepOpen) (void)rt.setContainerKeepOpen(oldKeepOpen);
            // A despawn or failed subject switch must not leave the previous player's HUD active.
            if (saved.player) restoreForApply(ClearCameraMode::RestoreAndCancel);
            else if (firstApply) {
                std::scoped_lock lock(c.mutex);
                c.presentationGuard.reset();
            }
            return unavailable(handError ? "firstPersonHands" : "observerSkinHud", error);
        }
        if (nativeFree) {
            if (!restoreBaseline) releaseCamera(c, rt, camera.clearMode, /*cancelObserver=*/false);
            copy.camera.pose.reset();
        } else {
            auto& pose = *copy.camera.pose;
            pose.pitch = *cameraPitch;
            auto const pos = pose.position;
            rt.setCameraOverride(true, pos.x, pos.y, pos.z, pose.yaw, pose.pitch, pose.fov);
            presentationHooks.roll = pose.roll;
        }
        presentationHooks.mHideFirstPersonHands = !v.firstPersonHandsVisible;
        presentationHooks.pauseParticles        = v.pauseParticleAging;
        applyWeatherFog(g, weather, a, e.disableFog, plan.effectiveWeather);
        if (wantsControlledPerspective) {
            if (!saved.perspective) saved.perspective = perspective.original;
            bool allowFreeCamThirdPerson = false;
            {
                std::lock_guard lock(c.mutex);
                if (auto* editor = c.editorContext) {
                    allowFreeCamThirdPerson = editor->allowFreeCamThirdPerson();
                }
            }
            int const desiredPerspective = core::replay::resolveEffectiveViewPerspective(
                !nativeFree,
                o.followActive,
                camera.thirdPerson,
                allowFreeCamThirdPerson,
                perspective.original,
                saved.perspective.value_or(perspective.original)
            );
            if (perspective.original != desiredPerspective) perspective.set(perspective.options, desiredPerspective);
        } else if (saved.perspective) {
            perspective.set(perspective.options, *saved.perspective);
            saved.perspective.reset();
        }
        rt.setEntityVisibility(std::move(visibility));
        bool const exportingNow = exporting::isExportActivityActive() || exporting::isOfflineRenderActivityActive();
        // Android gates the hide request on active export. Sample again after the
        // environment write, once we can resolve the subject against the committed presentation.
        auto const visualPlan = [&](bool followingPlayer, bool wholeHudHidden) {
            return core::replay::evaluateObserverVisuals(
                v.hideSubject, camera.thirdPerson, wholeHudHidden, c.baselineHud, followingPlayer, wholeHudHidden
            );
        };
        bool const hideSubject = visualPlan(false, false).hideSubject;
        rt.setFollowedSubjectHidden(
            hideSubject ? o.subjectActorId.value_or(0) : 0,
            hideSubject ? o.followedRuntimeId : 0,
            exportingNow
        );
        visuals::setHudHiddenForExport(v.hideHud);
        rt.setForceHideHud(visualPlan(false, visuals::isWholeHudHiddenNow()).hideHud);
        if (auto reason = baseline ? writeEnvironment(c, g, e, *baseline) : nullptr) {
            {
                std::scoped_lock lock(c.mutex);
                copy.environment = c.presentation.environment;
                c.presentation   = std::move(copy);
            }
            restoreForApply(ClearCameraMode::RestoreAndCancel);
            return unavailable("environment", reason);
        }
        environmentVisuals(e, plan.envActive);
        c.baseline = plan.needsBaseline ? baseline : std::nullopt;
        {
            std::scoped_lock lock(c.mutex);
            c.presentation = std::move(copy);
        }
        auto* subject = o.followActive
                          ? (mirroredSubject ? mirroredSubject : subjectPlayer(c.level.load(), c.presentation.observer, a))
                          : nullptr;
        std::optional<int> drivenHudMode;
        auto const visual = visualPlan(subject != nullptr, visuals::isWholeHudHiddenNow());
        if (o.followActive && o.mirrorHud && visual.driveHud && isCodePtrInImage(a.playerGetGameTypeVa, a)) {
            bool const hideHotbar = visuals::isHudElementHiddenNow(visuals::HudElement::Hotbar);
            drivenHudMode         = subjectMode(subject, a, o.followingRecorder, hideHotbar);
        }
        presentationHooks.drivenHudGameType.store(drivenHudMode.value_or(-1), std::memory_order_release);
        publishOverlayFollow(c, subject, subject && subjectSleeping(subject, a));
        if (cancelOnSuccess) cancelObserverTeleport(c);
        return okStatus();
    });
}
Result<PlayerPose> AndroidViewDriver::readPlayerPose(WorldGuard g) {
    auto& c = mContext;
    return onGameThread<PlayerPose>(c, "readPlayerPose", g, [](Runtime& rt) -> Result<PlayerPose> {
        auto v = rt.readLivePose();
        if (!v.valid && !v.hasPosition && !v.hasRotation) return unavailable("readPlayerPose");
        return PlayerPose{
            v.x,
            v.y,
            v.z,
            v.yaw,
            v.pitch,
            v.fov,
            v.valid,
            v.hasPosition,
            v.hasRotation,
            v.hasFov,
            v.hasGrounded,
            v.onGround
        };
    });
}
Result<RenderedCamera> AndroidViewDriver::readRenderedCamera(WorldGuard g) {
    auto& c = mContext;
    return onGameThread<RenderedCamera>(c, "readRenderedCamera", g, [&c](Runtime& rt) -> Result<RenderedCamera> {
        auto& overlay = platform::android::AndroidEglOverlay::instance();
        auto  frame   = overlay.frameCount();
        auto  v       = rt.currentRendererCameraState();
        // Android publishes the effective FOV in the renderer snapshot. A live player
        // pose cannot supply a frame-matched client camera when the snapshot is absent.
        auto const source = core::replay::resolveReplayCameraReadSource(v.has_value(), /*client=*/false);
        if (source == core::replay::ReplayCameraReadSource::Unavailable) return unavailable("readRenderedCamera");
        auto const fov = core::replay::resolveReplayCameraFov(v->fov, core::camera::kDefaultCameraFov);
        auto const& a      = rt.anchors();
        auto*       player = localPlayer(c, a);
        auto*       camera = actorComponent(c.clientInstance.load(), a.ciCameraEntityOff);
        RenderedCamera result{
            {{v->x, v->y, v->z}, v->yaw, v->pitch, v->roll, fov, true},
            {},
            player && camera && camera != checkedPointer(reinterpret_cast<uintptr_t>(player)),
            frame
        };
        bool const sleeping = player && !result.foreignCamera && playerSleeping(player, a);
        if (core::replay::shouldCaptureReplaySleepingView(sleeping, result.foreignCamera)) {
            float capYaw = 0.0f, capPitch = 0.0f, capRoll = 0.0f, capX = 0.0f, capY = 0.0f, capZ = 0.0f;
            bool  capHasPos = false;
            if (platform::android::detail::readFreshCapturedSetupCamera(
                    rt.worldSessionId(), capYaw, capPitch, capRoll, capX, capY, capZ, capHasPos
                )) {
                result.sleepingView = CameraPose{
                    capHasPos ? Vec3{capX, capY, capZ} : result.pose.position,
                    capYaw,
                    capPitch,
                    capRoll,
                    fov,
                    true,
                };
            } else {
                static std::atomic<int64_t> lastSleepCamWarnMs{0};
                auto const nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()
                ).count();
                int64_t prev = lastSleepCamWarnMs.load(std::memory_order_relaxed);
                if ((prev == 0 || (nowMs - prev) >= 5000)
                    && lastSleepCamWarnMs.compare_exchange_strong(prev, nowMs, std::memory_order_relaxed)) {
                    __android_log_write(
                        ANDROID_LOG_WARN,
                        "Playback",
                        "readRenderedCamera: real camera orientation unavailable/stale while sleeping; omitting sleepingView"
                    );
                }
            }
        }
        if (frame != overlay.frameCount()) return failure(ErrorCode::Busy, "readRenderedCamera", "Frame changed");
        return result;
    });
}
Result<float> AndroidViewDriver::readRenderedFov(WorldGuard g, uint64_t frame) {
    auto v = readRenderedCamera(g);
    if (auto e = errorOf(v)) return *e;
    auto& camera = std::get<0>(v);
    if (camera.frameIndex != frame) return failure(ErrorCode::Busy, "readRenderedFov", "Frame expired");
    return camera.pose.fov;
}
Status AndroidViewDriver::setObserverFeet(WorldGuard g, Vec3 feet, float yaw, float pitch) {
    auto& c = mContext;
    return onGameThread(c, "setObserverFeet", g, [&](Runtime& rt) -> Status {
        using namespace platform::android::detail;
        if (!positionValid(feet, yaw, pitch)) return invalid("setObserverFeet");
        if (currentGuard(c) != g) return failure(ErrorCode::StaleSession, "setObserverFeet", "World changed");
        auto const& a  = rt.anchors();
        auto        ci = activeContext().clientInstance.load();
        Vec3Data eyePos{feet.x, platform::android::playerFeetToEyeY(feet.y), feet.z};
        bool const parked = parkObserverPose(ci, a, eyePos, pitch, yaw);
        if (!parked) return unavailable("setObserverFeet");
        rt.markLivePosePendingNativeRefresh();
        return okStatus();
    });
}
Result<Ticket> AndroidViewDriver::setServerObserverFeet(
    WorldGuard g, Vec3 feet, float yaw, float pitch, std::function<void(Status)> done
) {
    auto& c = mContext;
    return onGameThread<Ticket>(c, "setServerObserverFeet", g, [&](Runtime& rt) -> Result<Ticket> {
        if (!done || !positionValid(feet, yaw, pitch)) return invalid("setServerObserverFeet");
        if (!rt.canChangeDimension()) return unavailable("setServerObserverFeet");
        auto               id = c.ticket();
        Teleport::Argument request{};
        request.generation              = id.sequence;
        request.relocateWithinDimension = true;
        request.targetDimensionId       = g.dimensionId;
        auto& pose                      = request.targetPose.emplace();
        pose.x                          = feet.x;
        pose.y                          = feet.y;
        pose.z                          = feet.z;
        pose.yaw                        = yaw;
        pose.pitch                      = pitch;
        pose.valid = pose.hasPosition = pose.hasRotation = true;
        auto cancel                                      = std::make_shared<std::atomic_bool>(false);
        request.cancellation.state                       = cancel;
        std::shared_ptr<CallbackFence> fence;
        std::shared_ptr<std::atomic_bool> previousCancel;
        std::function<void(Status)>       previous;
        {
            std::lock_guard lock(c.mutex);
            if (!c.fence->owner) return failure(ErrorCode::Busy, "setServerObserverFeet", "Context closed");
            previousCancel.swap(c.observerCancel);
            previous.swap(c.observerDone);
            c.observerDone   = std::move(done);
            c.observerCancel = cancel;
            fence            = c.fence;
        }
        rt.cancelObserverServerTeleport(previousCancel);
        rt.requestDimensionTeleport(std::move(request), [fence, cancel, g](auto result) {
            if (cancel->load()) return;
            runtime().enqueueGameThreadCallback([fence, cancel, g, result] {
                CallbackLease lease(fence);
                if (!lease.owner || cancel->load()) return;
                auto&                       context = *lease.owner;
                std::function<void(Status)> finish;
                {
                    std::lock_guard lock(context.mutex);
                    if (context.observerCancel != cancel) return;
                    context.observerCancel.reset();
                    finish.swap(context.observerDone);
                }
                if (!finish) return;
                Status status = okStatus();
                if (result.status == Teleport::Outcome::Cancelled)
                    status = failure(ErrorCode::Cancelled, "setServerObserverFeet", "Server teleport cancelled");
                else if (currentGuard(context) != g)
                    status = failure(ErrorCode::StaleSession, "setServerObserverFeet", "Guard expired");
                else if (result.status != Teleport::Outcome::Succeeded)
                    status = failure(ErrorCode::Failed, "setServerObserverFeet", "Server teleport failed");
                try {
                    finish(std::move(status));
                } catch (...) {}
            });
        });
        reportObserverCancellation(previous);
        return id;
    });
}
Status AndroidViewDriver::resetMovementCorrection(WorldGuard g) {
    auto& c = mContext;
    return onGameThread(c, "resetMovementCorrection", g, [](Runtime& rt) -> Status {
        if (!rt.resetMovementCorrection()) return unavailable("resetMovementCorrection");
        return okStatus();
    });
}
Status AndroidViewDriver::setInputAuthority(InputAuthorityState const& state) {
    auto& c = mContext;
    return onGameThread(c, "setInputAuthority", {}, [&](Runtime&) -> Status {
        auto& bridge = platform::android::AndroidInputBridge::instance();
        if (!bridge.isInstalled()) return unavailable("setInputAuthority");
        std::vector<core::ui::RectF> hits, exclusions;
        auto                         copy = [](auto const& src, auto& dst) {
            for (auto r : src) {
                if (!std::isfinite(r.x + r.width) || !std::isfinite(r.y + r.height) || r.width < 0 || r.height < 0)
                    return false;
                dst.push_back({r.x, r.y, r.width, r.height});
            }
            return true;
        };
        if (!copy(state.uiHitRects, hits) || !copy(state.passthroughExclusions, exclusions))
            return invalid("setInputAuthority");
        if (!state.focused) bridge.releaseAllForPause();
        bridge.setOverlayHitRects(hits, state.consumeAllInput);
        bridge.setOverlayPassthroughExclusions(exclusions);
        bridge.onGameInputCapturedChanged(state.consumeAllInput);
        c.input = state;
        return okStatus();
    });
}
Status AndroidViewDriver::clearParticles(WorldGuard g) {
    auto& c = mContext;
    return onGameThread(c, "clearParticles", g, [](Runtime& rt) -> Status {
        handSimUnpauseResetToken.fetch_add(1, std::memory_order_release);
        nativeBaseline().hotbars.clear();
        if (!rt.clearReplayParticlesOnGameThread())
            return unavailable("clearParticles", "Level renderer or particle clear unavailable");
        return okStatus();
    });
}
} // namespace
} // namespace view
} // namespace playback::game

namespace playback::platform::android::drivers {
std::unique_ptr<game::ICameraPresentationCap> makeViewDriver(game::Context& c) {
    return std::make_unique<game::view::AndroidViewDriver>(c);
}
} // namespace playback::platform::android::drivers

namespace playback::platform::android {
uint64_t AndroidGameRuntime::observerRuntimeId(void* player) noexcept {
    return game::actorRuntimeId(player);
}

std::optional<int32_t>
AndroidGameRuntime::observerBaselineGameType(core::replay::ObserverOwnerIdentity const& current) const noexcept {
    if (!isOnGameThread() || !current.valid()) return std::nullopt;
    auto const& saved = game::nativeBaseline();
    return saved.modeLease.logicalBaseline(current);
}

namespace detail {
bool ensureHandRenderHook(AndroidGameAnchors const& a) {
    return game::ensureHandRenderHook(a);
}
std::optional<bool> divertRecordedHudPacket(game::Context& c, game::WorldGuard g, uint16_t id, std::string_view payload) {
    return game::divertRecordedHudPacketImpl(c, g, id, payload);
}
} // namespace detail
} // namespace playback::platform::android
