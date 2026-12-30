#include "playback/core/replay/ReplayCameraController.h"

#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/model/CameraKeyframeMode.h"
#include "playback/core/replay/PreviewFramePolicy.h"
#include "playback/keyframe/CameraFollowMath.h"
#include "playback/keyframe/CameraTimelineEvaluator.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/keyframe/ThirdPersonPullBack.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <utility>

namespace playback::core::replay {

namespace {

constexpr uint32_t kMaxNativeSyncFrames = 6u;
// A seek can start and finish between renders of the active preview timeline.
std::atomic<uint64_t> gPreviewSeekFinishCount{};

bool samePosition(LivePose const& a, ReplayCameraController::FreeCameraPose const& b) noexcept {
    return std::fabs(a.x - b.x) <= 0.05f && std::fabs(a.y - b.y) <= 0.05f && std::fabs(a.z - b.z) <= 0.05f;
}

template <typename Pose>
bool sameRotation(LivePose const& a, Pose const& b) noexcept {
    auto const close = [](float delta) noexcept {
        return std::isfinite(delta) && std::fabs(camera::wrapDegrees180(delta)) <= 0.5f;
    };
    return close(a.yaw - b.yaw) && close(a.pitch - b.pitch);
}

template <typename Pose>
bool posesClose(Pose const& a, keyframe::CameraRenderState const& b) noexcept {
    return sameCameraView(a, b) && std::fabs(a.fov - b.fov) <= 0.5f;
}

float anchorFov(float fov, float fallback) noexcept {
    return fov > 10.0f ? core::camera::sanitizeCameraFov(fov, fallback) : fallback;
}

keyframe::CameraRenderState clipCameraPose(
    core::model::Vec3 const&                       anchor,
    keyframe::CameraRenderState                    pose,
    ReplayCameraController::CameraRayClipFn const& clipRayFn
) noexcept {
    if (clipRayFn) {
        auto const clipped = clipRayFn(anchor, {pose.x, pose.y, pose.z});
        pose.x             = clipped.x;
        pose.y             = clipped.y;
        pose.z             = clipped.z;
    }
    return pose;
}

} // namespace

void ReplayCameraController::reset() noexcept {
    endFollow();
    mFreePose                = FreeCameraPose{};
    mLastAppliedPose         = {};
    mHasAppliedPose          = false;
    mFullscreenNativeControl = false;
    mSuppressTimelinePreview = false;
    mUserSubjectChoice.clear();
    mShotSubjectOverride.reset();
    confirmOverrideCleared();
    mPreviewTimelineApplied  = false;
    mWasInFirstPersonShot    = false;
    mWasPaused               = false;
    clearPausedPreview();
    mPendingNativeSyncFrames = 0;
    mPendingNativeSyncPushed = false;
    mAppliedThirdPerson.reset();
}

void ReplayCameraController::confirmOverrideCleared() noexcept {
    mPendingClearOverride.reset();
    mWasApplyingOverride  = false;
    mWasInFirstPersonShot = false;
}

game::ClearCameraMode ReplayCameraController::mergedClearMode(game::ClearCameraMode requested) const noexcept {
    using Mode = game::ClearCameraMode;
    if (requested == Mode::RestoreAndCancel || mPendingClearOverride == Mode::RestoreAndCancel)
        return Mode::RestoreAndCancel;
    if (requested == Mode::PreserveLiveUserInput || mPendingClearOverride == Mode::PreserveLiveUserInput)
        return Mode::PreserveLiveUserInput;
    return Mode::ParkAtPose;
}

void ReplayCameraController::notifyOverrideClearFailed(game::ClearCameraMode mode) noexcept {
    mPendingClearOverride = mergedClearMode(mode);
    mWasApplyingOverride  = true;
}

void ReplayCameraController::requestNativePoseSync() noexcept {
    resetPreviewPark();
    mPendingNativeSyncFrames = kMaxNativeSyncFrames;
    mPendingNativeSyncPushed = false;
}

void ReplayCameraController::resetPreviewPark() noexcept {
    mPreviewParkPending = false;
    mParkPosArrived     = false;
    mParkHoldFrames     = 0;
    mParkWaitLivePose.reset();
}

void ReplayCameraController::clearPausedPreview() noexcept {
    mPausedAppliedPose.reset();
    mPausedAppliedTickPose.reset();
    mPausedFromPreviewLock       = false;
    mPausedPreviewReleasedToFree = false;
    mPausedReleasedTimelineGen   = 0;
    mPausedAppliedSeekCount      = 0;
    if (mPreviewParkPending) {
        mPendingNativeSyncFrames = 0;
        mPendingNativeSyncPushed = false;
    }
    resetPreviewPark();
}

uint64_t ReplayCameraController::previewSeekFinishCount() noexcept {
    return gPreviewSeekFinishCount.load(std::memory_order_acquire);
}

void ReplayCameraController::parkPlayingPreviewOnPause() noexcept {
    if (!mHasAppliedPose || !mFullscreenNativeControl || !wantsPreviewTimelineSample() || !mPreviewTimelineApplied
        || mWasPaused)
        return;
    // Fall back to the last evaluated shot when no rendered sample is available.
    parkPlayingPreviewAt(mLastAppliedPose);
}

void ReplayCameraController::parkPlayingPreviewAt(keyframe::CameraRenderState const& displayedPose) noexcept {
    parkObserver(displayedPose);
    mPausedAppliedPose     = displayedPose;
    mPreviewParkPending    = true;
    mWasApplyingOverride   = true;
    mPausedFromPreviewLock = true;
}

void ReplayCameraController::seedFreeCamera(float x, float y, float z, float yaw, float pitch, float fov) noexcept {
    mFreePose.x      = std::isfinite(x) ? x : 0.0f;
    mFreePose.y      = std::isfinite(y) ? y : 72.0f;
    mFreePose.z      = std::isfinite(z) ? z : 0.0f;
    mFreePose.yaw    = std::isfinite(yaw) ? yaw : 0.0f;
    mFreePose.pitch  = core::camera::sanitizeCameraPitch(pitch);
    mFreePose.fov    = core::camera::sanitizeCameraFov(fov, core::camera::kDefaultCameraFov);
    mFreePose.roll   = 0.0f;
    mLastAppliedPose = {mFreePose.x, mFreePose.y, mFreePose.z, mFreePose.yaw, mFreePose.pitch, 0.0f, mFreePose.fov};
    mHasAppliedPose  = true;
    requestNativePoseSync();
}

ReplayCameraController::FreeCameraPose ReplayCameraController::freeCamera() const noexcept { return mFreePose; }

void ReplayCameraController::setFullscreenNativeControl(bool enabled, bool suppressTimelinePreview) noexcept {
    bool const suppress = enabled && suppressTimelinePreview;
    if (enabled != mFullscreenNativeControl) {
        clearPausedPreview();
        mPreviewTimelineApplied = false;
        mWasInFirstPersonShot   = false;
    } else if (suppress != mSuppressTimelinePreview) {
        bool const     keepReleased    = mPausedPreviewReleasedToFree;
        uint64_t const keepReleasedGen = mPausedReleasedTimelineGen;
        clearPausedPreview();
        mPausedPreviewReleasedToFree = keepReleased;
        mPausedReleasedTimelineGen   = keepReleasedGen;
        mPreviewTimelineApplied      = false;
        mWasInFirstPersonShot        = false;
    }
    mFullscreenNativeControl = enabled;
    mSuppressTimelinePreview = suppress;
}

bool ReplayCameraController::timelinePreviewActive() const noexcept { return mPreviewTimelineApplied; }

bool ReplayCameraController::isFullscreenNativeControl() const noexcept { return mFullscreenNativeControl; }

void ReplayCameraController::syncFreeCameraFromLivePose(LivePose const& live) noexcept {
    if (!live.valid) {
        return;
    }
    mFreePose.x      = std::isfinite(live.x) ? live.x : mFreePose.x;
    mFreePose.y      = std::isfinite(live.y) ? live.y : mFreePose.y;
    mFreePose.z      = std::isfinite(live.z) ? live.z : mFreePose.z;
    mFreePose.yaw    = std::isfinite(live.yaw) ? live.yaw : mFreePose.yaw;
    mFreePose.pitch  = core::camera::sanitizeCameraPitch(live.pitch, mFreePose.pitch);
    mFreePose.fov    = core::camera::sanitizeCameraFov(live.fov, mFreePose.fov);
    mFreePose.roll   = core::camera::sanitizeCameraRoll(mFreePose.roll);
    mLastAppliedPose = {
        mFreePose.x,
        mFreePose.y,
        mFreePose.z,
        mFreePose.yaw,
        mFreePose.pitch,
        mFreePose.roll,
        mFreePose.fov,
    };
    mHasAppliedPose  = true;
}

std::string ReplayCameraController::userSubjectChoice() const { return mUserSubjectChoice; }

void ReplayCameraController::setSubjectChoice(std::string choice) {
    if (!mShotSubjectOverride && choice != mUserSubjectChoice) resetFollowOrbitState();
    mUserSubjectChoice = std::move(choice);
}

void ReplayCameraController::setShotSubjectOverride(std::optional<std::string> choice) {
    auto const& previous = mShotSubjectOverride ? *mShotSubjectOverride : mUserSubjectChoice;
    auto const& next     = choice ? *choice : mUserSubjectChoice;
    if (previous != next) resetFollowOrbitState();
    mShotSubjectOverride = std::move(choice);
}

void ReplayCameraController::clearShotSubjectOverride() { setShotSubjectOverride(std::nullopt); }

std::optional<std::string> const& ReplayCameraController::shotSubjectOverride() const noexcept {
    return mShotSubjectOverride;
}

std::string ReplayCameraController::effectiveSubjectChoice() const {
    return mShotSubjectOverride.value_or(mUserSubjectChoice);
}

bool ReplayCameraController::isFollowingRecordedPlayer() const noexcept { return mFollowingRecordedPlayer; }

void ReplayCameraController::setFollowRecordedPlayer(bool follow) noexcept {
    if (!follow) {
        bool const wasFollowing = mFollowingRecordedPlayer;
        endFollow();
        if (wasFollowing && mWasPaused && mFullscreenNativeControl) {
            mPausedPreviewReleasedToFree = true;
            mPausedReleasedTimelineGen   = keyframe::previewTimelineGeneration();
        }
        return;
    }
    mFollowingRecordedPlayer     = true;
    mPausedPreviewReleasedToFree = false;
    mPausedReleasedTimelineGen   = 0;
    if (!mFollowThirdPerson) {
        mFreePose.roll        = 0.0f;
        mLastAppliedPose.roll = 0.0f;
    }
}

void ReplayCameraController::endFollow() noexcept {
    if (mFollowingRecordedPlayer) {
        if (mLastAnchorFov) {
            auto pose = mLastAppliedPose;
            pose.roll = 0.0f;
            pose.fov  = *mLastAnchorFov;
            parkObserver(pose);
        }
        mFreePose.roll        = 0.0f;
        mLastAppliedPose.roll = 0.0f;
    }
    mFollowingRecordedPlayer = false;
    mFollowThirdPerson       = false;
    resetFollowOrbitState();
}

void ReplayCameraController::resetFollowOrbitState() noexcept {
    mResolvedSubjectId.reset();
    mLastAnchorFov.reset();
    resetThirdPersonOrbit();
}

bool ReplayCameraController::isFollowThirdPerson() const noexcept { return mFollowThirdPerson; }

void ReplayCameraController::setFollowThirdPerson(bool thirdPerson) noexcept {
    if (thirdPerson && !mFollowThirdPerson) resetThirdPersonOrbit();
    if (!thirdPerson && mFollowingRecordedPlayer) {
        mFreePose.roll        = 0.0f;
        mLastAppliedPose.roll = 0.0f;
    }
    mFollowThirdPerson = thirdPerson;
}

OrbitCameraSnapshot ReplayCameraController::thirdPersonOrbitSnapshot() const noexcept {
    return OrbitCameraSnapshot{
        .offset   = mOrbitOffset,
        .distance = mOrbitDist,
        .yaw      = mOrbitYaw,
        .pitch    = mOrbitPitch,
        .fov      = mLastAnchorFov.value_or(mFreePose.fov),
    };
}

void ReplayCameraController::seedOrbitFromAnchor(keyframe::CameraRenderState const& anchor) noexcept {
    if (mOrbitInitialized) return;
    mOrbitYaw         = anchor.yaw;
    mOrbitPitch       = std::clamp(anchor.pitch, -89.0f, 89.0f);
    mOrbitDist        = 4.0f;
    mOrbitOffset      = {};
    mOrbitInitialized = true;
}

void ReplayCameraController::adjustThirdPersonOrbit(
    float                                             deltaYaw,
    float                                             deltaPitch,
    float                                             deltaDistance,
    std::optional<keyframe::CameraRenderState> const& seedAnchor
) noexcept {
    if (seedAnchor) seedOrbitFromAnchor(*seedAnchor);
    mOrbitInitialized  = true;
    float const dYaw   = std::isfinite(deltaYaw) ? deltaYaw : 0.0f;
    float const dPitch = std::isfinite(deltaPitch) ? deltaPitch : 0.0f;
    float const dDist  = std::isfinite(deltaDistance) ? deltaDistance : 0.0f;
    mOrbitYaw          = keyframe::wrapFollowDegrees(mOrbitYaw + dYaw);
    mOrbitPitch        = std::clamp(mOrbitPitch + dPitch, -89.0f, 89.0f);
    if (dDist != 0.0f) {
        float const scaled = dDist * std::clamp(mOrbitDist * 0.25f, 0.35f, 3.0f);
        mOrbitDist         = std::clamp(mOrbitDist + scaled, 1.0f, 32.0f);
    }
}

void ReplayCameraController::resetThirdPersonOrbit() noexcept {
    mOrbitInitialized = false;
    mOrbitYaw         = 0.0f;
    mOrbitPitch       = 15.0f;
    mOrbitDist        = 4.0f;
    mOrbitOffset      = {0.0f, 0.0f, 0.0f};
}

void ReplayCameraController::adjustFreeCamera(
    float forward,
    float right,
    float up,
    float deltaYaw,
    float deltaPitch,
    float deltaRoll,
    bool  resetRoll
) noexcept {
    if (mFollowingRecordedPlayer) {
        return;
    }
    float const sanitizedPitch = core::camera::sanitizeCameraPitch(mFreePose.pitch);
    auto const  next           = core::camera::applyFreeCameraStep(
        core::camera::FreeCameraPose{mFreePose.x, mFreePose.y, mFreePose.z, mFreePose.yaw, sanitizedPitch},
        forward,
        right,
        up,
        deltaYaw,
        deltaPitch
    );
    float nextRoll = resetRoll
                       ? 0.0f
                       : core::camera::sanitizeCameraRoll(mFreePose.roll + deltaRoll, mFreePose.roll);
    if (nextRoll == 0.0f) {
        nextRoll = 0.0f;
    }
    mFreePose.x      = next.x;
    mFreePose.y      = next.y;
    mFreePose.z      = next.z;
    mFreePose.yaw    = next.yawDeg;
    mFreePose.pitch  = core::camera::sanitizeCameraPitch(next.pitchDeg);
    mFreePose.roll   = nextRoll;
    mLastAppliedPose = {
        mFreePose.x,
        mFreePose.y,
        mFreePose.z,
        mFreePose.yaw,
        mFreePose.pitch,
        mFreePose.roll,
        mFreePose.fov,
    };
    mHasAppliedPose  = true;
    requestNativePoseSync();
}

void ReplayCameraController::parkObserver(keyframe::CameraRenderState const& pose) noexcept {
    mFreePose.x     = std::isfinite(pose.x) ? pose.x : mFreePose.x;
    mFreePose.y     = std::isfinite(pose.y) ? pose.y : mFreePose.y;
    mFreePose.z     = std::isfinite(pose.z) ? pose.z : mFreePose.z;
    mFreePose.yaw   = std::isfinite(pose.yaw) ? pose.yaw : mFreePose.yaw;
    mFreePose.pitch = core::camera::sanitizeCameraPitch(pose.pitch, mFreePose.pitch);
    mFreePose.fov   = core::camera::sanitizeCameraFov(pose.fov, core::camera::kDefaultCameraFov);
    mFreePose.roll  = core::camera::sanitizeCameraRoll(pose.roll, mFreePose.roll);
    mLastAppliedPose =
        {mFreePose.x, mFreePose.y, mFreePose.z, mFreePose.yaw, mFreePose.pitch, mFreePose.roll, mFreePose.fov};
    mHasAppliedPose = true;
    requestNativePoseSync();
}

void ReplayCameraController::teleportToAnchor(keyframe::CameraRenderState const& anchor) noexcept {
    endFollow();
    auto const placed = keyframe::placeBesideEntity(anchor);
    seedFreeCamera(placed.x, placed.y, placed.z, placed.yaw, placed.pitch, anchorFov(anchor.fov, mFreePose.fov));
}

keyframe::CameraRenderState ReplayCameraController::orbitCameraPose(
    keyframe::CameraRenderState const& anchor,
    CameraRayClipFn const&             clipRayFn
) const noexcept {
    auto const orbitPose = keyframe::computeCustomThirdPersonPose(
        anchor,
        mOrbitOffset,
        mOrbitDist,
        mOrbitInitialized ? mOrbitYaw : anchor.yaw,
        mOrbitInitialized ? mOrbitPitch : std::clamp(anchor.pitch, -89.0f, 89.0f),
        0.0f,
        anchorFov(anchor.fov, mFreePose.fov),
        false
    );
    return clipCameraPose(orbitPose.anchor, orbitPose.camera, clipRayFn);
}

CapturedCameraPose ReplayCameraController::captureClientCamera(
    std::optional<keyframe::CameraRenderState> const& followedAnchor,
    LivePose const&                            livePose,
    CameraRayClipFn const&                            clipRayFn
) const noexcept {
    if (mFollowingRecordedPlayer && followedAnchor.has_value()) {
        keyframe::CameraRenderState pose = *followedAnchor;
        if (mFollowThirdPerson) {
            pose = orbitCameraPose(*followedAnchor, clipRayFn);
        }
        pose.fov = anchorFov(followedAnchor->fov, mFreePose.fov);
        return CapturedCameraPose{pose.x, pose.y, pose.z, pose.yaw, pose.pitch, pose.roll, pose.fov};
    }

    if (mFullscreenNativeControl && livePose.valid) {
        float const liveRoll = mFollowingRecordedPlayer
                                 ? 0.0f
                                 : (mPreviewTimelineApplied && mHasAppliedPose ? mLastAppliedPose.roll : mFreePose.roll);
        return CapturedCameraPose{
            livePose.x,
            livePose.y,
            livePose.z,
            livePose.yaw,
            core::camera::sanitizeCameraPitch(livePose.pitch, mFreePose.pitch),
            liveRoll,
            core::camera::sanitizeCameraFov(livePose.fov, mFreePose.fov),
        };
    }

    if (mHasAppliedPose) {
        auto const& p = mLastAppliedPose;
        return CapturedCameraPose{p.x, p.y, p.z, p.yaw, p.pitch, p.roll, p.fov};
    }

    if (livePose.valid) {
        return CapturedCameraPose{
            livePose.x,
            livePose.y,
            livePose.z,
            livePose.yaw,
            core::camera::sanitizeCameraPitch(livePose.pitch, mFreePose.pitch),
            mFollowingRecordedPlayer ? 0.0f : mFreePose.roll,
            core::camera::sanitizeCameraFov(livePose.fov, mFreePose.fov),
        };
    }

    return CapturedCameraPose{
        mFreePose.x,
        mFreePose.y,
        mFreePose.z,
        mFreePose.yaw,
        mFreePose.pitch,
        mFollowingRecordedPlayer ? 0.0f : mFreePose.roll,
        mFreePose.fov,
    };
}

ReplayCameraController::FrameCameraOutput ReplayCameraController::evaluateFrame(
    bool                                              sessionActive,
    bool                                              liveSession,
    std::optional<ReplaySampleTime> const&            camSampleTime,
    std::optional<keyframe::CameraRenderState> const& followedAnchor,
    std::function<std::optional<keyframe::CameraRenderState>(ReplaySampleTime const&, std::string const&)> const&
                           sampleEntityFn,
    LivePose const& livePose,
    PreSampledPreview      preSampledPreview,
    CameraRayClipFn const& clipRayFn,
    std::optional<int64_t> resolvedSubjectId,
    FrameInput             in
) {
    (void)liveSession;
    FrameCameraOutput out{};
    if (!sessionActive) {
        endFollow();
        clearPausedPreview();
        mWasPaused              = false;
        mPreviewTimelineApplied = false;
        mWasInFirstPersonShot   = false;
        keyframe::setPreviewCameraApplied(false);
        out.clearOverride    = mWasApplyingOverride || mPendingClearOverride.has_value();
        mWasApplyingOverride = mPendingClearOverride.has_value();
        mPendingNativeSyncFrames = 0;
        mPendingNativeSyncPushed = false;
        mAppliedThirdPerson.reset();
        return out;
    }

    if (in.nonSpectator) {
        endFollow();
        clearPausedPreview();
        mWasPaused               = in.isPaused;
        mPreviewTimelineApplied  = false;
        mWasInFirstPersonShot    = false;
        keyframe::setPreviewCameraApplied(false);
        mPendingNativeSyncFrames = 0;
        mPendingNativeSyncPushed = false;
        mAppliedThirdPerson.reset();
        mFreePose.roll        = 0.0f;
        mLastAppliedPose.roll = 0.0f;
        if (livePose.valid) syncFreeCameraFromLivePose(livePose);
        out.clearOverride         = mWasApplyingOverride || mPendingClearOverride.has_value();
        out.preserveLiveUserInput = true;
        confirmOverrideCleared();
        return out;
    }

    // A new pose must not supersede an unacknowledged clear when the world becomes ready again.
    if (mPendingClearOverride) {
        out.clearOverride         = true;
        out.preserveLiveUserInput = mPendingClearOverride == game::ClearCameraMode::PreserveLiveUserInput;
        return out;
    }

    bool                        thirdPersonFlag   = false;
    bool                        hasPreviewPose    = false;
    bool                        hasFollowPose     = true;
    bool                        isFirstPersonShot = false;
    bool                        isPersonShot      = false;
    keyframe::CameraRenderState cameraToApply{
        mFreePose.x,
        mFreePose.y,
        mFreePose.z,
        mFreePose.yaw,
        mFreePose.pitch,
        mFreePose.roll,
        mFreePose.fov,
    };

    if (mFollowingRecordedPlayer) {
        if (mResolvedSubjectId && mResolvedSubjectId != resolvedSubjectId) resetFollowOrbitState();
        mResolvedSubjectId = resolvedSubjectId;
        thirdPersonFlag    = mFollowThirdPerson;
        if (followedAnchor.has_value()) {
            if (mFollowThirdPerson) {
                seedOrbitFromAnchor(*followedAnchor);
                cameraToApply = orbitCameraPose(*followedAnchor, clipRayFn);
            } else {
                cameraToApply = *followedAnchor;
            }
            cameraToApply.fov = anchorFov(followedAnchor->fov, mFreePose.fov);
            mLastAnchorFov    = cameraToApply.fov;
        } else {
            mLastAnchorFov.reset();
            if (mHasAppliedPose) {
                cameraToApply = mLastAppliedPose;
            } else {
                hasFollowPose = false;
            }
        }
    } else if (camSampleTime.has_value() && wantsPreviewTimelineSample()) {
        if (auto const timeline = keyframe::currentCameraTimeline(keyframe::CameraTimelineSource::Preview)) {
            if (auto const shot = timeline->shotAt(camSampleTime->floorTick())) {
                isFirstPersonShot = (shot.mode == core::model::CameraKeyframeMode::FirstPerson);
                isPersonShot      = isFirstPersonShot
                                 || shot.mode == core::model::CameraKeyframeMode::ThirdPerson;
                if (shot.isEvaluatorDriven()) {
                    if (preSampledPreview.sampled) {
                        if (preSampledPreview.state) {
                            cameraToApply   = *preSampledPreview.state;
                            hasPreviewPose  = true;
                            thirdPersonFlag = (shot.mode == core::model::CameraKeyframeMode::ThirdPerson);
                        }
                    } else if (auto const eval = timeline->sample(*camSampleTime)) {
                        cameraToApply   = eval->state;
                        hasPreviewPose  = true;
                        thirdPersonFlag = (shot.mode == core::model::CameraKeyframeMode::ThirdPerson);
                    }
                } else {
                    if (sampleEntityFn) {
                        if (auto const eye = sampleEntityFn(*camSampleTime, shot.subject)) {
                            hasPreviewPose  = true;
                            thirdPersonFlag = (shot.mode == core::model::CameraKeyframeMode::ThirdPerson);
                            if (thirdPersonFlag) {
                                auto const target = keyframe::thirdPersonFollowPose(*eye, nullptr, nullptr, 4.0f, 0.0f);
                                cameraToApply     = clipCameraPose({eye->x, eye->y, eye->z}, target, clipRayFn);
                            } else {
                                cameraToApply = *eye;
                            }
                        }
                    }
                }
            }
        }
    }

    auto const didRotateAwayDuringPark = [&](LivePose const& pose) noexcept {
        if (!mPreviewParkPending || !mParkWaitLivePose.has_value()) return false;
        auto const& prev      = *mParkWaitLivePose;
        bool const  finiteRot = std::isfinite(pose.yaw) && std::isfinite(pose.pitch)
                             && std::isfinite(prev.yaw) && std::isfinite(prev.pitch)
                             && std::isfinite(mFreePose.yaw) && std::isfinite(mFreePose.pitch);
        if (!finiteRot) return false;
        float const yawStep       = std::fabs(camera::wrapDegrees180(pose.yaw - prev.yaw));
        float const curYawDist    = std::fabs(camera::wrapDegrees180(pose.yaw - mFreePose.yaw));
        float const prevYawDist   = std::fabs(camera::wrapDegrees180(prev.yaw - mFreePose.yaw));
        bool const  yawTurnedAway = yawStep > 0.5f && curYawDist > 0.5f && !(curYawDist + 0.25f < prevYawDist);

        float const pitchStep       = std::fabs(pose.pitch - prev.pitch);
        float const curPitchDist    = std::fabs(pose.pitch - mFreePose.pitch);
        float const prevPitchDist   = std::fabs(prev.pitch - mFreePose.pitch);
        bool const  pitchTurnedAway = pitchStep > 0.5f && curPitchDist > 0.5f
                                   && !(curPitchDist + 0.25f < prevPitchDist);
        return yawTurnedAway || pitchTurnedAway;
    };

    bool const alreadyInFirstPerson = mWasInFirstPersonShot && !mPausedPreviewReleasedToFree;
    bool const holdPausedFirstPerson = mFullscreenNativeControl && in.isPaused && wantsPreviewTimelineSample()
                                    && alreadyInFirstPerson && !isFirstPersonShot;
    if (holdPausedFirstPerson) {
        isFirstPersonShot = true;
        isPersonShot      = true;
        thirdPersonFlag   = false;
        hasPreviewPose    = true;
        cameraToApply     = mPausedAppliedPose ? *mPausedAppliedPose : mLastAppliedPose;
    }

    bool const pausedPreview = mFullscreenNativeControl && in.isPaused && hasPreviewPose;
    auto const timelineGen   = keyframe::previewTimelineGeneration();
    if (pausedPreview && mPausedPreviewReleasedToFree && timelineGen != mPausedReleasedTimelineGen
        && !isFirstPersonShot) {
        // Explicit timeline republish/camera selection while paused re-engages non-1P preview cameras.
        clearPausedPreview();
    }
    bool holdPausedPersonView = false;
    bool releasedPersonToFree = false;
    if (pausedPreview && mPausedPreviewReleasedToFree) {
        // Already exited into free-cam while paused: keep free-cam across all paused seeks until resume or re-select.
        mPausedFromPreviewLock = false;
        thirdPersonFlag        = false;
    } else if (pausedPreview && isFirstPersonShot && !alreadyInFirstPerson) {
        // Defer entering 1P while paused in free-cam until playback starts.
        mPausedFromPreviewLock = false;
        thirdPersonFlag        = false;
        mPausedAppliedPose.reset();
        mPausedAppliedTickPose.reset();
    } else if (pausedPreview) {
        // The displayed frame and the paused timeline sample can be a fraction of a tick apart.
        if (holdPausedFirstPerson && mWasPaused) {
            if (mPausedAppliedPose) cameraToApply = *mPausedAppliedPose;
        } else if (!mWasPaused && mPausedFromPreviewLock) {
            mPausedAppliedTickPose  = cameraToApply;
            mPausedAppliedSeekCount = in.seekFinishCount;
        } else if (!mWasPaused || !mPausedAppliedTickPose || in.seekFinishCount != mPausedAppliedSeekCount
                   || !posesClose(*mPausedAppliedTickPose, cameraToApply)) {
            bool const leavingPreview = !mWasPaused && mWasApplyingOverride && mPreviewTimelineApplied;
            mPausedAppliedPose      = leavingPreview ? mLastAppliedPose : cameraToApply;
            mPausedAppliedTickPose  = cameraToApply;
            mPausedAppliedSeekCount = in.seekFinishCount;
            // A rendered override can echo the target before the observer has moved.
            if (!mWasApplyingOverride && livePose.valid && posesClose(livePose, cameraToApply)) {
                mPendingNativeSyncFrames = 0;
                mPendingNativeSyncPushed = false;
                resetPreviewPark();
                if (isPersonShot) {
                    syncFreeCameraFromLivePose(livePose);
                    mParkPosArrived = true;
                }
            } else {
                parkObserver(*mPausedAppliedPose);
                mPreviewParkPending = true;
            }
        }
        mPausedFromPreviewLock = false;
        if (isPersonShot) {
            bool const nativePose    = !mPreviewParkPending || (livePose.hasPosition && livePose.hasRotation);
            bool const canCompare    = !in.observerSyncPending && nativePose && livePose.valid;
            bool const posArrived    = canCompare && samePosition(livePose, mFreePose);
            bool const rotArrived    = canCompare && sameRotation(livePose, mFreePose);
            bool const hadPosArrived = mParkPosArrived;
            if (posArrived) mParkPosArrived = true;
            bool const walkedAwayAfterArrival  = canCompare && hadPosArrived && !posArrived;
            bool const rotatedAwayDuringPark   = canCompare && didRotateAwayDuringPark(livePose);
            bool const rotatedAwayAfterArrival = !mPreviewParkPending && canCompare && hadPosArrived && !rotArrived;
            if (walkedAwayAfterArrival || rotatedAwayDuringPark || rotatedAwayAfterArrival) {
                mPausedPreviewReleasedToFree = true;
                mPausedReleasedTimelineGen   = timelineGen;
                releasedPersonToFree         = true;
                thirdPersonFlag              = false;
                mFreePose.roll               = 0.0f;
                mLastAppliedPose.roll        = 0.0f;
                resetPreviewPark();
                mPendingNativeSyncFrames = 0;
                mPendingNativeSyncPushed = false;
            } else {
                holdPausedPersonView = true;
                if (mPausedAppliedPose) cameraToApply = *mPausedAppliedPose;
                if (mPreviewParkPending) {
                    if (posArrived && rotArrived) {
                        mPreviewParkPending      = false;
                        mPendingNativeSyncFrames = 0;
                        mPendingNativeSyncPushed = false;
                        mParkWaitLivePose.reset();
                    } else if (canCompare) {
                        mParkWaitLivePose = livePose;
                    } else {
                        mParkWaitLivePose.reset();
                    }
                }
            }
        } else {
            thirdPersonFlag = false;
        }
    } else if (!in.isPaused || !mFullscreenNativeControl) {
        clearPausedPreview();
    } else if (mPausedPreviewReleasedToFree) {
        // Stay released across paused gaps until playback resumes or a camera is re-selected.
        mPausedFromPreviewLock = false;
        thirdPersonFlag        = false;
    } else {
        clearPausedPreview();
    }
    mWasPaused                   = in.isPaused;
    mPreviewTimelineApplied      = hasPreviewPose && (!pausedPreview || holdPausedPersonView);
    mWasInFirstPersonShot        = isFirstPersonShot && mPreviewTimelineApplied;
    bool const nativeFreeControl = mFullscreenNativeControl && !mFollowingRecordedPlayer && !mPreviewTimelineApplied;

    if (nativeFreeControl) {
        // A preview can already display the park target while the player is still elsewhere.
        bool const nativePose    = !mPreviewParkPending || (livePose.hasPosition && livePose.hasRotation);
        bool const canCompare    = !in.observerSyncPending && nativePose && livePose.valid;
        bool const posArrived    = canCompare && samePosition(livePose, mFreePose);
        bool const rotArrived    = canCompare && sameRotation(livePose, mFreePose);
        bool const hadPosArrived = mParkPosArrived;
        if (posArrived) mParkPosArrived = true;

        // Position and rotation can land on different frames. Ignore drift until the position has landed.
        bool const walkedAwayAfterArrival = mPreviewParkPending && canCompare && hadPosArrived && !posArrived;
        // Interpolation on one axis must not hide a turn away on the other.
        bool const rotatedAwayDuringPark = canCompare && didRotateAwayDuringPark(livePose);
        bool const arrived = (posArrived && rotArrived) || walkedAwayAfterArrival || rotatedAwayDuringPark;
        if (arrived && (mPreviewParkPending || mPendingNativeSyncPushed)) mPendingNativeSyncFrames = 0;

        if (mPreviewParkPending && canCompare) mParkWaitLivePose = livePose;
        else mParkWaitLivePose.reset();

        // A blocked move can leave a valid but unreachable target indefinitely.
        bool const holdPark = mPreviewParkPending && !arrived && mParkHoldFrames < kMaxParkHoldFrames
                           && (livePose.valid || in.observerSyncPending || !mPendingNativeSyncPushed);
        if (holdPark) ++mParkHoldFrames;
        // The native observer has no roll axis, so matching (x, y, z, yaw, pitch) must not drop an active tilt.
        bool const holdRollOverride     = core::camera::hasSignificantRoll(mFreePose.roll);
        auto const emitFreePoseOverride = [&]() noexcept {
            mLastAppliedPose = {
                mFreePose.x,
                mFreePose.y,
                mFreePose.z,
                mFreePose.yaw,
                mFreePose.pitch,
                mFreePose.roll,
                mFreePose.fov,
            };
            mHasAppliedPose      = true;
            out.applyOverride    = true;
            out.x                = mLastAppliedPose.x;
            out.y                = mLastAppliedPose.y;
            out.z                = mLastAppliedPose.z;
            out.yaw              = mLastAppliedPose.yaw;
            out.pitch            = mLastAppliedPose.pitch;
            out.fov              = mLastAppliedPose.fov;
            out.roll             = mLastAppliedPose.roll;
            mWasApplyingOverride = true;
            cameraToApply        = mLastAppliedPose;
        };
        if (mPendingNativeSyncFrames > 0 || holdPark) {
            if (mPendingNativeSyncFrames > 0) --mPendingNativeSyncFrames;
            mPendingNativeSyncPushed = true;
            emitFreePoseOverride();
        } else {
            resetPreviewPark();
            mPendingNativeSyncPushed = false;
            if (nativePose && livePose.valid) {
                syncFreeCameraFromLivePose(livePose);
                cameraToApply = mLastAppliedPose;
            }
            if (holdRollOverride) {
                emitFreePoseOverride();
            } else if (mWasApplyingOverride) {
                out.clearOverride         = true;
                out.preserveLiveUserInput = walkedAwayAfterArrival || rotatedAwayDuringPark || releasedPersonToFree;
                confirmOverrideCleared();
            }
        }
    } else if (hasFollowPose) {
        mPendingNativeSyncFrames = 0;
        mPendingNativeSyncPushed = false;
        mLastAppliedPose         = cameraToApply;
        mHasAppliedPose          = true;
        out.applyOverride        = true;
        out.x                    = cameraToApply.x;
        out.y                    = cameraToApply.y;
        out.z                    = cameraToApply.z;
        out.yaw                  = cameraToApply.yaw;
        out.pitch                = cameraToApply.pitch;
        out.fov                  = cameraToApply.fov;
        out.roll                 = cameraToApply.roll;
        mWasApplyingOverride     = true;
    } else {
        mPendingNativeSyncFrames = 0;
        mPendingNativeSyncPushed = false;
    }

    // During playback the renderer owns the last displayed pose. The tick snapshot is the fallback.
    if (!mPreviewTimelineApplied) {
        if (hasFollowPose) {
            keyframe::setLastPreviewPose(cameraToApply);
        }
    } else if (!keyframe::wasPreviewCameraApplied()) {
        // Discard the free-camera pose left by the previous paused frame.
        (void)keyframe::takeLastPreviewPose();
    }
    gPreviewSeekFinishCount.store(in.seekFinishCount, std::memory_order_release);
    keyframe::setPreviewCameraApplied(mPreviewTimelineApplied);

    if (!mAppliedThirdPerson.has_value() || *mAppliedThirdPerson != thirdPersonFlag) {
        out.setThirdPerson   = true;
        out.thirdPersonValue = thirdPersonFlag;
        mAppliedThirdPerson  = thirdPersonFlag;
    }

    return out;
}

} // namespace playback::core::replay
