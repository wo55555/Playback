#include "playback/core/replay/ObserverSync.h"

#include <cmath>
#include <limits>
#include <utility>

namespace playback::core::replay {
namespace {
bool finitePosition(model::Vec3 p) noexcept {
    return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z);
}

bool validFov(float fov) noexcept { return std::isfinite(fov) && fov > 1.0f && fov < 179.0f; }

bool validPose(ObserverPose const& pose) noexcept {
    return pose.valid && finitePosition(pose.position) && std::isfinite(pose.yaw) && std::isfinite(pose.pitch)
        && std::isfinite(pose.roll) && validFov(pose.fov);
}

double distance(model::Vec3 a, model::Vec3 b) noexcept {
    return std::hypot(double(a.x) - b.x, double(a.y) - b.y, double(a.z) - b.z);
}

bool toChunk(float coordinate, int32_t& out) noexcept {
    double const chunk = std::floor(double(coordinate) / 16.0);
    if (chunk < (std::numeric_limits<int32_t>::min)() || chunk > (std::numeric_limits<int32_t>::max)()) return false;
    out = static_cast<int32_t>(chunk);
    return true;
}
} // namespace

void ServerSubTickAllowance::allowAtLeast(uint32_t ticks) noexcept {
    auto current = load();
    while (current < ticks && !mTicks.compare_exchange_weak(current, ticks, std::memory_order_acq_rel)) {}
}

bool ServerSubTickAllowance::tryConsume() noexcept {
    auto current = load();
    while (current) {
        if (mTicks.compare_exchange_weak(current, current - 1, std::memory_order_acq_rel)) return true;
    }
    return false;
}

void ServerSubTickAllowance::reset() noexcept { mTicks.store(0, std::memory_order_release); }

uint32_t ServerSubTickAllowance::load() const noexcept { return mTicks.load(std::memory_order_acquire); }

bool ServerObserverColumn::needsSync(
    std::optional<ServerObserverColumn> succeeded, bool sameGuard, bool explicitForce, bool retry
) const noexcept {
    return explicitForce || retry || !sameGuard || succeeded != *this;
}

ObserverSync::ObserverSync(ObserverSyncConfig config) noexcept {
    if (std::isfinite(config.movementThreshold) && config.movementThreshold >= 0)
        mConfig.movementThreshold = config.movementThreshold;
    if (std::isfinite(config.teleportDistance) && config.teleportDistance > 0)
        mConfig.teleportDistance = config.teleportDistance;
    if (std::isfinite(config.snapbackTolerance) && config.snapbackTolerance >= 0)
        mConfig.snapbackTolerance = config.snapbackTolerance;
}

std::optional<ObserverSyncPlan>
ObserverSync::planSync(ObserverPose const& pose, uint64_t sessionId, int32_t dimensionId, bool force) {
    if (!validPose(pose) || !sessionId || dimensionId < 0) return std::nullopt;
    ObserverSyncPlan plan{};
    plan.sessionId   = sessionId;
    plan.dimensionId = dimensionId;
    plan.feet        = pose.position;
    plan.feet.y     -= 1.62f;
    plan.pitch       = pose.pitch;
    plan.yaw         = pose.yaw;
    if (!toChunk(plan.feet.x, plan.chunkX) || !toChunk(plan.feet.z, plan.chunkZ)) return std::nullopt;

    std::scoped_lock lock(mMutex);
    if (mLatest && sessionId < mLatest->sessionId) return std::nullopt;
    plan.forced = force || mRetry || !mLatest || mLatest->sessionId != sessionId || mLatest->dimensionId != dimensionId
               || (mLatest->correctionResetRequired && mPending.expired());
    if (!plan.forced) {
        double const moved      = distance(mLatest->feet, plan.feet);
        double const yawDelta   = std::remainder(double(plan.yaw) - mLatest->yaw, 360.0);
        double const pitchDelta = double(plan.pitch) - mLatest->pitch;
        constexpr double rotationThreshold = 0.25;
        plan.forced = moved >= mConfig.teleportDistance;
        if (!plan.forced && mLatest->chunkX == plan.chunkX && mLatest->chunkZ == plan.chunkZ
            && moved <= mConfig.movementThreshold && std::abs(yawDelta) <= rotationThreshold
            && std::abs(pitchDelta) <= rotationThreshold) return std::nullopt;
    }
    auto pending = std::make_shared<ObserverSyncPlan::Pending>();
    plan.generation = ++mGeneration;
    mLatest = plan; // The tracker must never keep discarded executor work alive.
    mPending = pending;
    plan.pending = std::move(pending);
    mRetry = false;
    return plan;
}

bool ObserverSync::isCurrent(uint64_t generation) const noexcept {
    std::scoped_lock lock(mMutex);
    return mLatest && mLatest->generation == generation && !mRetry
        && (!mLatest->correctionResetRequired || !mPending.expired());
}

bool ObserverSync::hasPending() const noexcept {
    std::scoped_lock lock(mMutex);
    return !mPending.expired();
}

bool ObserverSync::complete(uint64_t generation, bool success) noexcept {
    std::scoped_lock lock(mMutex);
    if (!mLatest || generation != mLatest->generation || mPending.expired()) return false;
    mPending.reset();
    mRetry = !success;
    mLatest->correctionResetRequired = !success;
    return true;
}

bool ObserverSync::verifyNoSnapback(model::Vec3 nextTickFeet, std::optional<float> tolerance) noexcept {
    std::scoped_lock lock(mMutex);
    float const limit = tolerance.value_or(mConfig.snapbackTolerance);
    if (!mLatest || mLatest->correctionResetRequired || !std::isfinite(limit) || limit < 0) return false;
    mRetry = !finitePosition(nextTickFeet) || distance(mLatest->feet, nextTickFeet) > limit;
    if (mRetry) mLatest->correctionResetRequired = true;
    return !mRetry;
}

void ObserverSync::invalidate() noexcept {
    std::scoped_lock lock(mMutex);
    mLatest.reset();
    mPending.reset();
    mRetry = false;
    // Keep the generation monotonic across world changes.
}

std::optional<CameraOffsetSample> RecordingCameraSampler::sample(
    std::optional<model::Vec3> rawEye,
    std::optional<float>       rawFov,
    ObserverPose const&        livePose,
    ObserverPose const*        pinnedPose
) noexcept {
    if (!rawEye || !finitePosition(*rawEye) || !rawFov || !validFov(*rawFov) || !validPose(livePose)
        || (pinnedPose && !validPose(*pinnedPose))) return std::nullopt;
    // Reject stale renderer frames against the live eye before subtracting any pin.
    if (distance(*rawEye, livePose.position) > 16.0) return std::nullopt;
    auto const& base = pinnedPose ? pinnedPose->position : livePose.position;
    CameraOffsetSample const next{{rawEye->x - base.x, rawEye->y - base.y, rawEye->z - base.z}, *rawFov};
    if (!finitePosition({next.offset.x, next.offset.y, next.offset.z})) return std::nullopt;
    constexpr float epsilon = 1e-4f;
    if (mLast && std::abs(next.offset.x - mLast->offset.x) <= epsilon
        && std::abs(next.offset.y - mLast->offset.y) <= epsilon && std::abs(next.offset.z - mLast->offset.z) <= epsilon
        && std::abs(next.fov - mLast->fov) <= epsilon)
        return std::nullopt;
    mLast = next;
    return next;
}

} // namespace playback::core::replay
