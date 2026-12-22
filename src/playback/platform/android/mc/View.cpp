#include "playback/core/protocol/PacketIds.h"
#include "playback/platform/android/input/AndroidInputBridge.h"
#include "playback/platform/android/mc/Context.h"
#include "playback/platform/android/mc/RuntimeInternal.h"
#include "playback/platform/android/renderer/AndroidEglOverlay.h"
#include "playback/platform/android/runtime/AndroidWeatherPin.h"
#include "playback/visuals/ReplayHudVisibility.h"
#include "playback/visuals/ReplayWorldEnvHooks.h"
#include <algorithm>
#include <android/log.h>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <mutex>

namespace playback::platform::android::detail {
bool parkObserverPose(void* ci, AndroidGameAnchors const& a, Vec3Data eye, float pitch, float yaw) noexcept;

bool shouldRenderHandsDetour(void* self) {
    auto& rt = AndroidGameRuntime::instance();
    if (presentationHooks.mHideFirstPersonHands && !rt.isStopping() && rt.isInWorld()) return false;
    auto orig = reinterpret_cast<decltype(&shouldRenderHandsDetour)>(loadOrigPtr(presentationHooks.handsOriginal));
    return orig && orig(self);
}

bool observerBindingsReady(AndroidGameAnchors const& a) noexcept {
    return a.hasObserverSkinHudAnchors() && a.playerSetGameTypeSlot >= 0 && isValidVtable(a.vtableInventory, a)
        && a.hasItemInUseComponentAnchors() && a.itemInUsePayloadOff == 0x50 && a.itemInUseStride == 0x10
        && a.itemInUseItemOff == 0 && a.itemInUseDurationOff == 8 && isCodePtrInImage(a.ciGetLevelVa, a)
        && a.levelGetRuntimeEntitySlot >= 0 && isCodePtrInImage(a.levelGetRuntimeEntityVa, a)
        && isValidVtable(a.vtableLocalPlayer, a) && isValidVtable(a.vtableRemotePlayer, a)
        && isCodePtrInImage(a.ciGetLocalPlayerVa, a) && isCodePtrInImage(a.levelFetchEntityVa, a)
        && isCodePtrInImage(a.playerGetSkinVa, a) && isCodePtrInImage(a.playerUpdateSkinVa, a)
        && isCodePtrInImage(a.playerGetSuppliesVa, a) && isCodePtrInImage(a.playerInventorySelectSlotVa, a)
        && isCodePtrInImage(a.playerGetGameTypeVa, a) && isCodePtrInImage(a.itemStackBaseSaveVa, a)
        && hasPersistentNbtHooks(a) && isCodePtrInImage(a.itemStackFromTagVa, a)
        && isCodePtrInImage(a.itemStackDtorVa, a) && a.actorSetCarriedItemSlot >= 0
        && isCodePtrInImage(a.actorSetCarriedItemVa, a);
}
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

void* subjectPlayer(void* level, ObserverState const& o, Anchors const& a) {
    if (!isSanePtr(level)) return nullptr;
    void* subject{};
    if (o.subjectActorId) {
        auto fetch = resolveInstanceVtableFn(level, a.levelFetchEntitySlot, a.levelFetchEntityVa, a);
        if (!fetch) return nullptr;
        subject = reinterpret_cast<void* (*)(void*, int64_t, bool)>(fetch)(level, *o.subjectActorId, false);
    }
    if (o.followedRuntimeId) {
        auto get = resolveInstanceVtableFn(level, a.levelGetRuntimeEntitySlot, a.levelGetRuntimeEntityVa, a);
        if (!get) return nullptr;
        auto target = reinterpret_cast<void* (*)(void*, uint64_t, bool)>(get)(level, o.followedRuntimeId, false);
        if (o.subjectActorId && subject != target) return nullptr;
        subject = target;
    }
    return matches(subject, a.vtableRemotePlayer) || matches(subject, a.vtablePlayer) ? subject : nullptr;
}

void* playerField(void* player, uintptr_t getter, int32_t offset) {
    auto ptr = readField<void*>(player, offset);
    if (!isSanePtr(ptr) || reinterpret_cast<void* (*)(void*)>(mc::stripTag(getter))(player) != ptr) return nullptr;
    return ptr;
}

// Player owns the SerializedSkinRef; its implementation has a libc++ shared control block.
bool retainSkin(void* player, Anchors const& a, ScopedMcSharedPtr& saved) {
    auto ref = playerField(player, a.playerGetSkinVa, a.playerSkinOff);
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

void applySkin(void* player, Anchors const& a, ScopedMcSharedPtr const& skin) {
    using Update = void (*)(void*, Runtime::RawSharedPtr const&, int);
    reinterpret_cast<Update>(mc::stripTag(a.playerUpdateSkinVa))(player, skin.sp, 0); // primary Android client
}

struct InventoryView {
    void *player{}, *supplies{}, *container{};
    void const* (*get)(void*, int){};
    void (*set)(void*, int, void const*){};
    void (*setCarried)(void*, void const*){};
    void (*setOffhand)(void*, void const*){};
    void (*setMode)(void*, int){};
    int selected{}, mode{};

    bool resolve(void* p, Anchors const& a) {
        if (!isSanePtr(p)) return false;
        player   = p;
        supplies = playerField(p, a.playerGetSuppliesVa, a.playerSuppliesOff);
        if (!supplies) return false;
        container = readField<void*>(supplies, a.playerInventoryContainerOff);
        if (!matches(container, a.vtableInventory)) return false;
        get      = reinterpret_cast<decltype(get)>(resolveInstanceVtableFn(container, a.inventoryGetItemSlot, 0, a));
        set      = reinterpret_cast<decltype(set)>(resolveInstanceVtableFn(container, a.inventorySetItemSlot, 0, a));
        setMode  = reinterpret_cast<decltype(setMode)>(resolveInstanceVtableFn(p, a.playerSetGameTypeSlot, 0, a));
        setCarried = reinterpret_cast<decltype(setCarried)>(
            resolveInstanceVtableFn(p, a.actorSetCarriedItemSlot, a.actorSetCarriedItemVa, a)
        );
        if (a.actorSetOffhandSlotSlot >= 0 && isCodePtrInImage(a.actorSetOffhandSlotVa, a))
            setOffhand = reinterpret_cast<decltype(setOffhand)>(
                resolveInstanceVtableFn(p, a.actorSetOffhandSlotSlot, a.actorSetOffhandSlotVa, a)
            );
        selected = readField<int>(supplies, a.playerInventorySelectedOff);
        mode     = reinterpret_cast<int (*)(void*)>(mc::stripTag(a.playerGetGameTypeVa))(p);
        return get && set && setMode && setCarried && selected >= 0 && selected < 9;
    }
    bool select(Anchors const& a, int slot, int gameType) const {
        using Select = bool (*)(void*, int, int8_t);
        auto selectSlot = reinterpret_cast<Select>(mc::stripTag(a.playerInventorySelectSlotVa));
        auto rollback = [&] {
            if (readField<int>(supplies, a.playerInventorySelectedOff) != selected)
                selectSlot(supplies, selected, 0);
            return false;
        };
        if (readField<int>(supplies, a.playerInventorySelectedOff) != slot) {
            if (!selectSlot(supplies, slot, 0) || readField<int>(supplies, a.playerInventorySelectedOff) != slot)
                return rollback();
        }
        if (mode != gameType) {
            setMode(player, gameType);
            auto getMode = reinterpret_cast<int (*)(void*)>(mc::stripTag(a.playerGetGameTypeVa));
            if (getMode(player) != gameType || readField<int>(supplies, a.playerInventorySelectedOff) != slot) {
                setMode(player, mode);
                return rollback();
            }
        }
        return true;
    }
};

McTagOwner saveStack(void const* item, Anchors const& a) {
    auto destroy = reinterpret_cast<McDestructor>(mc::stripTag(a.compoundTagDeletingDtorVa));
    if (!isSanePtr(item)) return {nullptr, destroy};
    // World.cpp uses an empty compound for air; native save requires a live stack.
    if (!readField<uint8_t>(item, 0x23) || (!readField<void*>(item, 8) && !readField<uint8_t>(item, 0x22)))
        return readPersistentTag(a, std::string_view{"\x0a\x00\x00\x00", 4});
    using Save              = McCompoundTagSret (*)(void const*, uint8_t const*);
    constexpr uint8_t clone = 2;
    auto tag = reinterpret_cast<Save>(mc::stripTag(a.itemStackBaseSaveVa))(item, &clone);
    return {isSanePtr(tag.ptr) ? tag.ptr : nullptr, destroy};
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

// There is no native offhand getter. Only use a session-matched equipment observation,
// including explicit air, and never hold the observation lock during native decoding.
std::optional<McTagOwner> observedOffhand(Context& c, void* actor, Anchors const& a) {
    constexpr auto equipment = core::protocol::PacketIds::PlayerEquipment;
    auto const guard = currentGuard(c);
    uint64_t id{};
    auto base = checkedPointer(reinterpret_cast<uintptr_t>(actor));
    if (!base) return std::nullopt;
    auto probe = platform::android::probeEntityComponentBytes(
        readComponentMemory, reinterpret_cast<uintptr_t>(base), platform::android::kRuntimeIdComponentId,
        sizeof(id), 0, &id, sizeof(id)
    );
    if (probe.stage != platform::android::ProbeStage::ok || !id) return std::nullopt;
    std::string payload;
    {
        std::lock_guard lock(c.mutex);
        if (c.observed.session != guard.sessionId) return std::nullopt;
        auto it = c.observed.equipment.find({equipment, id});
        if (it == c.observed.equipment.end() || it->second.payload.empty() || it->second.payload.back() != 119)
            it = c.observed.equipment.find({equipment | 0x8000u, id});
        if (it == c.observed.equipment.end() || it->second.payload.empty() || it->second.payload.back() != 119)
            return std::nullopt;
        payload = it->second.payload;
    }
    auto decoded = world::readPersistentUpdates(c, guard, equipment, payload);
    if (errorOf(decoded)) return std::nullopt;
    auto const& items = std::get<0>(decoded).items;
    if (items.size() != 1 || items.front().actorRuntimeId != id
        || items.front().slot != core::format::PersistentItemSlotKind::Offhand) return std::nullopt;
    auto const& item = items.front();
    auto tag = readPersistentTag(a, item.wasNonEmpty ? std::string_view{item.itemNbt} : std::string_view{"\x0a\0\0\0", 4});
    if (!tag) return std::nullopt;
    return tag;
}

void applyOffhand(InventoryView const& local, Anchors const& a, McTagOwner const& tag) {
    NativeStack stack(a, tag);
    local.setOffhand(local.player, stack.stack.bytes);
}

struct SavedHud {
    int selected{}, mode{};
    // Preserve native tags, never a shallow copy of an ItemStack's owning fields.
    std::vector<McTagOwner> tags;
    std::optional<McTagOwner> offhand;
    bool                    capture(InventoryView const& inventory, Anchors const& a) {
        selected = inventory.selected;
        mode     = inventory.mode;
        tags.reserve(9);
        for (int i = 0; i < 9; ++i) {
            tags.push_back(saveStack(inventory.get(inventory.container, i), a));
            if (!tags.back()) return false;
        }
        return true;
    }
    bool restore(InventoryView const& inventory, Anchors const& a) const {
        if (offhand && !inventory.setOffhand) return false;
        if (!inventory.select(a, selected, mode)) return false;
        for (int i = 0; i < 9; ++i) {
            NativeStack item(a, tags[i]);
            inventory.set(inventory.container, i, item.stack.bytes);
            if (i == selected) inventory.setCarried(inventory.player, item.stack.bytes);
        }
        if (offhand) applyOffhand(inventory, a, *offhand);
        return true;
    }
};

// Game-thread only. Remember identities for comparison; re-resolve every native receiver before use.
struct NativeBaseline {
    void *                             player{}, *weather{};
    unsigned                           restoreAttempts{};
    std::optional<int>                 perspective;
    float                              fog{};
    std::unique_ptr<ScopedMcSharedPtr> skin;
    std::unique_ptr<SavedHud>          hud;

    void discardReplacedPlayer(void* live) {
        if (!player || !live || player == live) return;
        __android_log_write(ANDROID_LOG_WARN, "Playback", "Discarding observer baseline: local player replaced");
        player = nullptr;
        skin.reset();
        hud.reset();
    }
    void discardReplacedWeather(void* live) {
        if (!weather || !live || weather == live) return;
        __android_log_write(ANDROID_LOG_WARN, "Playback", "Discarding fog baseline: weather receiver replaced");
        weather = nullptr;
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

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
// The hook is installed on first follow and drained by HookOwner via gDispatch.installed.
void* handRenderOriginal{};

bool subjectSleeping(void* subject) {
    // Same SynchedActorDataComponent layout as World.cpp::playerMetadata.
    struct SynchedData {
        uintptr_t begin, end, capacity;
        uint64_t masks[6];
    } data{};
    struct LongEntry {
        uintptr_t vtable;
        uint8_t type;
        uint16_t id;
        uint64_t value;
    } entry{};
    static_assert(offsetof(LongEntry, value) == 16);
    constexpr uint16_t extendedFlags = 92;
    constexpr uint64_t sleeping = uint64_t{1} << (76 - 64);
    auto base = checkedPointer(reinterpret_cast<uintptr_t>(subject));
    if (!base) return false;
    auto probe = platform::android::probeEntityComponentBytes(
        readComponentMemory, reinterpret_cast<uintptr_t>(base), fnv1a32("SynchedActorDataComponent"),
        sizeof(data), 0, &data, sizeof(data)
    );
    auto begin = mc::stripTag(data.begin), end = mc::stripTag(data.end);
    uintptr_t ptr{};
    return probe.stage == platform::android::ProbeStage::ok && checkedPointer(begin) && end >= begin
        && end <= mc::stripTag(data.capacity) && end - begin >= (extendedFlags + 1) * sizeof(ptr)
        && readComponentMemory(begin + extendedFlags * sizeof(ptr), sizeof(ptr), &ptr)
        && readComponentMemory(ptr, sizeof(entry), &entry) && entry.id == extendedFlags && entry.type == 7
        && (entry.value & sleeping);
}

void* useComponent(void* actor, Anchors const& a) {
    auto base = checkedPointer(reinterpret_cast<uintptr_t>(actor));
    if (!base) return nullptr;
    std::array<uint8_t, 16> bytes{};
    void* component{};
    auto reader = [&](uintptr_t address, size_t size, void* out) {
        if (!readComponentMemory(address, size, out)) return false;
        if (out == bytes.data()) component = checkedPointer(address);
        return true;
    };
    auto probe = platform::android::probeEntityComponentBytes(
        reader, reinterpret_cast<uintptr_t>(base), a.itemInUseTypeHash,
        a.itemInUseStride, 0, bytes.data(), bytes.size()
    );
    return probe.stage == platform::android::ProbeStage::ok && isSanePtr(component) ? component : nullptr;
}

struct ScopedHandPass {
    Context& context;
    WorldGuard guard;
    Anchors const& anchors;
    InventoryView const& local;
    NativeStack saved;
    std::optional<McTagOwner> offhand;
    bool changedMode{};
    std::optional<ActorRotationData> rotation;
    std::optional<Vec3Data> velocity;
    struct Use {
        uintptr_t item;
        int32_t duration;
    };
    std::optional<Use> use;

    ScopedHandPass(Context& c, InventoryView const& inventory, Anchors const& a, McTagOwner const& tag)
    : context(c), guard(currentGuard(c)), anchors(a), local(inventory), saved(a, tag) {}

    void apply(InventoryView const& remote, void const* carried, Anchors const& a) {
        // Snapshot values before native setters, which can themselves move or reset components.
        auto saveUse = [&](void* dst) {
            // Keep the native item value intact for restoration; it is never dereferenced here.
            use = Use{readField<uintptr_t>(dst, a.itemInUseItemOff), readField<int32_t>(dst, a.itemInUseDurationOff)};
        };
        if (auto dst = useComponent(local.player, a)) saveUse(dst);
        local.setCarried(local.player, carried);
        auto const& hud = nativeBaseline().hud;
        if (local.setOffhand && !(hud && hud->offhand)) {
            if (auto target = observedOffhand(context, remote.player, a)) {
                offhand = observedOffhand(context, local.player, a);
                if (offhand) applyOffhand(local, a, *target);
            }
        }
        // Default, undefined and spectator modes suppress the native hand pass.
        int const mode = remote.mode >= 0 && remote.mode < kGameTypeSpectator && remote.mode != 5 ? remote.mode : 0;
        changedMode = local.mode != mode;
        if (changedMode) local.setMode(local.player, mode);

        // Only borrow an existing component. Creating one needs the native ECS lifecycle.
        if (auto dst = useComponent(local.player, a)) {
            auto src = useComponent(remote.player, a);
            if (src != dst) {
                if (!use) saveUse(dst);
                auto item = src ? checkedPointer(readField<uintptr_t>(src, a.itemInUseItemOff)) : nullptr;
                auto duration = src ? readField<int32_t>(src, a.itemInUseDurationOff) : 0;
                bool const active = item && duration > 0;
                writeField(dst, a.itemInUseItemOff, active ? reinterpret_cast<uintptr_t>(item) : uintptr_t{});
                writeField(dst, a.itemInUseDurationOff, active ? duration : int32_t{});
            }
        }
        // Feed native sway and bob with subject angles and motion, leaving camera position untouched.
        auto borrow = [&](int32_t offset, auto&& copy) {
            auto to = actorComponent(local.player, offset);
            auto from = actorComponent(remote.player, offset);
            if (to && from && to != from) copy(to, from);
        };
        borrow(a.actorRotationOff, [&](void* to, void* from) {
            auto r = readField<ActorRotationData>(from, 0);
            if (std::isfinite(r.pitch) && std::isfinite(r.yaw) && std::isfinite(r.prevPitch) && std::isfinite(r.prevYaw)) {
                rotation = readField<ActorRotationData>(to, 0);
                writeField(to, 0, r);
            }
        });
        borrow(a.actorStateVectorOff, [&](void* to, void* from) {
            constexpr auto delta = offsetof(StateVectorData, posDelta);
            auto v = readField<Vec3Data>(from, delta);
            if (std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z)) {
                velocity = readField<Vec3Data>(to, delta);
                writeField(to, delta, v);
            }
        });
    }
    ~ScopedHandPass() {
        if (!runtime().isInWorld() || guard != currentGuard(context) || localPlayer(context, anchors) != local.player)
            return;
        if (changedMode) local.setMode(local.player, local.mode);
        if (offhand) applyOffhand(local, anchors, *offhand);
        local.setCarried(local.player, saved.stack.bytes);
        // Reacquire each component after both native rendering and all restoring setters.
        if (velocity) {
            if (auto dst = actorComponent(local.player, anchors.actorStateVectorOff))
                writeField(dst, offsetof(StateVectorData, posDelta), *velocity);
        }
        if (rotation) {
            if (auto dst = actorComponent(local.player, anchors.actorRotationOff)) writeField(dst, 0, *rotation);
        }
        if (use) {
            if (auto dst = useComponent(local.player, anchors)) {
                writeField(dst, anchors.itemInUseItemOff, use->item);
                writeField(dst, anchors.itemInUseDurationOff, use->duration);
            }
        }
    }
};

void* renderHandsDetour(void* screen, void* context, void* player) {
    auto orig = reinterpret_cast<decltype(&renderHandsDetour)>(loadOrigPtr(handRenderOriginal));
    if (!orig) return nullptr;
    auto& rt = runtime();
    static thread_local bool rendering{};
    if (rendering || !presentationHooks.active || presentationHooks.closing || presentationHooks.restorePending
        || rt.isStopping() || !rt.isOnGameThread() || !rt.isInWorld() || !isSanePtr(screen) || !isSanePtr(context)
        || !isSanePtr(player)) return orig(screen, context, player);
    auto& c = activeContext();
    auto const& a = rt.anchors();
    auto const& o = c.presentation.observer;
    if (!c.presentationGuard || !o.followActive || c.presentation.camera.thirdPerson || !observerBindingsReady(a)
        || player != localPlayer(c, a) || *c.presentationGuard != currentGuard(c)) return orig(screen, context, player);
    if (presentationHooks.mHideFirstPersonHands) return nullptr;
    struct RenderGuard {
        RenderGuard() { rendering = true; }
        ~RenderGuard() { rendering = false; }
    } guard;
    auto subject = subjectPlayer(presentationLevel(c, *c.presentationGuard, a), o, a);
    if (subject && subjectSleeping(subject)) return nullptr;
    InventoryView local, remote;
    if (!subject || !local.resolve(player, a) || !remote.resolve(subject, a) || local.container == remote.container)
        return orig(screen, context, player);
    auto carried = remote.get(remote.container, remote.selected);
    if (!isSanePtr(carried)) return orig(screen, context, player);
    auto tag = saveStack(local.get(local.container, local.selected), a);
    if (!tag) return orig(screen, context, player);
    ScopedHandPass pass(c, local, a, tag);
    pass.apply(remote, carried, a);
    return orig(screen, context, player);
}
#endif

bool ensureHandRenderHook(Anchors const& a) {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    static HookHandle hook;
    static std::atomic_bool installed{};
    if (!isCodePtrInImage(a.inGamePlayScreenRenderItemInHandVa, a)
        || a.inGamePlayScreenRenderItemInHandVa == a.inGamePlayScreenShouldRenderItemInHandVa) return false;
    if (loadOrigPtr(handRenderOriginal)) return true;
    return installDetour(a.inGamePlayScreenRenderItemInHandVa, a, hookEntry<&renderHandsDetour>(),
                         handRenderOriginal, hook, installed, "InGamePlayScreen::_renderItemInHand");
#else
    return false;
#endif
}

bool mirrorObserver(Context& c, ObserverState const& o, Anchors const& a) {
    auto& saved = nativeBaseline();
    if (!o.mirrorHud && !o.mirrorSkin && !saved.player) return true;
    auto player = localPlayer(c, a);
    if (!player) return false;
    saved.discardReplacedPlayer(player);
    if (!o.mirrorHud && !o.mirrorSkin && !saved.player) return true;
    auto subject = o.mirrorHud || o.mirrorSkin ? subjectPlayer(c.level.load(), o, a) : nullptr;
    if ((o.mirrorHud || o.mirrorSkin) && !subject) return false;
    ScopedMcSharedPtr                  targetSkin{Runtime::RawSharedPtr{}};
    std::unique_ptr<ScopedMcSharedPtr> skin;
    std::optional<McTagOwner>          targetOffhand;
    InventoryView                      local, remote;
    std::array<void const*, 9>         hotbar{};
    if (o.mirrorSkin) {
        if (!retainSkin(subject, a, targetSkin)) return false;
        if (!saved.skin) {
            skin = std::make_unique<ScopedMcSharedPtr>(Runtime::RawSharedPtr{});
            if (!retainSkin(player, a, *skin)) return false;
        }
    }
    if ((o.mirrorHud || saved.hud) && !local.resolve(player, a)) return false;
    if (o.mirrorHud) {
        if (!remote.resolve(subject, a) || remote.container == local.container) return false;
        if (local.setOffhand) targetOffhand = observedOffhand(c, subject, a);
        if (saved.hud && saved.hud->offhand && !local.setOffhand) return false;
        for (int i = 0; i < 9; ++i) {
            hotbar[i] = remote.get(remote.container, i);
            if (!isSanePtr(hotbar[i])) return false;
        }
        if (!saved.hud) {
            auto hud = std::make_unique<SavedHud>();
            if (!hud->capture(local, a)) return false;
            saved.hud = std::move(hud);
        }
        // Publish the owner and baseline before any native selection or stack mutation.
        saved.player = player;
        if (targetOffhand && !saved.hud->offhand) saved.hud->offhand = observedOffhand(c, player, a);
        if (!local.select(a, remote.selected, remote.mode)) return false;
    } else if (saved.hud) {
        if (!saved.hud->restore(local, a)) return false;
        saved.hud.reset();
    }
    if (skin) saved.skin = std::move(skin);
    saved.player = subject ? player : nullptr;
    if (o.mirrorSkin) {
        auto current = playerField(player, a.playerGetSkinVa, a.playerSkinOff);
        if (!current || readField<void*>(current, 0) != targetSkin.sp.ptr) applySkin(player, a, targetSkin);
    } else if (saved.skin) {
        applySkin(player, a, *saved.skin);
        saved.skin.reset();
    }
    if (o.mirrorHud) {
        for (int i = 0; i < 9; ++i) local.set(local.container, i, hotbar[i]);
        local.setCarried(player, hotbar[remote.selected]);
        if (saved.hud->offhand) {
            applyOffhand(local, a, targetOffhand ? *targetOffhand : *saved.hud->offhand);
            if (!targetOffhand) saved.hud->offhand.reset();
        }
    }
    return true;
}

void applyFog(void* weather, bool disable, Anchors const& a) {
    auto& saved = nativeBaseline();
    if (disable) {
        if (saved.weather != weather) saved.fog = readField<float>(weather, a.weatherFogLevelOff);
        saved.weather = weather;
        writeField(weather, a.weatherFogLevelOff, 0.f);
    } else {
        if (weather && saved.weather == weather) writeField(weather, a.weatherFogLevelOff, saved.fog);
        saved.weather = nullptr;
    }
}

bool finite(Vec3 p) { return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z); }
bool unit(float f) { return f >= 0 && f <= 1; }
bool positionValid(Vec3 p, float yaw, float pitch) {
    return finite(p) && std::isfinite(yaw) && std::isfinite(pitch) && std::abs(pitch) <= 90;
}
Error invalid(char const* name) { return failure(ErrorCode::InvalidArgument, name, "Invalid presentation value"); }
bool  needsBaseline(EnvironmentState const& e) {
    return e.rainLevel || e.lightningLevel || e.lockWeather || e.stopDaylightCycle || e.timeOfDay
        || e.weatherMode != visuals::ReplayWeatherMode::Recorded;
}
void environmentVisuals(EnvironmentState const& e) {
    using WeatherMode = visuals::ReplayWeatherMode;
    auto mode = e.weatherMode;
    if (mode == WeatherMode::Recorded && e.lockWeather) {
        mode = e.lightningLevel.value_or(0) > 0 ? WeatherMode::Thunder
             : e.rainLevel.value_or(0) > 0      ? WeatherMode::Rain
                                                : WeatherMode::Clear;
    }
    visuals::setReplayWeatherOverride(mode);
    auto rgb     = e.solidSkyColor.value_or(Vec3{});
    auto channel = [](float f) { return uint32_t(f * 255 + .5f); };
    visuals::setReplaySolidSky(
        e.solidSkyColor.has_value(),
        channel(rgb.x) << 16 | channel(rgb.y) << 8 | channel(rgb.z)
    );
    if (e.timeOfDay)
        visuals::setReplayWorldTimeState(*e.timeOfDay, !e.stopDaylightCycle, e.partialTickOverride.value_or(0));
    visuals::setReplayWorldTimeOverride(e.timeOfDay);
    presentationHooks.partialTick = e.partialTickOverride.value_or(-1.f);
    visuals::setReplayWorldEnvActive(needsBaseline(e) || e.solidSkyColor || e.disableFog || e.partialTickOverride);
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
char const* writeEnvironment(Context& c, WorldGuard guard, EnvironmentState const& e, WorldSample const& baseline) {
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
    auto const& old = c.presentation.environment;
    bool const rain = e.rainLevel || old.rainLevel || e.lockWeather || old.lockWeather;
    bool const lightning = e.lightningLevel || old.lightningLevel || e.lockWeather || old.lockWeather;
    bool const time = e.timeOfDay || old.timeOfDay;
    bool const cycle = e.stopDaylightCycle || old.stopDaylightCycle;
    void* weather{};
    if (rain || lightning) {
        if (rain && a.weatherRainTargetOff < 0) return "Rain target offset unresolved";
        if (lightning && a.weatherLightningTargetOff < 0) return "Lightning target offset unresolved";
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
    if (time || cycle) {
        if (a.levelTimeManagerOff < 0) return "Level time manager offset unresolved";
        if (!platform::android::timeManagerReady(level, a.levelTimeManagerOff)) return "Null level time manager";
    }
    LevelSetTimeFn setTime{};
    if (time) {
        if (!a.mcpeFound) return "Game image unavailable";
        if (a.levelSetTimeSlot < 0 || a.levelSetTimeSlot >= a.levelSlotCount) return "Invalid Level::setTime slot";
        if (!a.levelSetTimeVa) return "Level::setTime address unresolved";
        setTime = reinterpret_cast<LevelSetTimeFn>(resolveInstanceVtableFn(
            level, matches(level, a.vtableLevel) ? a.levelSetTimeSlot : -1, a.levelSetTimeVa, a
        ));
        if (!setTime) return "Level::setTime unavailable";
    }
    if (cycle) {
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
    if (rain) writeField(weather, a.weatherRainTargetOff, e.rainLevel.value_or(baseline.rainLevel));
    if (lightning) writeField(weather, a.weatherLightningTargetOff, e.lightningLevel.value_or(baseline.lightningLevel));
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
    auto mergePendingMode = [&] {
        std::lock_guard lock(fence.mutex);
        mode = std::max(mode, c.restorePendingMode);
    };
    auto finish = [&] {
        if (mode == ClearCameraMode::RestoreAndCancel) {
            if (cancelOnSuccess) *cancelOnSuccess = true;
            else cancelObserverTeleport(c);
        }
        if (&c != &activeContext()) return;
        std::unique_lock lock(fence.mutex);
        // A joined detach owns its cancellation even if the enclosing apply later fails.
        if (fence.detachCancel && (cancelOnSuccess || mode != ClearCameraMode::RestoreAndCancel)) {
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
    if (!c.presentationGuard) {
        mergePendingMode();
        return finish();
    }
    auto guard = *c.presentationGuard;
    auto& saved = nativeBaseline();
    auto const& a = rt.anchors();
    bool const sameSession = rt.isOnGameThread() && guard.generation == c.generation
                          && guard.sessionId == rt.worldSessionId() && !rt.isStopping();
    if (sameSession && rt.isInWorld()) {
        auto const current = currentGuard(c);
        if (current.sessionId == guard.sessionId && current.dimensionId != guard.dimensionId) {
            // Only fog belongs to the outgoing dimension. Keep the original session baselines.
            saved.weather = nullptr;
            c.presentationGuard = guard = current;
            if (dimensionChangeOnly && !presentationHooks.restorePending && !presentationHooks.closing) return;
        }
    }
    presentationHooks.reset();
    bool pending = false;
    if (sameSession && (saved.player || saved.weather)) {
        auto level = presentationLevel(c, guard, a);
        if (saved.player && (!level || !mirrorObserver(c, {}, a))) pending = true;
        if (saved.weather) {
            auto weather = level ? liveWeather(level, guard.dimensionId, a) : nullptr;
            saved.discardReplacedWeather(weather);
            if (!weather) pending = true;
            else if (saved.weather) applyFog(weather, false, a);
        }
    }
    mergePendingMode();
    releaseCamera(c, rt, mode, /*cancelObserver=*/false);
    rt.clearEntityVisibility();
    visuals::setHudHiddenForExport(false);
    rt.setForceHideHud(c.baselineHud);
    if (saved.perspective && rt.isOnGameThread()) {
        Perspective perspective;
        if (perspective.resolve(c, a, false)) {
            perspective.set(perspective.options, *saved.perspective);
            saved.perspective.reset();
        } else pending = true;
    }
    if (c.presentation.visibility.screenPreview) {
        if (rt.setContainerKeepOpen(c.baselinePreview)) c.presentation.visibility.screenPreview = false;
        else pending = true;
    }
    environmentVisuals({});
    if (sameSession && c.baseline) {
        if (auto reason = writeEnvironment(c, guard, {}, *c.baseline)) {
            __android_log_write(ANDROID_LOG_WARN, "Playback", reason);
            pending = true;
        } else c.baseline.reset();
    }
    // All unresolved receivers share one budget for this restoration.
    if (pending && sameSession && !presentationHooks.closing && rt.isInWorld() && ++saved.restoreAttempts < 3) {
        std::lock_guard lock(fence.mutex);
        deferRestoreLocked(c, mode);
        return;
    }
    if (pending || saved.player || saved.weather || c.baseline)
        __android_log_write(ANDROID_LOG_WARN, "Playback", "Discarding unresolved presentation baselines after teardown or retry limit");
    saved = {};
    c.presentationGuard.reset();
    c.presentation = {};
    c.baseline.reset();
    finish();
}
} // namespace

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
    // A retry contributes no new request; mergePendingMode picks up the retained mode.
    if (presentationHooks.restorePending) restorePresentationImpl(c, ClearCameraMode::ParkAtPose);
}

namespace view {
Status applyPresentation(Context& c, WorldGuard g, Presentation const& p) {
    if (p.camera.clearMode > ClearCameraMode::RestoreAndCancel) return invalid(__func__);
    return onGameThread(c, "applyPresentation", g, [&](Runtime& rt) -> Status {
        auto const& camera = p.camera;
        auto const& o      = p.observer;
        auto const& v      = p.visibility;
        auto const& e      = p.environment;
        auto const& scene  = v.scene;
        auto const& a      = rt.anchors();
        if (presentationHooks.closing) return unavailable("applyPresentation", "Runtime shutting down");
        bool const nativeFree = camera.mode == CameraMode::NativeFree;
        // A completed restore can still be followed by a failed presentation write.
        bool cancelOnSuccess = nativeFree && camera.clearMode == ClearCameraMode::RestoreAndCancel;
        auto restoreForApply = [&](ClearCameraMode mode) {
            restorePresentationImpl(c, mode, false, &cancelOnSuccess);
        };
        bool const guardChanged = c.presentationGuard && *c.presentationGuard != g;
        if (presentationHooks.restorePending || guardChanged) {
            if (guardChanged) restoreForApply(ClearCameraMode::RestoreAndCancel);
            else restoreForApply(nativeFree ? camera.clearMode : ClearCameraMode::ParkAtPose);
            if (presentationHooks.restorePending || (c.presentationGuard && *c.presentationGuard != g))
                return unavailable("applyPresentation", "Presentation restore pending");
        }
        if (!nativeFree && !camera.pose) {
            releaseCamera(c, rt, ClearCameraMode::RestoreAndCancel, /*cancelObserver=*/false);
            return invalid("camera.pose");
        }
        if (!nativeFree) {
            auto const& pose = *camera.pose;
            if (!pose.valid || !positionValid(pose.position, pose.yaw, pose.pitch) || !std::isfinite(pose.roll)
                || !(pose.fov > 1 && pose.fov < 179))
                return invalid("camera.pose");
            if (pose.roll != 0 && !presentationHooks.setup) return unavailable("cameraRoll");
            if (!rt.isCameraRenderInstalled()) return unavailable("observerPose");
        }
        bool const mirror = o.mirrorHud || o.mirrorSkin;
        if ((mirror || e.disableFog || nativeBaseline().weather || nativeBaseline().player)
            && g.sessionId != c.levelSession.load())
            return unavailable("applyPresentation", "Level changed");
        if (mirror && !o.subjectActorId && !o.followedRuntimeId) return invalid("observerSkinHud");
        if (mirror && (!rt.hasActorEnumerationBinding() || !observerBindingsReady(a))) return unavailable("observerSkinHud");
        if (!v.firstPersonHandsVisible && !presentationHooks.hands) return unavailable("firstPersonHands");
        bool const handPass = o.followActive && !camera.thirdPerson && v.firstPersonHandsVisible
                           && (o.subjectActorId || o.followedRuntimeId);
        if (handPass && (!observerBindingsReady(a) || !ensureHandRenderHook(a)))
            return unavailable("firstPersonHands", "Subject hand renderer unavailable");
        if (v.pauseParticleAging && !presentationHooks.particle) return unavailable("particleAging");
        if (v.hideSubject && !o.subjectActorId) return invalid("hideSubject");
        if (!std::ranges::is_sorted(v.hiddenRuntimeIds)
            || std::adjacent_find(v.hiddenRuntimeIds.begin(), v.hiddenRuntimeIds.end()) != v.hiddenRuntimeIds.end())
            return invalid("hiddenRuntimeIds");
        if (!unit(e.rainLevel.value_or(0)) || !unit(e.lightningLevel.value_or(0))
            || !unit(e.partialTickOverride.value_or(0)))
            return invalid("environment");
        if (e.solidSkyColor) {
            auto rgb = *e.solidSkyColor;
            if (!unit(rgb.x) || !unit(rgb.y) || !unit(rgb.z)) return invalid("solidSky");
            if (!rt.isSolidSkyHooked()) return unavailable("solidSky");
        }
        if (e.partialTickOverride && (!a.hasFrameAlphaAnchors() || !presentationHooks.frameReady()))
            return unavailable("partialTickOverride");
        if (e.disableFog && !a.hasWeatherFogAnchors()) return unavailable("disableFog");
        if (v.screenPreview && !rt.hasScreenPreviewHooks()) return unavailable("screenPreview");
        bool filter = !scene.isDefault() || !v.hiddenRuntimeIds.empty() || v.hideSubject;
        if (filter && !rt.isEntityRenderHooksInstalled()) return unavailable("entityVisibility");
        if (nativeFree && !camera.thirdPerson && !filter && !v.hideHud && !v.screenPreview && !needsBaseline(e)
            && !e.solidSkyColor && !e.disableFog && !e.partialTickOverride && !mirror && v.firstPersonHandsVisible
            && !v.pauseParticleAging && !handPass) {
            if (!c.presentationGuard) {
                releaseCamera(c, rt, camera.clearMode, /*cancelObserver=*/true);
                if (cancelOnSuccess && camera.clearMode != ClearCameraMode::RestoreAndCancel) cancelObserverTeleport(c);
            } else {
                restorePresentationImpl(c, camera.clearMode);
                if (c.presentationGuard) return unavailable("applyPresentation", "Presentation restore pending");
            }
            return okStatus();
        }
        bool const restoreBaseline = nativeFree && camera.clearMode == ClearCameraMode::RestoreAndCancel
                                  && c.presentationGuard.has_value();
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
        if (v.hideSubject) visibility.hiddenUniqueIds.insert(*o.subjectActorId);
        if (!v.hiddenRuntimeIds.empty()) {
            auto keys = world::enumerateActors(c, g);
            if (auto error = errorOf(keys)) return *error;
            for (auto const& key : std::get<0>(keys))
                if (std::ranges::binary_search(v.hiddenRuntimeIds, key.runtimeId))
                    visibility.hiddenUniqueIds.insert(key.uniqueId);
        } else if (!scene.hiddenEntities.empty()) return unavailable("entityVisibility", "Unresolved scene entity IDs");
        if (needsBaseline(e) && (restoreBaseline || !c.baseline) && !rt.isWorldEnvHooked())
            return unavailable("environment", "Time and rain hooks inactive");
        if (restoreBaseline) {
            restoreForApply(camera.clearMode);
            if (c.presentationGuard) return unavailable("applyPresentation", "Presentation restore pending");
        }
        // Sample the restored world, never the outgoing environment override.
        auto baseline = c.baseline;
        if (needsBaseline(e) && !baseline) {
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
        auto weather = e.disableFog || saved.weather ? liveWeather(c.level.load(), g.dimensionId, a) : nullptr;
        saved.discardReplacedWeather(weather);
        if ((e.disableFog || saved.weather) && (!weather || !std::isfinite(readField<float>(weather, a.weatherFogLevelOff)))) {
            if (!e.disableFog && saved.weather) {
                std::lock_guard lock(restoreFence().mutex);
                deferRestoreLocked(c, nativeFree ? camera.clearMode : ClearCameraMode::RestoreAndCancel);
            }
            return unavailable("disableFog");
        }
        Perspective perspective;
        bool const changePerspective = camera.thirdPerson != saved.perspective.has_value();
        if (changePerspective && !perspective.resolve(c, a, camera.thirdPerson)) return unavailable("perspective");
        bool const changePreview = c.presentation.visibility.screenPreview != v.screenPreview;
        bool const oldPreview = presentationHooks.previewEnabled.load();
        if (changePreview && v.screenPreview) c.baselinePreview = oldPreview;
        if (changePreview && !rt.setContainerKeepOpen(v.screenPreview || c.baselinePreview)) {
            (void)rt.setContainerKeepOpen(oldPreview);
            return unavailable("screenPreview");
        }
        bool const firstApply = !c.presentationGuard;
        if (firstApply) {
            c.baselineHud       = rt.isForceHideHud();
            c.presentationGuard = g;
        }
        if (!mirrorObserver(c, o, a)) {
            if (changePreview) (void)rt.setContainerKeepOpen(oldPreview);
            // A despawn or failed subject switch must not leave the previous player's HUD active.
            if (saved.player) restoreForApply(ClearCameraMode::RestoreAndCancel);
            else if (firstApply) c.presentationGuard.reset();
            return unavailable("observerSkinHud", "Cannot resolve live players or preserve observer state");
        }
        if (nativeFree) {
            if (!restoreBaseline) releaseCamera(c, rt, camera.clearMode, /*cancelObserver=*/false);
            copy.camera.pose.reset();
        } else {
            auto& pose = *camera.pose;
            auto  pos  = pose.position;
            rt.setCameraOverride(true, pos.x, pos.y, pos.z, pose.yaw, pose.pitch, pose.fov);
            presentationHooks.roll = pose.roll;
        }
        presentationHooks.mHideFirstPersonHands = !v.firstPersonHandsVisible;
        presentationHooks.pauseParticles        = v.pauseParticleAging;
        applyFog(weather, e.disableFog, a);
        if (changePerspective) {
            if (camera.thirdPerson) saved.perspective = perspective.original;
            perspective.set(perspective.options, camera.thirdPerson ? 1 : *saved.perspective);
            if (!camera.thirdPerson) saved.perspective.reset();
        }
        rt.setEntityVisibility(std::move(visibility));
        visuals::setHudHiddenForExport(v.hideHud);
        rt.setForceHideHud(visuals::isWholeHudHiddenNow() || c.baselineHud);
        if (auto reason = baseline ? writeEnvironment(c, g, e, *baseline) : nullptr) {
            copy.environment = c.presentation.environment;
            c.presentation = std::move(copy);
            restoreForApply(ClearCameraMode::RestoreAndCancel);
            return unavailable("environment", reason);
        }
        environmentVisuals(e);
        c.baseline     = needsBaseline(e) ? baseline : std::nullopt;
        c.presentation = std::move(copy);
        if (cancelOnSuccess) cancelObserverTeleport(c);
        return okStatus();
    });
}
Result<PlayerPose> readPlayerPose(Context& c, WorldGuard g) {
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
Result<RenderedCamera> readRenderedCamera(Context& c, WorldGuard g) {
    return onGameThread<RenderedCamera>(c, "readRenderedCamera", g, [](Runtime& rt) -> Result<RenderedCamera> {
        auto& overlay = platform::android::AndroidEglOverlay::instance();
        auto  frame   = overlay.frameCount();
        auto  v       = rt.currentRendererCameraState();
        if (!v) return unavailable("readRenderedCamera");
        if (frame != overlay.frameCount()) return failure(ErrorCode::Busy, "readRenderedCamera", "Frame changed");
        return RenderedCamera{
            {{v->x, v->y, v->z}, v->yaw, v->pitch, v->roll, v->fov, true},
            {},
            false,
            frame
        };
    });
}
Result<float> readRenderedFov(Context& c, WorldGuard g, uint64_t frame) {
    auto v = readRenderedCamera(c, g);
    if (auto e = errorOf(v)) return *e;
    auto& camera = std::get<0>(v);
    if (camera.frameIndex != frame) return failure(ErrorCode::Busy, "readRenderedFov", "Frame expired");
    return camera.pose.fov;
}
Status setObserverFeet(Context& c, WorldGuard g, Vec3 feet, float yaw, float pitch) {
    return onGameThread(c, "setObserverFeet", g, [&](Runtime& rt) -> Status {
        using namespace platform::android::detail;
        if (!positionValid(feet, yaw, pitch)) return invalid("setObserverFeet");
        cancelObserverTeleport(c);
        if (currentGuard(c) != g) return failure(ErrorCode::StaleSession, "setObserverFeet", "World changed");
        auto const& a  = rt.anchors();
        auto        ci = activeContext().clientInstance.load();
        Vec3Data eyePos{feet.x, platform::android::playerFeetToEyeY(feet.y), feet.z};
        bool const parked = parkObserverPose(ci, a, eyePos, pitch, yaw);
        if (parked) rt.markLivePosePendingNativeRefresh();
        bool const ok = parked && rt.resetMovementCorrection();
        if (!parked) return unavailable("setObserverFeet");
        if (!ok) return unavailable("setObserverFeet", "Cannot reset observer interpolation");
        return okStatus();
    });
}
Result<Ticket>
setServerObserverFeet(Context& c, WorldGuard g, Vec3 feet, float yaw, float pitch, std::function<void(Status)> done) {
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
                if (currentGuard(context) != g)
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
Status resetMovementCorrection(Context& c, WorldGuard g) {
    return onGameThread(c, "resetMovementCorrection", g, [](Runtime& rt) -> Status {
        if (!rt.resetMovementCorrection()) return unavailable("resetMovementCorrection");
        return okStatus();
    });
}
Status setInputAuthority(Context& c, InputAuthorityState const& state) {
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
Status clearParticles(Context& c, WorldGuard g) {
    return onGameThread(c, "clearParticles", g, [](Runtime& rt) -> Status {
        if (!rt.clearReplayParticlesOnGameThread())
            return unavailable("clearParticles", "Level renderer or particle clear unavailable");
        return okStatus();
    });
}
} // namespace view
} // namespace playback::game
