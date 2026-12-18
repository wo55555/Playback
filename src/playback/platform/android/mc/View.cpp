#include "playback/platform/android/input/AndroidInputBridge.h"
#include "playback/platform/android/mc/Context.h"
#include "playback/platform/android/mc/RuntimeInternal.h"
#include "playback/platform/android/renderer/AndroidEglOverlay.h"
#include "playback/visuals/ReplayWorldEnvHooks.h"
#include <algorithm>
#include <cmath>

namespace playback::game {
namespace {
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
    visuals::setReplayWorldTimeOverride(e.timeOfDay);
    visuals::setReplayWorldEnvActive(needsBaseline(e) || e.solidSkyColor.has_value());
    if (!baseline || guard != currentGuard(activeContext())) return;
    auto identity = rt.activeWorldIdentity();
    auto ticks    = e.timeOfDay.value_or(static_cast<int32_t>(baseline->timeOfDay));
    if (e.timeOfDay) visuals::setReplayWorldTimeState(ticks, !e.stopDaylightCycle, e.partialTickOverride.value_or(0));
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
    if (!c.presentationGuard) return;
    auto& rt = runtime();
    rt.clearCameraOverride();
    rt.clearEntityVisibility();
    rt.setForceHideHud(c.baselineHud);
    if (c.presentation.camera.thirdPerson) rt.setThirdPerson(false);
    if (c.presentation.visibility.screenPreview) (void)rt.setContainerKeepOpen(c.baselinePreview);
    environment(rt, *c.presentationGuard, {}, c.baseline);
    c.presentationGuard.reset();
    c.presentation = {};
    c.baseline.reset();
}
namespace view {
Status applyPresentation(Context& c, WorldGuard g, Presentation const& p) {
    return onGameThread(c, "applyPresentation", g, [&](Runtime& rt) -> Status {
        auto const& camera = p.camera;
        auto const& o      = p.observer;
        auto const& v      = p.visibility;
        auto const& e      = p.environment;
        auto const& scene  = v.scene;
        if (c.presentationGuard && *c.presentationGuard != g) restorePresentation(c);
        if (camera.mode != CameraMode::NativeFree && !camera.pose) return invalid("camera.pose");
        if (camera.pose) {
            auto const& pose = *camera.pose;
            if (!pose.valid || !positionValid(pose.position, pose.yaw, pose.pitch) || !std::isfinite(pose.roll)
                || !(pose.fov > 1 && pose.fov < 179))
                return invalid("camera.pose");
            if (pose.roll != 0) return unavailable("cameraRoll");
            if (!rt.isCameraRenderInstalled()) return unavailable("observerPose");
        }
        if (o.mirrorHud || o.mirrorSkin) return unavailable("observerSkinHud");
        if (!v.firstPersonHandsVisible) return unavailable("firstPersonHands");
        if (v.pauseParticleAging) return unavailable("particleAging");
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
        if (e.disableFog || (e.partialTickOverride && !e.timeOfDay)) return unavailable("environment");
        if (v.screenPreview && !rt.hasScreenPreviewHooks()) return unavailable("screenPreview");
        bool filter = !scene.isDefault() || !v.hiddenRuntimeIds.empty() || v.hideSubject;
        if (filter && !rt.isEntityRenderHooksInstalled()) return unavailable("entityVisibility");
        if (!camera.pose && !camera.thirdPerson && !filter && !v.hideHud && !v.screenPreview && !needsBaseline(e)
            && !e.solidSkyColor) {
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
        Presentation copy       = p;
        auto         oldPreview = c.presentation.visibility.screenPreview;
        if (oldPreview != v.screenPreview && !rt.setContainerKeepOpen(v.screenPreview)) {
            (void)rt.setContainerKeepOpen(oldPreview);
            return unavailable("screenPreview");
        }
        if (!c.presentationGuard) {
            c.baselineHud       = rt.isForceHideHud();
            c.presentationGuard = g;
        }
        if (camera.pose) {
            auto& pose = *camera.pose;
            auto  pos  = pose.position;
            rt.setCameraOverride(true, pos.x, pos.y, pos.z, pose.yaw, pose.pitch, pose.fov);
        } else rt.clearCameraOverride();
        if (camera.thirdPerson != c.presentation.camera.thirdPerson) rt.setThirdPerson(camera.thirdPerson);
        rt.setEntityVisibility(std::move(visibility));
        rt.setForceHideHud(v.hideHud || c.baselineHud);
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
