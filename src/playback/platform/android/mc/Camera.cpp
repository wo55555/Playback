#include "playback/platform/android/runtime/AndroidGameRuntime.h"

#include "playback/platform/android/abi/Structs.h"
#include "playback/platform/android/mc/AddressNorm.h"
#include "playback/platform/android/mc/Context.h"
#include "playback/platform/android/mc/RuntimeInternal.h"

#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/events/GameBus.h"
#include "playback/core/replay/ReplaySampleTime.h"
#include "playback/core/replay/SimulationModePolicy.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/keyframe/ThirdPersonPullBack.h"
#include "playback/utils/Log.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>

namespace playback::game {
void cancelObserverTeleport(Context& c);
}

namespace playback::platform::android {

using namespace detail;

namespace {
struct CapturedSetupCameraState {
    bool                                  valid{};
    uint64_t                              sessionId{};
    std::chrono::steady_clock::time_point capturedAt{};
    bool                                  hasPos{};
    float                                 x{}, y{}, z{};
    float                                 yaw{}, pitch{}, roll{};
};

std::mutex               gCapturedSetupCameraMutex;
CapturedSetupCameraState gCapturedSetupCamera{};
constexpr auto           kCapturedSetupCameraMaxAge = std::chrono::milliseconds(500);

void captureNativeSetupCamera(void* lrp, void* camera, AndroidGameRuntime const& rt) noexcept {
    if (rt.isStopping() || !rt.isInWorld() || !isSanePtr(camera)) {
        std::lock_guard lock(gCapturedSetupCameraMutex);
        gCapturedSetupCamera = {};
        return;
    }
    auto const& a = rt.anchors();
    std::optional<core::camera::CameraBasis> basis;
    glm::mat4x4 viewMat{};
    if (isSanePtr(lrp) && a.lrpViewMatrixOff >= 0
        && readProcessMemory(
            mc::stripTag(lrp) + static_cast<uintptr_t>(a.lrpViewMatrixOff), sizeof(viewMat), &viewMat
        )) {
        basis = core::camera::basisFromModelView(viewMat);
    }
    if (!basis && isCodePtrInImage(a.matrixStackGetTopVa, a)) {
        auto        top    = reinterpret_cast<void* (*)(void*)>(mc::stripTag(a.matrixStackGetTopVa));
        auto const* matrix = static_cast<float const*>(top(camera));
        if (isSanePtr(matrix) && readProcessMemory(mc::stripTag(matrix), sizeof(viewMat), &viewMat)) {
            basis = core::camera::basisFromModelView(viewMat);
        }
    }
    if (!basis && isSanePtr(lrp) && a.lrpCameraForwardOff >= 0 && a.lrpCameraUpOff >= 0) {
        Vec3Data fwd{}, up{};
        if (readProcessMemory(mc::stripTag(lrp) + static_cast<uintptr_t>(a.lrpCameraForwardOff), sizeof(fwd), &fwd)
            && readProcessMemory(mc::stripTag(lrp) + static_cast<uintptr_t>(a.lrpCameraUpOff), sizeof(up), &up)) {
            glm::vec3 const f{fwd.x, fwd.y, fwd.z};
            glm::vec3 const u{up.x, up.y, up.z};
            // Left-handed Bedrock basis: right = forward x up (yaw=0 -> fwd=(0,0,1), up=(0,1,0), right=(-1,0,0)).
            glm::vec3 const r{f.y * u.z - f.z * u.y, f.z * u.x - f.x * u.z, f.x * u.y - f.y * u.x};
            basis = core::camera::basisFromAxes(r, u, f);
        }
    }
    if (!basis) return;
    auto const angles = core::camera::anglesFromBasis(*basis);
    if (!std::isfinite(angles.yaw) || !std::isfinite(angles.pitch) || !std::isfinite(angles.roll)) return;

    CapturedSetupCameraState next{};
    next.valid      = true;
    next.sessionId  = rt.worldSessionId();
    next.capturedAt = std::chrono::steady_clock::now();
    next.yaw        = angles.yaw;
    next.pitch      = angles.pitch;
    next.roll       = angles.roll;
    Vec3Data eye{};
    if (isSanePtr(lrp) && a.lrpCameraPosOff >= 0
        && readProcessMemory(mc::stripTag(lrp) + static_cast<uintptr_t>(a.lrpCameraPosOff), sizeof(eye), &eye)
        && std::isfinite(eye.x) && std::isfinite(eye.y) && std::isfinite(eye.z)) {
        next.hasPos = true;
        next.x      = eye.x;
        next.y      = eye.y;
        next.z      = eye.z;
    }
    std::lock_guard lock(gCapturedSetupCameraMutex);
    gCapturedSetupCamera = next;
}
} // namespace

namespace detail {
bool readFreshCapturedSetupCamera(
    uint64_t sessionId,
    float&   outYaw,
    float&   outPitch,
    float&   outRoll,
    float&   outX,
    float&   outY,
    float&   outZ,
    bool&    outHasPos
) noexcept {
    auto const now = std::chrono::steady_clock::now();
    std::lock_guard lock(gCapturedSetupCameraMutex);
    if (!gCapturedSetupCamera.valid || gCapturedSetupCamera.sessionId != sessionId) return false;
    if (now < gCapturedSetupCamera.capturedAt
        || (now - gCapturedSetupCamera.capturedAt) > kCapturedSetupCameraMaxAge) {
        return false;
    }
    outYaw    = gCapturedSetupCamera.yaw;
    outPitch  = gCapturedSetupCamera.pitch;
    outRoll   = gCapturedSetupCamera.roll;
    outX      = gCapturedSetupCamera.x;
    outY      = gCapturedSetupCamera.y;
    outZ      = gCapturedSetupCamera.z;
    outHasPos = gCapturedSetupCamera.hasPos;
    return true;
}
} // namespace detail

void detail::setupCameraDetour(void* lrp, void* camera, float alpha) {
    auto original = reinterpret_cast<decltype(&setupCameraDetour)>(loadOrigPtr(presentationHooks.setupOriginal));
    if (!original) return;
    original(lrp, camera, alpha);
    auto& rt = AndroidGameRuntime::instance();
    // Capture the real native camera pose (including bed/sleeping rotation) before the
    // non-spectator early return, while keeping all camera override writes guarded below.
    captureNativeSetupCamera(lrp, camera, rt);
    if (!isSanePtr(camera) || rt.isStopping() || !rt.isInWorld() || !rt.isCameraRenderInstalled()) return;
    auto const ctx      = keyframe::currentCameraTimelineRenderContext();
    bool const isExport = ctx && ctx->source == keyframe::CameraTimelineSource::Export;
    if (!isExport && playback::core::replay::isNonSpectatorSession(game::client::sessionState(game::activeContext()))) return;
    std::optional<keyframe::CameraRenderState> orientation;
    if (ctx && ctx->sample && core::camera::isFiniteCameraState(ctx->sample->state))
        orientation = ctx->sample->state;
    else orientation = mc::readCameraOverride(rt);
    float const degrees = presentationHooks.roll.load();
    if (!orientation && !core::camera::hasSignificantRoll(degrees)) return;
    auto const& a      = rt.anchors();
    auto        top    = reinterpret_cast<void* (*)(void*)>(mc::stripTag(a.matrixStackGetTopVa));
    auto*       matrix = static_cast<float*>(top(camera));
    if (!isSanePtr(matrix)) return;
    auto const update = reinterpret_cast<void (*)(void*)>(mc::stripTag(a.cameraUpdateVa));
    if (orientation) {
        Vec3Data const eye{orientation->x, orientation->y, orientation->z};
        auto const     basis = core::camera::basisFromState(*orientation);
        if (!core::camera::applyCameraPoseToViewMatrix(matrix, {eye.x, eye.y, eye.z}, basis)) return;
        update(camera);
        if (isSanePtr(lrp) && a.hasLrpCameraStateOffsets()) {
            writeField(lrp, a.lrpCameraPosOff, eye);
            writeField(lrp, a.lrpCameraTargetPosOff, eye);
            writeField(lrp, a.lrpNegCameraTargetPosOff, Vec3Data{-eye.x, -eye.y, -eye.z});
            std::memcpy(reinterpret_cast<uint8_t*>(lrp) + a.lrpViewMatrixOff, matrix, sizeof(float) * 16u);
            writeField(lrp, a.lrpCameraForwardOff, Vec3Data{basis.forward.x, basis.forward.y, basis.forward.z});
            writeField(lrp, a.lrpCameraUpOff, Vec3Data{basis.up.x, basis.up.y, basis.up.z});
        }
    } else {
        float const angle = -degrees * core::camera::kRadiansPerDegree;
        float const c = std::cos(angle), s = std::sin(angle);
        // Left multiply each column, including translation, by the view-space rotation.
        for (int i = 0; i < 16; i += 4) {
            float const x = matrix[i], y = matrix[i + 1];
            matrix[i]     = c * x - s * y;
            matrix[i + 1] = s * x + c * y;
        }
        update(camera);
    }
}

namespace {

struct ObserverComponents {
    void* player;
    void* state;
    void* rotation;
};

std::optional<ObserverComponents> observerComponents(
    void* ci, AndroidGameAnchors const& a, bool allowPartial = false
) noexcept {
    if (!isSanePtr(ci) || !isCodePtrInImage(a.ciGetLocalPlayerVa, a)) return std::nullopt;
    auto* player = reinterpret_cast<CiGetLocalPlayerFn>(mc::stripTag(a.ciGetLocalPlayerVa))(ci);
    if (!isSanePtr(player)) return std::nullopt;
    auto* state    = a.actorStateVectorOff >= 0 ? readField<void*>(player, a.actorStateVectorOff) : nullptr;
    auto* rotation = a.actorRotationOff >= 0 ? readField<void*>(player, a.actorRotationOff) : nullptr;
    if (!isSanePtr(state)) state = nullptr;
    if (!isSanePtr(rotation)) rotation = nullptr;
    if (!allowPartial && (!state || !rotation)) return std::nullopt;
    return ObserverComponents{player, state, rotation};
}

using abi::kActorHeadRotationComponentId;
using abi::kMovementInterpolatorComponentId;
using abi::kRenderPositionComponentId;
using abi::kRenderRotationComponentId;
using abi::MovementInterpolatorData;

template <size_t N>
void* observerComponent(void* player, uint32_t componentId, uint8_t (&bytes)[N]) noexcept {
    uintptr_t component{};
    // Capture only the final, version-checked component read, never a registry or page pointer.
    auto const reader = [&](uintptr_t address, size_t size, void* out) noexcept {
        if (!readProcessMemory(address, size, out)) return false;
        if (out == bytes) component = address;
        return true;
    };
    auto const probe = probeEntityComponentBytes(
        reader,
        reinterpret_cast<uintptr_t>(player),
        componentId,
        sizeof(bytes),
        0,
        bytes,
        sizeof(bytes)
    );
    if (probe.stage != ProbeStage::ok || !isSaneAddr(component)) return nullptr;
    return reinterpret_cast<void*>(component);
}

std::optional<bool> observerRidingState(void* player) noexcept {
    if (!isSanePtr(player)) return std::nullopt;
    // Stride-safe sparse membership check matching Entities.cpp::hasActorTag;
    // returns std::nullopt on indeterminate probes so callers fail safe to teleport().
    constexpr uint32_t kPassengerComponentId = 0x98E40C0Eu;
    static_assert(fnv1a32("PassengerComponent") == kPassengerComponentId);
    bool       entityIdRead = false, matched = false, slotRead = false;
    auto const reader = [&](uintptr_t address, size_t bytes, void* out) noexcept {
        if (slotRead) {
            if (bytes != sizeof(uint64_t)) return false;
            *static_cast<uint64_t*>(out) = 0; // Supply a null dense table for sparse-only membership probe.
            return true;
        }
        address = mc::stripTag(address);
        if (!isSanePtr(reinterpret_cast<void const*>(address)) || !readProcessMemory(address, bytes, out))
            return false;
        if (bytes == sizeof(uint32_t)) {
            // probeEntityComponentBytes reads entityId before the first type key.
            if (!entityIdRead) entityIdRead = true;
            else if (matched) slotRead = true;
            else matched = *static_cast<uint32_t*>(out) == kPassengerComponentId;
        }
        return true;
    };
    uint8_t    unused{};
    auto const result =
        probeEntityComponentBytes(reader, mc::stripTag(player), kPassengerComponentId, 1, 0, &unused, 1);
    if (slotRead && result.stage == ProbeStage::denseNull) return true;
    // pageOutOfRange conflates an out-of-range page index with null, inverted, or misaligned page bounds.
    if (result.stage == ProbeStage::typeNotRegistered || result.stage == ProbeStage::pageNull
        || result.stage == ProbeStage::versionMismatch) {
        return false;
    }
    return std::nullopt;
}

template <class T>
struct ObserverField {
    void*   address{};
    uint8_t bytes[sizeof(T)]{};

    void capture(void* ptr) noexcept {
        address = ptr;
        if (ptr) std::memcpy(bytes, ptr, sizeof(T));
    }
    void probe(void* player, uint32_t id) noexcept { address = observerComponent(player, id, bytes); }
    T saved() const noexcept { return readField<T>(bytes, 0); }
    void write(T const& value) const noexcept {
        if (address) writeField(address, 0, value);
    }
    void restore() const noexcept {
        if (address) std::memcpy(address, bytes, sizeof(T));
    }
};

struct ObserverPoseFields {
    ObserverField<StateVectorData>          state;
    ObserverField<Vec3Data>                 renderPosition;
    ObserverField<ActorRotationData>        rotation;
    ObserverField<Vec2Data>                 renderRotation, headRotation;
    ObserverField<MovementInterpolatorData> movement;

    void capture(ObserverComponents const& c) noexcept {
        state.capture(c.state);
        renderPosition.probe(c.player, kRenderPositionComponentId);
        rotation.capture(c.rotation);
        renderRotation.probe(c.player, kRenderRotationComponentId);
        headRotation.probe(c.player, kActorHeadRotationComponentId);
        movement.probe(c.player, kMovementInterpolatorComponentId);
    }
};

thread_local bool               observerPinned{};
thread_local ObserverPoseFields renderFields{};

void writeObserverPose(ObserverPoseFields const& fields, Vec3Data eye, float pitch, float yaw) noexcept {
    fields.state.write({eye, eye, {}});
    fields.renderPosition.write(eye);
    fields.rotation.write({pitch, yaw, pitch, yaw});
    fields.renderRotation.write({pitch, yaw});
    fields.headRotation.write({yaw, yaw});
    fields.movement.write({eye, {pitch, yaw}, yaw, 0, 0, 0, 0, {}});
}

bool observerAlreadyParked(void* ci, AndroidGameAnchors const& a, Vec3Data eye, float pitch, float yaw) noexcept {
    auto const components = observerComponents(ci, a);
    if (!components) return false;
    auto const matchesEye = [&](Vec3Data pos) {
        return std::fabs(pos.x - eye.x) <= 1e-3f && std::fabs(pos.y - eye.y) <= 1e-3f
            && std::fabs(pos.z - eye.z) <= 1e-3f;
    };
    auto const matchesYaw = [&](float value) {
        return std::isfinite(value - yaw) && std::fabs(core::camera::wrapDegrees180(value - yaw)) <= 0.05f;
    };
    auto const matchesRotation = [&](Vec2Data rot) {
        return matchesYaw(rot.y) && std::fabs(rot.x - pitch) <= 0.05f;
    };
    auto const state = readField<StateVectorData>(components->state, 0);
    auto const rot   = readField<ActorRotationData>(components->rotation, 0);
    if (!(matchesEye(state.pos) && matchesEye(state.posPrev) && std::fabs(state.posDelta.x) <= 1e-4f
          && std::fabs(state.posDelta.y) <= 1e-4f && std::fabs(state.posDelta.z) <= 1e-4f
          && matchesRotation({rot.pitch, rot.yaw}) && matchesRotation({rot.prevPitch, rot.prevYaw}))) return false;
    ObserverPoseFields fields;
    fields.capture(*components);
    if (fields.headRotation.address) {
        auto const head = fields.headRotation.saved();
        if (!matchesYaw(head.x) || !matchesYaw(head.y)) return false;
    }
    return (!fields.renderPosition.address || matchesEye(fields.renderPosition.saved()))
        && (!fields.renderRotation.address || matchesRotation(fields.renderRotation.saved()))
        && (!fields.movement.address || !fields.movement.saved().isActive);
}

void stopObserverInterpolation(
    void* player, AndroidGameAnchors const& a, bool interpolatorKnown = false, void* knownInterpolator = nullptr
) noexcept {
    void* interpolator = knownInterpolator;
    uint8_t bytes[sizeof(MovementInterpolatorData)]{};
    if (!interpolatorKnown) {
        interpolator = observerComponent(player, kMovementInterpolatorComponentId, bytes);
    }
    if (!interpolator) return;
    if (isCodePtrInImage(a.movementInterpolatorStopVa, a)) {
        reinterpret_cast<MovementInterpolatorStopFn>(mc::stripTag(a.movementInterpolatorStopVa))(interpolator);
    } else {
        writeField<Vec3Data>(interpolator, offsetof(MovementInterpolatorData, pos), {});
        writeField<Vec2Data>(interpolator, offsetof(MovementInterpolatorData, rot), {});
        writeField<float>(interpolator, offsetof(MovementInterpolatorData, headYaw), 0.0f);
        writeField<int32_t>(interpolator, offsetof(MovementInterpolatorData, posSteps), 0);
        writeField<int32_t>(interpolator, offsetof(MovementInterpolatorData, rotSteps), 0);
        writeField<int32_t>(interpolator, offsetof(MovementInterpolatorData, headYawSteps), 0);
        writeField<uint8_t>(interpolator, offsetof(MovementInterpolatorData, isActive), 0);
    }
}

} // namespace

AndroidGameRuntime::ScopedObserverRenderPose::ScopedObserverRenderPose(
    AndroidGameRuntime& rt, void* ci, std::optional<keyframe::CameraRenderState> const& pose
) noexcept {
    if (!pose || !core::camera::isFiniteCameraState(*pose) || !rt.isOnGameThread()
        || rt.isStopping() || !rt.isInWorld() || !isSanePtr(ci)) return;
    if (gActiveRenderPoseScope) {
        // Nested renders share the outermost snapshot.
        mPrev                  = gActiveRenderPoseScope;
        mCommitted             = mPrev->committed();
        gActiveRenderPoseScope = this;
        return;
    }
    if (observerPinned) return;
    observerPinned = true;
    auto const components = observerComponents(ci, rt.mDetourAnchors, true);
    if (!components) {
        observerPinned = false;
        return;
    }
    renderFields.capture(*components);
    mPinned                = true;
    gActiveRenderPoseScope = this;
    writeObserverPose(renderFields, {pose->x, pose->y, pose->z}, pose->pitch, pose->yaw);
}

AndroidGameRuntime::ScopedObserverRenderPose::~ScopedObserverRenderPose() {
    if (gActiveRenderPoseScope == this) gActiveRenderPoseScope = mPrev;
    if (!mPinned) return;
    if (!mCommitted) {
        renderFields.movement.restore();
        renderFields.headRotation.restore();
        renderFields.renderRotation.restore();
        renderFields.rotation.restore();
        renderFields.renderPosition.restore();
        renderFields.state.restore();
    }
    mPinned = false;
    renderFields = {};
    observerPinned = false;
}

namespace detail {
bool shouldRenderHandsDetour(void* self) {
    auto& rt = AndroidGameRuntime::instance();
    if (presentationHooks.mHideFirstPersonHands && !rt.isStopping() && rt.isInWorld()) {
        // In 1P follow mode keep the hand pass alive so renderHandsDetour can hide only
        // the observer hand (via Spectator game type) while preserving 1P overlays.
        auto const& c = game::activeContext();
        bool const  inFirstPersonFollow =
            c.presentationGuard && c.presentation.observer.followActive && !c.presentation.camera.thirdPerson;
        if (!inFirstPersonFollow) return false;
    }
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
        && (isCodePtrInImage(a.playerGetSkinVa, a) || a.playerSkinOff >= 0)
        && isCodePtrInImage(a.playerUpdateSkinVa, a)
        && (isCodePtrInImage(a.playerGetSuppliesVa, a) || a.playerSuppliesOff >= 0)
        && isCodePtrInImage(a.playerInventorySelectSlotVa, a)
        && isCodePtrInImage(a.playerGetGameTypeVa, a) && isCodePtrInImage(a.itemStackBaseSaveVa, a)
        && hasPersistentNbtHooks(a) && isCodePtrInImage(a.itemStackFromTagVa, a)
        && isCodePtrInImage(a.itemStackDtorVa, a) && a.actorSetCarriedItemSlot >= 0
        && isCodePtrInImage(a.actorSetCarriedItemVa, a);
}

bool parkObserverPose(void* ci, AndroidGameAnchors const& a, Vec3Data eye, float pitch, float yaw) noexcept {
    if (!std::isfinite(eye.x) || !std::isfinite(eye.y) || !std::isfinite(eye.z) || !std::isfinite(pitch)
        || !std::isfinite(yaw)) return false;
    auto const components = observerComponents(ci, a);
    if (!components) return false;
    auto* const player = components->player;
    auto const prevState = readField<StateVectorData>(components->state, 0);
    auto const curRot = readField<ActorRotationData>(components->rotation, 0);
    bool const fromSavedScope = AndroidGameRuntime::observerRenderScoped() && observerPinned
        && renderFields.state.address == components->state;
    Vec3Data const actualPos = fromSavedScope ? renderFields.state.saved().pos : prevState.pos;
    auto const teleport = resolveInstanceVtableFn(player, a.actorTeleportToSlot, 0, a);
    Vec3Data const feet{eye.x, eye.y - core::camera::kPlayerEyeHeight, eye.z};
    float distSq = std::numeric_limits<float>::infinity();
    bool const hasActualPos = std::isfinite(actualPos.x) && std::isfinite(actualPos.y) && std::isfinite(actualPos.z);
    bool const hasFeet      = std::isfinite(feet.x) && std::isfinite(feet.y) && std::isfinite(feet.z);
    if (hasActualPos) {
        float const dx = eye.x - actualPos.x;
        float const dy = eye.y - actualPos.y;
        float const dz = eye.z - actualPos.z;
        distSq         = dx * dx + dy * dy + dz * dz;
    }
    bool shouldSkipTeleport = false;
    bool mutated            = false;
    if (hasActualPos && hasFeet && distSq < 1e-4f) {
        auto const riding  = observerRidingState(player);
        shouldSkipTeleport = riding.has_value() && !*riding;
    }
    if (teleport) {
        if (!shouldSkipTeleport) {
            using TeleportFn = void (*)(void*, Vec3Data const*, bool, int32_t, int32_t, bool);
            reinterpret_cast<TeleportFn>(teleport)(player, &feet, true, 0, 1, false);
            mutated = true;
        }
    } else if (isCodePtrInImage(a.actorSetPosVa, a)) {
        using ActorSetPosFn = void (*)(void*, Vec3Data const*, bool);
        reinterpret_cast<ActorSetPosFn>(mc::stripTag(a.actorSetPosVa))(player, &eye, true);
        mutated = true;
    } else if (isCodePtrInImage(a.actorSetPosImplVa, a)) {
        void* const ctx = static_cast<uint8_t*>(player) + sizeof(void*);
        if (isSanePtr(ctx)) {
            using ActorSetPosFn = void (*)(void*, Vec3Data const*, bool);
            reinterpret_cast<ActorSetPosFn>(mc::stripTag(a.actorSetPosImplVa))(ctx, &eye, true);
            mutated = true;
        }
    }
    if (isCodePtrInImage(a.lpApplyTurnDeltaVa, a)) {
        bool simPaused = false;
        if (a.ciMinecraftOff >= 0 && isCodePtrInImage(a.mcGetSimPausedVa, a)) {
            auto* const simulation = readField<void*>(ci, a.ciMinecraftOff);
            if (isSanePtr(simulation))
                simPaused = reinterpret_cast<McBoolFn>(mc::stripTag(a.mcGetSimPausedVa))(simulation);
        }
        if (!simPaused) {
            if (std::isfinite(curRot.yaw) && std::isfinite(curRot.pitch) && std::isfinite(yaw)
                && std::isfinite(pitch)) {
                float const dYaw   = core::camera::wrapDegrees180(yaw - curRot.yaw);
                float const dPitch = pitch - curRot.pitch;
                if (std::fabs(dYaw) > 0.01f || std::fabs(dPitch) > 0.01f) {
                    Vec2Data const delta{-dPitch, dYaw};
                    reinterpret_cast<LpApplyTurnDeltaFn>(mc::stripTag(a.lpApplyTurnDeltaVa))(player, &delta);
                    mutated = true;
                }
            }
        }
    }
    if (isCodePtrInImage(a.actorSetRotVa, a)) {
        Vec2Data const rot{pitch, yaw};
        reinterpret_cast<ActorSetRotFn>(mc::stripTag(a.actorSetRotVa))(player, &rot);
        mutated = true;
    } else if (isSanePtr(components->rotation)) {
        writeField<ActorRotationData>(components->rotation, 0, {pitch, yaw, curRot.prevPitch, curRot.prevYaw});
    }
    auto const current = mutated ? observerComponents(ci, a) : components;
    if (!current || current->player != player) return false;
    ObserverPoseFields fields;
    fields.capture(*current);
    writeObserverPose(fields, eye, pitch, yaw);
    stopObserverInterpolation(current->player, a, true, fields.movement.address);
    AndroidGameRuntime::commitObserverPark();
    AndroidGameRuntime::instance().resetTurnTrackingState();
    return true;
}
} // namespace detail

AndroidLivePose AndroidGameRuntime::readLivePose() const noexcept {
    std::lock_guard lock(mPoseMutex);
    auto pose = mLivePose;
    if (mLivePoseAwaitingNative) pose.valid = pose.hasPosition = pose.hasRotation = false;
    return pose;
}

int AndroidGameRuntime::localViewSampleRate() const noexcept {
    std::lock_guard lock(mLifecycleMutex);
    return mInitialized && mAnchors.hasCoreCameraHooks() ? core::events::kClientLocalViewSampleRate : 0;
}

bool AndroidGameRuntime::resetMovementCorrection() noexcept {
    if (!isOnGameThread() || !isInWorld() || isStopping()) return false;
    auto const components = observerComponents(mClientInstance.load(std::memory_order_acquire), mDetourAnchors);
    if (!components) return false;
    auto state     = readField<StateVectorData>(components->state, 0);
    state.posPrev  = state.pos;
    state.posDelta = {};
    writeField(components->state, 0, state);
    auto rotation      = readField<ActorRotationData>(components->rotation, 0);
    rotation.prevPitch = rotation.pitch;
    rotation.prevYaw   = rotation.yaw;
    writeField(components->rotation, 0, rotation);
    stopObserverInterpolation(components->player, mDetourAnchors);
    resetTurnTrackingState();
    return true;
}

std::optional<float> AndroidGameRuntime::clipDistanceOnGameThread(CameraRay const& ray) const {
    auto const& a = mDetourAnchors;
    if (!hasBlockRaycastHooks() || !isCodePtrInImage(a.blockSourceClipVa, a)
        || !isCodePtrInImage(a.hitResultWeakRefReleaseVa, a))
        return std::nullopt;
    void* const source = localBlockSourceOnGameThread();
    if (!isSanePtr(source)) return std::nullopt;

    float const            distance           = rayDistance(ray.anchor, ray.target);
    int const              maxDist            = static_cast<int>(std::ceil(distance)) + 1;
    constexpr int          collisionForCamera = 2;
    McLibcxxFunction const shouldCheckBlock{};
    auto const             clip    = reinterpret_cast<ClipFn>(mc::stripTag(a.blockSourceClipVa));
    auto const             castRay = [&](game::Vec3 const& from, game::Vec3 const& to) -> std::optional<game::Vec3> {
        auto const result =
            clip(source, from, to, false, collisionForCamera, maxDist, false, false, nullptr, shouldCheckBlock, false);
        // Even a miss can carry a weak control block.
        if (void* const weakCtrl = readField<void*>(result.hit, abi::HitResult::WeakControl)) {
            reinterpret_cast<DeleteVoidFn>(mc::stripTag(a.hitResultWeakRefReleaseVa))(weakCtrl);
        }
        if (readField<uint32_t>(result.hit, abi::HitResult::Type) != 0) return std::nullopt;
        return readField<game::Vec3>(result.hit, abi::HitResult::Position);
    };
    return keyframe::clipCameraBoxDistance(ray.anchor, ray.target, keyframe::CameraWallMargin, castRay);
}

void AndroidGameRuntime::processPendingCameraRay() {
    std::optional<CameraRay> ray;
    {
        std::lock_guard lock(mRayMutex);
        if (!isInWorld() || isDimensionTransitionScreenVisible()) {
            mPendingRay.reset();
            mCachedClipDistance.reset();
            return;
        }
        ray.swap(mPendingRay);
    }
    if (!ray) return;
    auto const      clipped = clipDistanceOnGameThread(*ray);
    std::lock_guard lock(mRayMutex);
    mCachedRay          = *ray;
    mCachedClipDistance = clipped;
    mCachedRayTime      = std::chrono::steady_clock::now();
}

std::optional<game::Vec3> AndroidGameRuntime::clipCameraRay(game::Vec3 anchor, game::Vec3 target) const {
    if (!hasBlockRaycastHooks()) return std::nullopt;
    float const distance = rayDistance(anchor, target);
    if (!std::isfinite(distance) || distance <= 1e-4f || distance >= static_cast<float>(std::numeric_limits<int>::max())
        || !isInWorld() || isDimensionTransitionScreenVisible())
        return target;
    CameraRay const      ray{anchor, target};
    std::optional<float> clipped;
    if (isOnGameThread()) {
        clipped = clipDistanceOnGameThread(ray);
    } else {
        // Rendering may be holding up the client. Only exchange snapshots here, never wait for a tick.
        std::lock_guard lock(mRayMutex);
        mPendingRay = ray;
        if (mCachedClipDistance && std::chrono::steady_clock::now() - mCachedRayTime <= std::chrono::milliseconds(200)
            && rayDistance(anchor, mCachedRay.anchor) <= 0.25f && rayDistance(target, mCachedRay.target) <= 0.5f) {
            clipped = mCachedClipDistance;
        }
    }
    return keyframe::clippedCameraPosition(anchor, target, distance, clipped);
}

void AndroidGameRuntime::setCameraOverride(bool active, float x, float y, float z, float yaw, float pitch, float fov) {
    if (!active) {
        clearCameraOverride(nullptr, game::ClearCameraMode::RestoreAndCancel);
        return;
    }
    auto const sanitized = core::camera::sanitizeCameraOverridePose(x, y, z, yaw, pitch, fov);
    if (!sanitized) {
        return;
    }

    {
        std::lock_guard lock(mOverrideMutex);
        mCameraOverride.active = true;
        mCameraOverride.x      = sanitized->x;
        mCameraOverride.y      = sanitized->y;
        mCameraOverride.z      = sanitized->z;
        mCameraOverride.yaw    = sanitized->yaw;
        mCameraOverride.pitch  = sanitized->pitch;
        mCameraOverride.fov    = sanitized->fov;
    }
    mCameraOverrideActive.store(true, std::memory_order_release);
}

void AndroidGameRuntime::clearCameraOverride(game::Context* context, game::ClearCameraMode mode, bool cancelObserver) {
    if (cancelObserver && mode == game::ClearCameraMode::RestoreAndCancel)
        game::cancelObserverTeleport(context ? *context : game::activeContext());
    presentationHooks.roll = 0.f;
    mCameraOverrideActive.store(false, std::memory_order_release);
    mTurnResetSeq.fetch_add(1u, std::memory_order_acq_rel);
    CameraOverrideState ov{};
    {
        std::lock_guard lock(mOverrideMutex);
        ov              = mCameraOverride;
        mCameraOverride = {};
    }
    if (!ov.active || !isOnGameThread() || isStopping() || !isInWorld()) return;
    auto* const ci = mClientInstance.load(std::memory_order_acquire);
    if (mode == game::ClearCameraMode::RestoreAndCancel) {
        if (auto const components = observerComponents(ci, mDetourAnchors, true))
            stopObserverInterpolation(components->player, mDetourAnchors);
        resetTurnTrackingState();
        return;
    }
    bool const scoped = observerRenderScoped();
    if (mode == game::ClearCameraMode::PreserveLiveUserInput) {
        // The render scope restores the saved live pose. Leave movement history intact either way.
        if (!scoped) {
            if (auto const components = observerComponents(ci, mDetourAnchors, true))
                stopObserverInterpolation(components->player, mDetourAnchors);
        }
        resetTurnTrackingState();
        return;
    }
    Vec3Data const eye{ov.x, ov.y, ov.z};
    if (!scoped && observerAlreadyParked(ci, mDetourAnchors, eye, ov.pitch, ov.yaw)) return;
    if (parkObserverPose(ci, mDetourAnchors, eye, ov.pitch, ov.yaw)) {
        markLivePosePendingNativeRefresh();
    } else if (!resetMovementCorrection()) {
        resetTurnTrackingState();
    }
}

bool AndroidGameRuntime::setCameraRenderEnabled(bool enable) {
    mCameraRenderEnabled.store(enable, std::memory_order_release);
    if (!enable) {
        std::lock_guard lock(mCameraProjectionMutex);
        mRendererCameraState.reset();
        mProjectionQueue.reset();
        return true;
    }
    return isCameraRenderInstalled();
}

bool AndroidGameRuntime::isCameraRenderInstalled() const noexcept {
    return mCameraRenderEnabled.load(std::memory_order_acquire)
        && mLrcCameraPosUpdaterHooked.load(std::memory_order_acquire)
        && mLrpGetFovHooked.load(std::memory_order_acquire);
}

void AndroidGameRuntime::setViewportDimensions(int width, int height) noexcept {
    mViewportWidth.store(width > 0 ? width : 0, std::memory_order_release);
    mViewportHeight.store(height > 0 ? height : 0, std::memory_order_release);
}

std::optional<keyframe::CameraRenderState> AndroidGameRuntime::currentRendererCameraState() const {
    std::lock_guard lock(mCameraProjectionMutex);
    return mRendererCameraState;
}

std::optional<editor::graphics::RenderCameraProjection> AndroidGameRuntime::currentRenderCameraProjection() const {
    if (!isCameraRenderInstalled()) {
        return std::nullopt;
    }
    std::lock_guard lock(mCameraProjectionMutex);
    return mProjectionQueue.current();
}

void AndroidGameRuntime::useSubmittedCameraProjection() {
    std::lock_guard lock(mCameraProjectionMutex);
    mProjectionQueue.consumeSubmitted();
}

void AndroidGameRuntime::enqueueCurrentCameraProjection() {
    std::lock_guard lock(mCameraProjectionMutex);
    if (!mCameraRenderEnabled.load(std::memory_order_acquire)) return;
    // An empty slot keeps later scenes aligned with their submissions.
    mProjectionQueue.enqueueFrame();
}

void AndroidGameRuntime::setThirdPerson(bool thirdPerson) {
    int const perspective = thirdPerson ? 1 : 0;
    enqueueGameTask([this, perspective](void* ci) {
        if (!isSanePtr(ci)) return;
        AndroidGameAnchors const& a = mDetourAnchors;

        void* options = nullptr;
        if (a.ciOptionsOff >= 0) {
            options = readField<void*>(ci, a.ciOptionsOff);
        }
        if (!isSanePtr(options)) return;

        uintptr_t targetFn = 0;
        if (a.optionsSetPlayerViewPerspectiveSlot >= 0) {
            uintptr_t const vt = readField<uintptr_t>(options, 0);
            if (isSaneAddr(vt)) {
                uintptr_t const slotFn = readField<uintptr_t>(
                    reinterpret_cast<void const*>(mc::stripTag(vt)),
                    a.optionsSetPlayerViewPerspectiveSlot * 8
                );
                if (isCodePtrInImage(slotFn, a)) {
                    targetFn = slotFn;
                }
            }
        }
        if (targetFn == 0 && isCodePtrInImage(a.optionsSetPlayerViewPerspectiveVa, a)) {
            targetFn = a.optionsSetPlayerViewPerspectiveVa;
        }
        if (targetFn != 0) {
            reinterpret_cast<OptionsSetViewPerspFn>(mc::stripTag(targetFn))(options, perspective);
        }
    });
}

void AndroidGameRuntime::resetTurnTrackingState() noexcept {
    mTurnTickWatchActive        = false;
    mTurnTrackValid             = false;
    mTurnFramesWithoutLevelTick = 0;
}

void AndroidGameRuntime::onLrcCameraPosUpdater(void* lrc, void* camState) {
    DetourDepthGuard          depthGuard(mActiveDetours);
    auto                      orig    = reinterpret_cast<LrcCameraPosUpdaterFn>(loadOrigPtr(mOrigLrcCameraPosUpdater));
    AndroidGameAnchors const& anchors = mDetourAnchors;

    if (mStopping.load(std::memory_order_acquire)) {
        if (orig) orig(lrc, camState);
        return;
    }

    auto const ctx = keyframe::currentCameraTimelineRenderContext();
    bool const sampled = ctx && ctx->sample && core::camera::isFiniteCameraState(ctx->sample->state);
    CameraOverrideState ov{};
    if (sampled) {
        auto const& pose = ctx->sample->state;
        ov = {true, pose.x, pose.y, pose.z, pose.yaw, pose.pitch, pose.fov};
    } else if (mCameraOverrideActive.load(std::memory_order_acquire)) {
        std::lock_guard lock(mOverrideMutex);
        ov = mCameraOverride;
    }
    Vec3Data const eye{ov.x, ov.y, ov.z};
    // A standalone camera update needs its own restore scope. Within a frame reuse the original snapshot.
    std::optional<ScopedObserverRenderPose> standalone;
    if (ov.active && observerPinned) {
        if (gActiveRenderPoseScope && !gActiveRenderPoseScope->committed())
            writeObserverPose(renderFields, eye, ov.pitch, ov.yaw);
    } else if (ov.active) {
        keyframe::CameraRenderState const pose{
            ov.x,
            ov.y,
            ov.z,
            ov.yaw,
            ov.pitch,
            presentationHooks.roll.load(std::memory_order_acquire),
            ov.fov,
        };
        standalone.emplace(*this, mClientInstance.load(std::memory_order_acquire), pose);
    }
    if (orig) orig(lrc, camState);
    if (isStopping()) return;
    if (ov.active && isSanePtr(lrc)) {
        if (anchors.lrcCameraPosOff >= 0) writeField(lrc, anchors.lrcCameraPosOff, eye);
        if (anchors.lrcCameraTargetPosOff >= 0) writeField(lrc, anchors.lrcCameraTargetPosOff, eye);
    }

    if (!mCameraRenderEnabled.load(std::memory_order_acquire)) {
        return;
    }

    auto const  livePose    = readLivePose();
    float       capYaw = 0.0f, capPitch = 0.0f, capRoll = 0.0f, capX = 0.0f, capY = 0.0f, capZ = 0.0f;
    bool        capHasPos = false;
    bool const  hasCaptured =
        !sampled && !ov.active
        && detail::readFreshCapturedSetupCamera(worldSessionId(), capYaw, capPitch, capRoll, capX, capY, capZ, capHasPos);
    if (!ov.active && !(livePose.valid && livePose.hasRotation) && !(hasCaptured && capHasPos)) return;
    float const lastFov     = mLastEffectiveFov.load(std::memory_order_acquire);
    float const fallbackFov = core::camera::sanitizeCameraFov(
        lastFov,
        core::camera::sanitizeCameraFov(livePose.fov, core::camera::kDefaultCameraFov)
    );

    keyframe::CameraRenderState state{
        livePose.x,
        livePose.y,
        livePose.z,
        livePose.yaw,
        livePose.pitch,
        0.0f,
        fallbackFov,
    };

    std::optional<core::replay::ReplaySampleTime> sampleTime;
    std::optional<keyframe::CameraRenderState>    sampledState;

    if (sampled) {
        state        = ctx->sample->state;
        state.fov    = core::camera::clampRuntimeCameraFov(state.fov).value_or(state.fov);
        sampleTime   = ctx->time;
        sampledState = ctx->sample->state;
    } else if (ov.active) {
        state.x     = ov.x;
        state.y     = ov.y;
        state.z     = ov.z;
        state.yaw   = ov.yaw;
        state.pitch = ov.pitch;
        state.roll  = presentationHooks.roll.load();
        state.fov   = core::camera::clampRuntimeCameraFov(ov.fov).value_or(fallbackFov);
    } else {
        bool appliedLrcPos = false;
        if (isSanePtr(lrc) && anchors.lrcCameraPosOff >= 0) {
            Vec3Data const eye = readField<Vec3Data>(lrc, anchors.lrcCameraPosOff);
            if (std::isfinite(eye.x) && std::isfinite(eye.y) && std::isfinite(eye.z)) {
                state.x       = eye.x;
                state.y       = eye.y;
                state.z       = eye.z;
                appliedLrcPos = true;
            }
        }
        // Prefer real rendered camera orientation captured in setupCameraDetour so sleeping/bed
        // camera rotation is never clobbered by entity ActorRotationData.
        if (hasCaptured) {
            state.yaw   = capYaw;
            state.pitch = capPitch;
            state.roll  = capRoll;
            if (!appliedLrcPos && capHasPos) {
                state.x = capX;
                state.y = capY;
                state.z = capZ;
            }
        }
    }

    if (core::camera::isFiniteCameraState(state)) {
        int const w = mViewportWidth.load(std::memory_order_acquire);
        int const h = mViewportHeight.load(std::memory_order_acquire);

        std::optional<core::camera::ViewProjection> vp;
        if (w > 0 && h > 0) {
            vp = core::camera::synthesizeViewProjection(state, static_cast<float>(w) / static_cast<float>(h));
        }

        std::lock_guard lock(mCameraProjectionMutex);
        mRendererCameraState = state;
        if (vp) {
            mProjectionQueue.publish(
                editor::graphics::RenderCameraProjection{
                    vp->viewProjection,
                    vp->nearClipW,
                    sampleTime,
                    sampledState,
                }
            );
        }
    }
}

float AndroidGameRuntime::onLrpGetFov(void* lrp, float alpha, bool applyEffects) {
    DetourDepthGuard depthGuard(mActiveDetours);

    auto        orig   = reinterpret_cast<LrpGetFovFn>(loadOrigPtr(mOrigLrpGetFov));
    float const native = orig ? orig(lrp, alpha, applyEffects) : core::camera::kDefaultCameraFov;
    if (!applyEffects) {
        return native;
    }

    float const effective = HookOwner::selectFov(*this, native);
    if (core::camera::isValidCameraFov(effective)) {
        mLastEffectiveFov.store(effective, std::memory_order_release);
    }
    return effective;
}

} // namespace playback::platform::android
