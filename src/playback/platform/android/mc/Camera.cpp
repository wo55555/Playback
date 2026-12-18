#include "playback/platform/android/runtime/AndroidGameRuntime.h"

#include "playback/platform/android/mc/AddressNorm.h"
#include "playback/platform/android/mc/RuntimeInternal.h"

#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/replay/ReplaySampleTime.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/keyframe/ThirdPersonPullBack.h"
#include "playback/utils/Log.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>

namespace playback::platform::android {

using namespace detail;

void detail::setupCameraDetour(void* lrp, void* camera, float alpha) {
    auto original = reinterpret_cast<decltype(&setupCameraDetour)>(loadOrigPtr(presentationHooks.setupOriginal));
    if (!original) return;
    original(lrp, camera, alpha);
    auto&       rt      = AndroidGameRuntime::instance();
    float const degrees = presentationHooks.roll.load();
    if (!degrees || !isSanePtr(camera) || rt.isStopping() || !rt.isInWorld() || !rt.isCameraRenderInstalled()) return;
    auto const& a      = rt.anchors();
    auto        top    = reinterpret_cast<void* (*)(void*)>(mc::stripTag(a.matrixStackGetTopVa));
    auto*       matrix = static_cast<float*>(top(camera));
    if (!isSanePtr(matrix)) return;
    float const angle = -degrees * core::camera::kRadiansPerDegree;
    float const c = std::cos(angle), s = std::sin(angle);
    // Left multiply each column, including translation, by the view-space rotation.
    for (int i = 0; i < 16; i += 4) {
        float const x = matrix[i], y = matrix[i + 1];
        matrix[i]     = c * x - s * y;
        matrix[i + 1] = s * x + c * y;
    }
    reinterpret_cast<void (*)(void*)>(mc::stripTag(a.cameraUpdateVa))(camera);
}

namespace {

struct ObserverComponents {
    void* player;
    void* state;
    void* rotation;
};

std::optional<ObserverComponents> observerComponents(void* ci, AndroidGameAnchors const& a) noexcept {
    if (!isSanePtr(ci) || !isCodePtrInImage(a.ciGetLocalPlayerVa, a) || a.actorStateVectorOff < 0
        || a.actorRotationOff < 0)
        return std::nullopt;
    auto* player = reinterpret_cast<CiGetLocalPlayerFn>(mc::stripTag(a.ciGetLocalPlayerVa))(ci);
    if (!isSanePtr(player)) return std::nullopt;
    auto* state    = readField<void*>(player, a.actorStateVectorOff);
    auto* rotation = readField<void*>(player, a.actorRotationOff);
    if (!isSanePtr(state) || !isSanePtr(rotation)) return std::nullopt;
    return ObserverComponents{player, state, rotation};
}

void stopObserverInterpolation(void* player, AndroidGameAnchors const& a) noexcept {
    constexpr uint32_t componentId  = 0x02BC1330u;
    constexpr int32_t  activeOffset = 36;
    uint8_t            bytes[40]{};
    uintptr_t          component{};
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
    if (probe.stage != ProbeStage::ok || !isSaneAddr(component)) return;
    auto* interpolator = reinterpret_cast<void*>(component);
    if (isCodePtrInImage(a.movementInterpolatorStopVa, a)) {
        reinterpret_cast<MovementInterpolatorStopFn>(mc::stripTag(a.movementInterpolatorStopVa))(interpolator);
    } else if (bytes[activeOffset] == 1) {
        writeField<uint8_t>(interpolator, activeOffset, 0);
    }
}

} // namespace

AndroidLivePose AndroidGameRuntime::readLivePose() const noexcept {
    std::lock_guard lock(mPoseMutex);
    return mLivePose;
}

int AndroidGameRuntime::localViewSampleRate() const noexcept {
    std::lock_guard lock(mLifecycleMutex);
    return mInitialized && mAnchors.hasCoreCameraHooks() ? 60 : 0;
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
        if (void* const weakCtrl = readField<void*>(result.hit, 0x40)) {
            reinterpret_cast<DeleteVoidFn>(mc::stripTag(a.hitResultWeakRefReleaseVa))(weakCtrl);
        }
        if (readField<uint32_t>(result.hit, 0x18) != 0) return std::nullopt;
        return readField<game::Vec3>(result.hit, 0x2c);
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
        clearCameraOverride();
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
    mCamDiagApplyCalls.store(0, std::memory_order_relaxed);
    mCamDiagLrcCalls.store(0, std::memory_order_relaxed);
    uint32_t const n = mCamDiagSetCalls.fetch_add(1u, std::memory_order_relaxed) + 1u;
    if (n <= 3u || (n % 30u) == 0u) {
        playback::log::info(
            game::activeContext(),
            "[CamDiag] set active=1 x={:.2f} y={:.2f} z={:.2f} yaw={:.2f} pitch={:.2f} n={}",
            sanitized->x,
            sanitized->y,
            sanitized->z,
            sanitized->yaw,
            sanitized->pitch,
            n
        );
    }
}

void AndroidGameRuntime::clearCameraOverride() {
    presentationHooks.roll = 0.f;
    mCameraOverrideActive.store(false, std::memory_order_release);
    mTurnResetSeq.fetch_add(1u, std::memory_order_acq_rel);
    std::lock_guard lock(mOverrideMutex);
    mCameraOverride.active = false;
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

void AndroidGameRuntime::applyCameraOverrideOnGameThread(
    void*                     ci,
    AndroidGameAnchors const& anchors,
    bool                      beforeUpdate
) noexcept {
    if (mStopping.load(std::memory_order_acquire) || !isSanePtr(ci)) {
        resetTurnTrackingState();
        return;
    }

    if (!mCameraOverrideActive.load(std::memory_order_acquire)) {
        resetTurnTrackingState();
        return;
    }

    CameraOverrideState ov{};
    {
        std::lock_guard lock(mOverrideMutex);
        ov = mCameraOverride;
    }
    uint64_t const curResetSeq = mTurnResetSeq.load(std::memory_order_acquire);
    if (!ov.active) {
        resetTurnTrackingState();
        return;
    }

    bool inGame = false;
    if (isCodePtrInImage(anchors.ciIsInGameVa, anchors)) {
        inGame = reinterpret_cast<CiBoolFn>(mc::stripTag(anchors.ciIsInGameVa))(ci);
    } else if (isCodePtrInImage(anchors.ciGetLocalPlayerVa, anchors)) {
        inGame = isSanePtr(reinterpret_cast<CiGetLocalPlayerFn>(mc::stripTag(anchors.ciGetLocalPlayerVa))(ci));
    }
    if (!inGame) {
        resetTurnTrackingState();
        return;
    }

    void* lp = nullptr;
    if (isCodePtrInImage(anchors.ciGetLocalPlayerVa, anchors)) {
        lp = reinterpret_cast<CiGetLocalPlayerFn>(mc::stripTag(anchors.ciGetLocalPlayerVa))(ci);
    }
    if (!isSanePtr(lp)) {
        resetTurnTrackingState();
        return;
    }

    void* svc     = (anchors.actorStateVectorOff >= 0) ? readField<void*>(lp, anchors.actorStateVectorOff) : nullptr;
    void* rotComp = (anchors.actorRotationOff >= 0) ? readField<void*>(lp, anchors.actorRotationOff) : nullptr;

    if (isSanePtr(svc)) {
        StateVectorData sv{};
        sv.pos      = Vec3Data{ov.x, ov.y, ov.z};
        sv.posPrev  = sv.pos;
        sv.posDelta = Vec3Data{0.0f, 0.0f, 0.0f};
        writeField<StateVectorData>(svc, 0, sv);
    }

    if (!isSanePtr(rotComp)) {
        return;
    }

    uint64_t const curLevelTick = mLevelTicks.load(std::memory_order_acquire);
    if (beforeUpdate) {
        if (!mTurnTickWatchActive) {
            mTurnTickWatchActive        = true;
            mTurnLastSeenLevelTick      = curLevelTick;
            mTurnFramesWithoutLevelTick = 0;
        } else if (curLevelTick == mTurnLastSeenLevelTick) {
            ++mTurnFramesWithoutLevelTick;
        } else {
            mTurnLastSeenLevelTick      = curLevelTick;
            mTurnFramesWithoutLevelTick = 0;
        }
    }

    bool simPaused = (mTurnFramesWithoutLevelTick >= 6u);
    if (!simPaused && anchors.ciMinecraftOff >= 0 && isCodePtrInImage(anchors.mcGetSimPausedVa, anchors)) {
        void* mc = readField<void*>(ci, anchors.ciMinecraftOff);
        if (isSanePtr(mc)) {
            simPaused = reinterpret_cast<McBoolFn>(mc::stripTag(anchors.mcGetSimPausedVa))(mc);
        }
    }

    bool const hasApplyTurnDelta = isCodePtrInImage(anchors.lpApplyTurnDeltaVa, anchors);
    if (!hasApplyTurnDelta || simPaused) {
        ActorRotationData rot{};
        rot.pitch     = ov.pitch;
        rot.yaw       = ov.yaw;
        rot.prevPitch = ov.pitch;
        rot.prevYaw   = ov.yaw;
        writeField<ActorRotationData>(rotComp, 0, rot);
        mTurnTrackValid = false;
    } else if (!beforeUpdate) {
        ActorRotationData rot{};
        rot.pitch     = ov.pitch;
        rot.yaw       = ov.yaw;
        rot.prevPitch = ov.pitch;
        rot.prevYaw   = ov.yaw;
        writeField<ActorRotationData>(rotComp, 0, rot);
    } else {
        bool const resetOccurred = !mTurnTrackValid || (curResetSeq != mTurnTrackLastResetSeq);
        if (resetOccurred) {
            ActorRotationData const curRot = readField<ActorRotationData>(rotComp, 0);
            float const             dYaw   = core::camera::wrapDegrees180(ov.yaw - curRot.yaw);
            float const             dPitch = ov.pitch - curRot.pitch;
            if (std::fabs(dYaw) > 0.01f || std::fabs(dPitch) > 0.01f) {
                Vec2Data const delta{-dPitch, dYaw};
                reinterpret_cast<LpApplyTurnDeltaFn>(mc::stripTag(anchors.lpApplyTurnDeltaVa))(lp, &delta);
            }
            mTurnTrackValid        = true;
            mTurnTrackLastResetSeq = curResetSeq;
            mTurnTrackTargetYaw    = ov.yaw;
            mTurnTrackTargetPitch  = ov.pitch;
        } else {
            float const dYaw   = core::camera::wrapDegrees180(ov.yaw - mTurnTrackTargetYaw);
            float const dPitch = ov.pitch - mTurnTrackTargetPitch;
            if (std::fabs(dYaw) > 0.01f || std::fabs(dPitch) > 0.01f) {
                Vec2Data const delta{-dPitch, dYaw};
                reinterpret_cast<LpApplyTurnDeltaFn>(mc::stripTag(anchors.lpApplyTurnDeltaVa))(lp, &delta);
                mTurnTrackTargetYaw   = ov.yaw;
                mTurnTrackTargetPitch = ov.pitch;
            }
        }
    }

    uint32_t const n = mCamDiagApplyCalls.fetch_add(1u, std::memory_order_relaxed) + 1u;
    if (n <= 3u || (n % 30u) == 0u) {
        Vec3Data const          pos = isSanePtr(svc) ? readField<Vec3Data>(svc, 0) : Vec3Data{};
        ActorRotationData const rot = readField<ActorRotationData>(rotComp, 0);
        playback::log::info(
            game::activeContext(),
            "[CamDiag] apply readback x={:.2f} y={:.2f} z={:.2f} yaw={:.2f} pitch={:.2f} "
            "wantYaw={:.2f} wantPitch={:.2f} paused={} turnDelta={} n={}",
            pos.x,
            pos.y,
            pos.z,
            rot.yaw,
            rot.pitch,
            ov.yaw,
            ov.pitch,
            simPaused ? 1 : 0,
            hasApplyTurnDelta ? 1 : 0,
            n
        );
    }
}

void AndroidGameRuntime::onLrcCameraPosUpdater(void* lrc, void* camState) {
    DetourDepthGuard          depthGuard(mActiveDetours);
    auto                      orig    = reinterpret_cast<LrcCameraPosUpdaterFn>(loadOrigPtr(mOrigLrcCameraPosUpdater));
    AndroidGameAnchors const& anchors = mDetourAnchors;

    if (orig) {
        orig(lrc, camState);
    }

    if (mStopping.load(std::memory_order_acquire)) {
        return;
    }

    bool                hasOverride = false;
    CameraOverrideState ov{};
    if (mCameraOverrideActive.load(std::memory_order_acquire)) {
        {
            std::lock_guard lock(mOverrideMutex);
            ov = mCameraOverride;
        }
        bool const poseFinite = std::isfinite(ov.x) && std::isfinite(ov.y) && std::isfinite(ov.z);
        if (ov.active && poseFinite) {
            hasOverride = true;
            if (isSanePtr(lrc)) {
                Vec3Data const pos{ov.x, ov.y, ov.z};
                uint32_t const n      = mCamDiagLrcCalls.fetch_add(1u, std::memory_order_relaxed) + 1u;
                bool const     logNow = n <= 3u || (n % 30u) == 0u;
                Vec3Data const before = (logNow && anchors.lrcCameraPosOff >= 0)
                                          ? readField<Vec3Data>(lrc, anchors.lrcCameraPosOff)
                                          : Vec3Data{};
                if (anchors.lrcCameraPosOff >= 0) {
                    writeField<Vec3Data>(lrc, anchors.lrcCameraPosOff, pos);
                }
                if (anchors.lrcCameraTargetPosOff >= 0) {
                    writeField<Vec3Data>(lrc, anchors.lrcCameraTargetPosOff, pos);
                }
                if (logNow) {
                    playback::log::info(
                        game::activeContext(),
                        "[CamDiag] lrc before=({:.2f},{:.2f},{:.2f}) after=({:.2f},{:.2f},{:.2f}) rot=skipped n={}",
                        before.x,
                        before.y,
                        before.z,
                        pos.x,
                        pos.y,
                        pos.z,
                        n
                    );
                }
            }
        }
    }

    if (!mCameraRenderEnabled.load(std::memory_order_acquire)) {
        return;
    }

    auto const  livePose    = readLivePose();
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

    if (auto const ctx = keyframe::currentCameraTimelineRenderContext();
        ctx && ctx->sample && core::camera::isFiniteCameraState(ctx->sample->state)) {
        state        = ctx->sample->state;
        state.fov    = core::camera::clampRuntimeCameraFov(state.fov).value_or(state.fov);
        sampleTime   = ctx->time;
        sampledState = ctx->sample->state;
    } else if (hasOverride) {
        state.x     = ov.x;
        state.y     = ov.y;
        state.z     = ov.z;
        state.yaw   = ov.yaw;
        state.pitch = ov.pitch;
        state.roll  = presentationHooks.roll.load();
        state.fov   = core::camera::clampRuntimeCameraFov(ov.fov).value_or(fallbackFov);
    } else if (isSanePtr(lrc) && anchors.lrcCameraPosOff >= 0) {
        Vec3Data const eye = readField<Vec3Data>(lrc, anchors.lrcCameraPosOff);
        if (std::isfinite(eye.x) && std::isfinite(eye.y) && std::isfinite(eye.z)) {
            state.x = eye.x;
            state.y = eye.y;
            state.z = eye.z;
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
            mProjectionQueue.enqueueFrame();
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

    float effective = native;
    if (!mStopping.load(std::memory_order_acquire) && mCameraRenderEnabled.load(std::memory_order_acquire)) {
        bool overridden = false;
        if (auto const ctx = keyframe::currentCameraTimelineRenderContext();
            ctx && ctx->sample && core::camera::isFiniteCameraState(ctx->sample->state)) {
            if (auto const clampedFov = core::camera::clampRuntimeCameraFov(ctx->sample->state.fov)) {
                effective  = *clampedFov;
                overridden = true;
            }
        }
        if (!overridden && mCameraOverrideActive.load(std::memory_order_acquire)) {
            CameraOverrideState ov{};
            {
                std::lock_guard lock(mOverrideMutex);
                ov = mCameraOverride;
            }
            if (ov.active) {
                if (auto const clampedFov = core::camera::clampRuntimeCameraFov(ov.fov)) {
                    effective = *clampedFov;
                }
            }
        }
    }

    if (core::camera::isValidCameraFov(effective)) {
        mLastEffectiveFov.store(effective, std::memory_order_release);
    }
    return effective;
}

} // namespace playback::platform::android
