#include "playback/platform/android/input/AndroidInputBridge.h"
#include "playback/platform/android/mc/Context.h"
#include "playback/platform/android/mc/RuntimeInternal.h"
#include "playback/platform/android/renderer/AndroidEglOverlay.h"
#include "playback/visuals/ReplayWorldEnvHooks.h"
#include <algorithm>
#include <cmath>

namespace playback::platform::android::detail {
bool shouldRenderHandsDetour(void* self) {
    auto& rt = AndroidGameRuntime::instance();
    if (presentationHooks.mHideFirstPersonHands && !rt.isStopping() && rt.isInWorld()) return false;
    auto orig = reinterpret_cast<decltype(&shouldRenderHandsDetour)>(loadOrigPtr(presentationHooks.handsOriginal));
    return orig && orig(self);
}

bool observerBindingsReady(AndroidGameAnchors const& a) noexcept {
    return a.hasObserverSkinHudAnchors() && a.playerSetGameTypeSlot >= 0 && isValidVtable(a.vtableInventory, a)
        && isValidVtable(a.vtableLocalPlayer, a) && isValidVtable(a.vtableRemotePlayer, a)
        && isCodePtrInImage(a.ciGetLocalPlayerVa, a) && isCodePtrInImage(a.levelFetchEntityVa, a)
        && isCodePtrInImage(a.playerGetSkinVa, a) && isCodePtrInImage(a.playerUpdateSkinVa, a)
        && isCodePtrInImage(a.playerGetSuppliesVa, a) && isCodePtrInImage(a.playerInventorySelectSlotVa, a)
        && isCodePtrInImage(a.playerGetGameTypeVa, a) && isCodePtrInImage(a.itemStackBaseSaveVa, a)
        && hasPersistentNbtHooks(a) && isCodePtrInImage(a.itemStackFromTagVa, a)
        && isCodePtrInImage(a.itemStackDtorVa, a);
}
} // namespace playback::platform::android::detail

namespace playback::game {
using platform::android::detail::liveWeather;
using platform::android::detail::observerBindingsReady;
using platform::android::detail::presentationHooks;
using platform::android::detail::readField;
namespace {
using namespace platform::android::detail;
using Anchors = platform::android::AndroidGameAnchors;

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
    void (*setMode)(void*, int){};
    int selected{}, mode{};

    bool resolve(void* p, Anchors const& a) {
        player   = p;
        supplies = playerField(p, a.playerGetSuppliesVa, a.playerSuppliesOff);
        if (!supplies) return false;
        container = readField<void*>(supplies, a.playerInventoryContainerOff);
        if (!matches(container, a.vtableInventory)) return false;
        get      = reinterpret_cast<decltype(get)>(resolveInstanceVtableFn(container, a.inventoryGetItemSlot, 0, a));
        set      = reinterpret_cast<decltype(set)>(resolveInstanceVtableFn(container, a.inventorySetItemSlot, 0, a));
        setMode  = reinterpret_cast<decltype(setMode)>(resolveInstanceVtableFn(p, a.playerSetGameTypeSlot, 0, a));
        selected = readField<int>(supplies, a.playerInventorySelectedOff);
        mode     = reinterpret_cast<int (*)(void*)>(mc::stripTag(a.playerGetGameTypeVa))(p);
        return get && set && setMode && selected >= 0 && selected < 9;
    }
    void select(Anchors const& a, int slot, int gameType) const {
        using Select = bool (*)(void*, int, int8_t);
        if (selected != slot) reinterpret_cast<Select>(mc::stripTag(a.playerInventorySelectSlotVa))(supplies, slot, 0);
        if (mode != gameType) setMode(player, gameType);
    }
};

struct SavedHud {
    int selected{}, mode{};
    // Preserve native tags, never a shallow copy of an ItemStack's owning fields.
    std::vector<McTagOwner> tags;
    bool                    capture(InventoryView const& inventory, Anchors const& a) {
        selected = inventory.selected;
        mode     = inventory.mode;
        tags.reserve(9);
        using Save              = McCompoundTagSret (*)(void const*, uint8_t const*);
        constexpr uint8_t clone = 2;
        for (int i = 0; i < 9; ++i) {
            auto item = inventory.get(inventory.container, i);
            if (!isSanePtr(item)) return false;
            // Use the same empty-stack encoding as World.cpp; save requires a live item.
            if (!readField<uint8_t>(item, 0x23) || (!readField<void*>(item, 8) && !readField<uint8_t>(item, 0x22))) {
                tags.push_back(readPersistentTag(a, std::string_view{"\x0a\x00\x00\x00", 4}));
                if (!tags.back()) return false;
                continue;
            }
            auto tag = reinterpret_cast<Save>(mc::stripTag(a.itemStackBaseSaveVa))(item, &clone);
            if (!isSanePtr(tag.ptr)) return false;
            tags.emplace_back(tag.ptr, reinterpret_cast<McDestructor>(mc::stripTag(a.compoundTagDeletingDtorVa)));
        }
        return true;
    }
    void restore(InventoryView const& inventory, Anchors const& a) const {
        using FromTag = McItemStackSret (*)(void const*);
        for (int i = 0; i < 9; ++i) {
            auto       item = reinterpret_cast<FromTag>(mc::stripTag(a.itemStackFromTagVa))(tags[i].get());
            McTagOwner destroy(item.bytes, reinterpret_cast<McDestructor>(mc::stripTag(a.itemStackDtorVa)));
            inventory.set(inventory.container, i, item.bytes);
        }
        inventory.select(a, selected, mode);
    }
};

// Game-thread only. Remember identities for comparison; re-resolve every native receiver before use.
struct NativeBaseline {
    void *                             player{}, *weather{};
    float                              fog{};
    std::unique_ptr<ScopedMcSharedPtr> skin;
    std::unique_ptr<SavedHud>          hud;
};
NativeBaseline& nativeBaseline() {
    static auto* saved = new NativeBaseline;
    return *saved;
}

bool mirrorObserver(Context& c, ObserverState const& o, Anchors const& a) {
    auto& saved = nativeBaseline();
    if (!o.mirrorHud && !o.mirrorSkin && !saved.player) return true;
    auto player = localPlayer(c, a);
    if (!player || (saved.player && saved.player != player)) return false;
    auto subject = o.mirrorHud || o.mirrorSkin ? subjectPlayer(c.level.load(), o, a) : nullptr;
    if ((o.mirrorHud || o.mirrorSkin) && !subject) return false;
    ScopedMcSharedPtr                  targetSkin{Runtime::RawSharedPtr{}};
    std::unique_ptr<ScopedMcSharedPtr> skin;
    std::unique_ptr<SavedHud>          hud;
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
        for (int i = 0; i < 9; ++i) {
            hotbar[i] = remote.get(remote.container, i);
            if (!isSanePtr(hotbar[i])) return false;
        }
        if (!saved.hud) {
            hud = std::make_unique<SavedHud>();
            if (!hud->capture(local, a)) return false;
        }
    }
    if (skin) saved.skin = std::move(skin);
    if (hud) saved.hud = std::move(hud);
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
        local.select(a, remote.selected, remote.mode);
    } else if (saved.hud) {
        saved.hud->restore(local, a);
        saved.hud.reset();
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
    return e.rainLevel || e.lightningLevel || e.lockWeather || e.stopDaylightCycle || e.timeOfDay;
}
void environment(Runtime& rt, WorldGuard guard, EnvironmentState const& e, std::optional<WorldSample> const& baseline) {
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
    if (!baseline || guard != currentGuard(activeContext())) return;
    auto identity = rt.activeWorldIdentity();
    auto ticks    = e.timeOfDay.value_or(static_cast<int32_t>(baseline->timeOfDay));
    rt.applyWorldTimeAsync(ticks, {}, {guard.generation, guard.sessionId, identity.levelId, identity.worldName});
    rt.setDaylightCycleStoppedAsync(
        e.stopDaylightCycle || !baseline->daylightCycle,
        {},
        {guard.generation, guard.sessionId, identity.levelId, identity.worldName}
    );
    rt.pinWeatherAsync(
        e.rainLevel.value_or(baseline->rainLevel),
        e.lightningLevel.value_or(baseline->lightningLevel),
        0,
        false,
        {},
        {guard.generation, guard.sessionId, identity.levelId, identity.worldName}
    );
}
} // namespace
void restorePresentation(Context& c) {
    using namespace platform::android::detail;
    auto& rt = runtime();
    if (!rt.isOnGameThread() && &c == &activeContext()) {
        // The singleton context survives callback teardown. Native owners must
        // also be released on the game thread; shutdown drains this path first.
        if (presentationHooks.active && !rt.isStopping())
            rt.enqueueGameThreadCallback([] { restorePresentation(activeContext()); });
        return;
    }
    if (!c.presentationGuard) return;
    presentationHooks.reset();
    auto const guard = *c.presentationGuard;
    if (rt.isOnGameThread() && (nativeBaseline().player || nativeBaseline().weather)
        && guard.sessionId == rt.worldSessionId() && guard.sessionId == c.levelSession.load()) {
        auto const& a     = rt.anchors();
        auto        ci    = c.clientInstance.load();
        auto        level = isSanePtr(ci) && isCodePtrInImage(a.ciGetLevelVa, a)
                              ? reinterpret_cast<CiPtrFn>(mc::stripTag(a.ciGetLevelVa))(ci)
                              : nullptr;
        if (isSanePtr(level) && level == c.level.load()) {
            (void)mirrorObserver(c, {}, a);
            if (nativeBaseline().weather) applyFog(liveWeather(level, guard.dimensionId, a), false, a);
        }
    }
    nativeBaseline() = {};
    rt.clearCameraOverride();
    rt.clearEntityVisibility();
    rt.setForceHideHud(c.baselineHud);
    if (c.presentation.camera.thirdPerson) rt.setThirdPerson(false);
    if (c.presentation.visibility.screenPreview) (void)rt.setContainerKeepOpen(c.baselinePreview);
    environment(rt, *c.presentationGuard, {}, c.baseline);
    c.presentationGuard.reset();
    c.presentation = {};
    c.baseline.reset();
    presentationHooks.active = false;
}
namespace view {
Status applyPresentation(Context& c, WorldGuard g, Presentation const& p) {
    return onGameThread(c, "applyPresentation", g, [&](Runtime& rt) -> Status {
        auto const& camera = p.camera;
        auto const& o      = p.observer;
        auto const& v      = p.visibility;
        auto const& e      = p.environment;
        auto const& scene  = v.scene;
        auto const& a      = rt.anchors();
        if (presentationHooks.closing) return unavailable("applyPresentation", "Runtime shutting down");
        if (c.presentationGuard && *c.presentationGuard != g) restorePresentation(c);
        if (camera.mode != CameraMode::NativeFree && !camera.pose) return invalid("camera.pose");
        if (camera.pose) {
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
        if (mirror && !observerBindingsReady(a)) return unavailable("observerSkinHud");
        if (!v.firstPersonHandsVisible && !presentationHooks.hands) return unavailable("firstPersonHands");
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
        if (!camera.pose && !camera.thirdPerson && !filter && !v.hideHud && !v.screenPreview && !needsBaseline(e)
            && !e.solidSkyColor && !e.disableFog && !e.partialTickOverride && !mirror && v.firstPersonHandsVisible
            && !v.pauseParticleAging) {
            restorePresentation(c);
            return okStatus();
        }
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
        auto baseline = c.baseline;
        if (needsBaseline(e) && !baseline) {
            if (!rt.isWorldEnvHooked()) return unavailable("environment");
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
        auto weather =
            e.disableFog || nativeBaseline().weather ? liveWeather(c.level.load(), g.dimensionId, a) : nullptr;
        if ((e.disableFog || nativeBaseline().weather)
            && (!weather || !std::isfinite(readField<float>(weather, a.weatherFogLevelOff))))
            return unavailable("disableFog");
        auto oldPreview = c.presentation.visibility.screenPreview;
        if (oldPreview != v.screenPreview && !rt.setContainerKeepOpen(v.screenPreview)) {
            (void)rt.setContainerKeepOpen(oldPreview);
            return unavailable("screenPreview");
        }
        if (!mirrorObserver(c, o, a)) {
            if (oldPreview != v.screenPreview) (void)rt.setContainerKeepOpen(oldPreview);
            return unavailable("observerSkinHud", "Cannot resolve live players or preserve observer state");
        }
        if (!c.presentationGuard) {
            c.baselineHud       = rt.isForceHideHud();
            c.presentationGuard = g;
        }
        if (camera.pose) {
            auto& pose = *camera.pose;
            auto  pos  = pose.position;
            rt.setCameraOverride(true, pos.x, pos.y, pos.z, pose.yaw, pose.pitch, pose.fov);
            presentationHooks.roll = pose.roll;
        } else rt.clearCameraOverride();
        presentationHooks.mHideFirstPersonHands = !v.firstPersonHandsVisible;
        presentationHooks.pauseParticles        = v.pauseParticleAging;
        applyFog(weather, e.disableFog, a);
        if (camera.thirdPerson != c.presentation.camera.thirdPerson) rt.setThirdPerson(camera.thirdPerson);
        rt.setEntityVisibility(std::move(visibility));
        rt.setForceHideHud(v.hideHud || c.baselineHud);
        if (c.presentation.environment.timeOfDay && !e.timeOfDay) visuals::setReplayWorldEnvActive(false);
        environment(rt, g, e, baseline);
        c.baseline     = needsBaseline(e) ? baseline : std::nullopt;
        c.presentation = std::move(copy);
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
        auto const& a  = rt.anchors();
        auto        ci = activeContext().clientInstance.load();
        if (!isSanePtr(ci) || !isCodePtrInImage(a.ciGetLocalPlayerVa, a) || a.actorStateVectorOff < 0
            || a.actorRotationOff < 0)
            return unavailable("setObserverFeet");
        auto player = reinterpret_cast<CiGetLocalPlayerFn>(mc::stripTag(a.ciGetLocalPlayerVa))(ci);
        if (!isSanePtr(player)) return unavailable("setObserverFeet");
        auto state    = readField<void*>(player, a.actorStateVectorOff);
        auto rotation = readField<void*>(player, a.actorRotationOff);
        if (!isSanePtr(state) || !isSanePtr(rotation)) return unavailable("setObserverFeet");
        Vec3Data pos{feet.x, feet.y, feet.z};
        Vec2Data rot{pitch, yaw};
        if (isCodePtrInImage(a.actorSetPosVa, a))
            reinterpret_cast<ActorSetPosFn>(mc::stripTag(a.actorSetPosVa))(player, &pos);
        if (isCodePtrInImage(a.actorSetRotVa, a))
            reinterpret_cast<ActorSetRotFn>(mc::stripTag(a.actorSetRotVa))(player, &rot);
        writeField(state, 0, pos);
        writeField(rotation, 0, rot);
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
        {
            std::lock_guard lock(c.mutex);
            if (c.observerDone || !c.fence->owner)
                return failure(ErrorCode::Busy, "setServerObserverFeet", "Observer write pending");
            c.observerDone   = std::move(done);
            c.observerCancel = cancel;
            fence            = c.fence;
        }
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
                    finish = std::move(context.observerDone);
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
    return onGameThread(c, "clearParticles", g, [](Runtime& rt) {
        rt.clearReplayParticlesOnGameThread();
        return okStatus();
    });
}
} // namespace view
} // namespace playback::game
