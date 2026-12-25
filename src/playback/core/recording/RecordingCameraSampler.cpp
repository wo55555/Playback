#include "playback/core/recording/RecordingCameraSampler.h"

#include <cmath>


namespace playback::core::recording {
namespace {

bool finitePosition(core::model::Vec3 const& p) noexcept {
    return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z);
}

bool validPose(CameraPose const& pose) noexcept {
    return pose.valid && finitePosition(pose.position) && std::isfinite(pose.yaw) && std::isfinite(pose.pitch)
        && std::isfinite(pose.roll) && std::isfinite(pose.fov) && pose.fov > 1.0f && pose.fov < 179.0f;
}

bool within(core::model::Vec3 a, core::model::Vec3 b, float tolerance) noexcept {
    return std::hypot(double(a.x) - b.x, double(a.y) - b.y, double(a.z) - b.z) <= tolerance;
}

} // namespace
std::optional<RecordingCameraSample> RecordingCameraSampler::sample(
    std::optional<core::model::Vec3> rawEye,
    std::optional<float>             rawFov,
    CameraPose const&                livePose,
    CameraPose const*                pinnedPose,
    CameraPose const*                sleepingView,
    bool                             foreignCamera
) noexcept {
    if (!rawEye || !finitePosition(*rawEye) || !rawFov || !std::isfinite(*rawFov) || *rawFov <= 1.0f
        || *rawFov >= 179.0f || !validPose(livePose))
        return std::nullopt;
    // A frame from before a teleport can still be in the renderer cache. Compare to the live player, not the pin.
    if (!within(*rawEye, livePose.position, 16.0f)) return std::nullopt;
    auto const&           base = pinnedPose && validPose(*pinnedPose) ? pinnedPose->position : livePose.position;
    RecordingCameraSample next{rawEye->x - base.x, rawEye->y - base.y, rawEye->z - base.z, *rawFov};
    if (!foreignCamera && sleepingView && validPose(*sleepingView)) {
        // The sleep view is absolute. Never blend a third-person displacement into it.
        next.offsetX = next.offsetY = next.offsetZ = 0.0f;
        next.fov       = sleepingView->fov;
        next.hasView   = true;
        next.viewX     = sleepingView->position.x;
        next.viewY     = sleepingView->position.y;
        next.viewZ     = sleepingView->position.z;
        next.viewYaw   = sleepingView->yaw;
        next.viewPitch = sleepingView->pitch;
    }
    if (!finitePosition({next.offsetX, next.offsetY, next.offsetZ})) return std::nullopt;
    constexpr float epsilon = 1e-4f;
    if (mLast && std::abs(next.offsetX - mLast->offsetX) <= epsilon
        && std::abs(next.offsetY - mLast->offsetY) <= epsilon && std::abs(next.offsetZ - mLast->offsetZ) <= epsilon
        && std::abs(next.fov - mLast->fov) <= epsilon && next.hasView == mLast->hasView
        && std::abs(next.viewX - mLast->viewX) <= epsilon && std::abs(next.viewY - mLast->viewY) <= epsilon
        && std::abs(next.viewZ - mLast->viewZ) <= epsilon && std::abs(next.viewYaw - mLast->viewYaw) <= epsilon
        && std::abs(next.viewPitch - mLast->viewPitch) <= epsilon)
        return std::nullopt;
    mLast = next;
    return next;
}

} // namespace playback::core::recording
