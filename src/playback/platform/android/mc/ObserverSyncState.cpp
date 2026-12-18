#include "playback/platform/android/mc/ObserverSyncState.h"

#include <cmath>
#include <limits>

namespace playback::platform::android::mc {
namespace {

bool finitePosition(core::model::Vec3 const& p) noexcept {
    return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z);
}

bool validPose(game::CameraPose const& pose) noexcept {
    return pose.valid && finitePosition(pose.position) && std::isfinite(pose.yaw) && std::isfinite(pose.pitch)
        && std::isfinite(pose.roll) && std::isfinite(pose.fov) && pose.fov > 1.0f && pose.fov < 179.0f;
}

bool within(core::model::Vec3 a, core::model::Vec3 b, float tolerance) noexcept {
    return std::hypot(double(a.x) - b.x, double(a.y) - b.y, double(a.z) - b.z) <= tolerance;
}

bool toChunk(float coordinate, int32_t& out) noexcept {
    double const chunk = std::floor(double(coordinate) / 16.0);
    if (chunk < (std::numeric_limits<int32_t>::min)() || chunk > (std::numeric_limits<int32_t>::max)()) return false;
    out = static_cast<int32_t>(chunk);
    return true;
}

} // namespace

std::optional<ObserverSyncPlan>
ObserverSyncTracker::planSync(game::CameraPose const& pose, uint64_t sessionId, int32_t dimensionId) noexcept {
    if (!validPose(pose) || !sessionId || dimensionId < 0 || (mLatest && sessionId < mLatest->sessionId))
        return std::nullopt;

    ObserverSyncPlan plan{};
    plan.sessionId    = sessionId;
    plan.dimensionId  = dimensionId;
    plan.feet         = pose.position;
    plan.feet.y      -= 1.62f;
    if (!toChunk(plan.feet.x, plan.chunkX) || !toChunk(plan.feet.z, plan.chunkZ)) return std::nullopt;
    if (mLatest && mLatest->sessionId == sessionId && mLatest->dimensionId == dimensionId
        && mLatest->chunkX == plan.chunkX && mLatest->chunkZ == plan.chunkZ && within(mLatest->feet, plan.feet, 0.01f))
        return std::nullopt;

    plan.generation = ++mGeneration;
    mLatest         = plan;
    return plan;
}

bool ObserverSyncTracker::markCorrectionApplied(uint64_t generation) noexcept {
    if (!isCurrent(generation)) return false;
    mLatest->correctionResetRequired = false;
    return true;
}

bool ObserverSyncTracker::verifyNoSnapback(core::model::Vec3 nextTickFeet, float tolerance) const noexcept {
    return mLatest && !mLatest->correctionResetRequired && std::isfinite(tolerance) && tolerance >= 0.0f
        && finitePosition(nextTickFeet) && within(mLatest->feet, nextTickFeet, tolerance);
}

void ObserverSyncTracker::invalidate() noexcept {
    mLatest.reset(); // Never reuse a generation when rearming after world exit.
}

std::optional<game::RecordingCameraSample> RecordingCameraSampler::sample(
    std::optional<core::model::Vec3> rawEye,
    std::optional<float>             rawFov,
    game::CameraPose const&          livePose,
    game::CameraPose const*          pinnedPose
) noexcept {
    if (!rawEye || !finitePosition(*rawEye) || !rawFov || !std::isfinite(*rawFov) || *rawFov <= 1.0f
        || *rawFov >= 179.0f || !validPose(livePose) || (pinnedPose && !validPose(*pinnedPose)))
        return std::nullopt;
    // A frame from before a teleport can still be in the renderer cache. Compare to the live player, not the pin.
    if (!within(*rawEye, livePose.position, 16.0f)) return std::nullopt;
    auto const&                       base = pinnedPose ? pinnedPose->position : livePose.position;
    game::RecordingCameraSample const next{rawEye->x - base.x, rawEye->y - base.y, rawEye->z - base.z, *rawFov};
    if (!finitePosition({next.offsetX, next.offsetY, next.offsetZ})) return std::nullopt;
    constexpr float epsilon = 1e-4f;
    if (mLast && std::abs(next.offsetX - mLast->offsetX) <= epsilon
        && std::abs(next.offsetY - mLast->offsetY) <= epsilon && std::abs(next.offsetZ - mLast->offsetZ) <= epsilon
        && std::abs(next.fov - mLast->fov) <= epsilon)
        return std::nullopt;
    mLast = next;
    return next;
}

} // namespace playback::platform::android::mc
