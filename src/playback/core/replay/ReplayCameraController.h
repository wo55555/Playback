#pragma once

#include "playback/core/model/Vec3.h"
#include "playback/core/replay/ReplaySampleTime.h"
#include "playback/core/replay/ReplayTypes.h"
#include "playback/game/caps/CameraPresentationCap.h"
#include "playback/keyframe/CameraRenderState.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>

namespace playback::core::replay {

struct CameraClearContext {
    bool userTakeoverActive{false};
    bool teardownOrReset{false};
};

[[nodiscard]] constexpr game::ClearCameraMode resolveCameraClearMode(CameraClearContext const& ctx) noexcept {
    if (ctx.teardownOrReset) return game::ClearCameraMode::RestoreAndCancel;
    if (ctx.userTakeoverActive) return game::ClearCameraMode::PreserveLiveUserInput;
    return game::ClearCameraMode::ParkAtPose;
}

struct PreSampledPreview {
    bool                                       sampled{false};
    std::optional<keyframe::CameraRenderState> state;
};

struct CameraFrameInput {
    bool     isPaused{false};
    uint64_t seekFinishCount{0};
    bool     observerSyncPending{false};
    bool     nonSpectator{false};
};

/// Shared replay camera state machine covering free camera, follow orbit, preview timeline, and native Spectator
/// control.
class ReplayCameraController {
public:
    struct FreeCameraPose {
        float x{0.0f};
        float y{72.0f};
        float z{0.0f};
        float yaw{0.0f};
        float pitch{0.0f};
        float fov{70.0f};
        float roll{0.0f};
    };

    struct FrameCameraOutput {
        bool  applyOverride{false};
        float x{0.0f};
        float y{72.0f};
        float z{0.0f};
        float yaw{0.0f};
        float pitch{0.0f};
        float fov{70.0f};
        float roll{0.0f};
        bool  clearOverride{false};
        bool  preserveLiveUserInput{false};
        bool  setThirdPerson{false};
        bool  thirdPersonValue{false};
    };

    using PreSampledPreview = playback::core::replay::PreSampledPreview;
    using FrameInput        = CameraFrameInput;
    using CameraRayClipFn =
        std::function<core::model::Vec3(core::model::Vec3 const& anchor, core::model::Vec3 const& target)>;

    void reset() noexcept;

    void seedFreeCamera(float x, float y, float z, float yaw, float pitch, float fov = 70.0f) noexcept;
    [[nodiscard]] FreeCameraPose freeCamera() const noexcept;

    void               setFullscreenNativeControl(bool enabled, bool suppressTimelinePreview = false) noexcept;
    [[nodiscard]] bool isFullscreenNativeControl() const noexcept;

    void syncFreeCameraFromLivePose(LivePose const& live) noexcept;

    [[nodiscard]] std::string                       userSubjectChoice() const;
    void                                            setSubjectChoice(std::string choice);
    void                                            setShotSubjectOverride(std::optional<std::string> choice);
    void                                            clearShotSubjectOverride();
    [[nodiscard]] std::optional<std::string> const& shotSubjectOverride() const noexcept;
    [[nodiscard]] std::string                       effectiveSubjectChoice() const;

    [[nodiscard]] bool isFollowingRecordedPlayer() const noexcept;
    void               setFollowRecordedPlayer(bool follow) noexcept;

    [[nodiscard]] bool isFollowThirdPerson() const noexcept;
    void               setFollowThirdPerson(bool thirdPerson) noexcept;

    [[nodiscard]] OrbitCameraSnapshot thirdPersonOrbitSnapshot() const noexcept;
    void                                     adjustThirdPersonOrbit(
                                            float                                             deltaYaw,
                                            float                                             deltaPitch,
                                            float                                             deltaDistance,
                                            std::optional<keyframe::CameraRenderState> const& seedAnchor = std::nullopt
                                        ) noexcept;
    void resetThirdPersonOrbit() noexcept;

    void adjustFreeCamera(
        float forward,
        float right,
        float up,
        float deltaYaw,
        float deltaPitch,
        float deltaRoll = 0.0f,
        bool  resetRoll = false
    ) noexcept;
    void parkObserver(keyframe::CameraRenderState const& pose) noexcept;
    void confirmOverrideCleared() noexcept;
    [[nodiscard]] bool hasActiveOverride() const noexcept { return mWasApplyingOverride; }
    [[nodiscard]] game::ClearCameraMode mergedClearMode(game::ClearCameraMode requested) const noexcept;
    void notifyOverrideClearFailed(game::ClearCameraMode mode = game::ClearCameraMode::ParkAtPose) noexcept;
    void parkPlayingPreviewAt(keyframe::CameraRenderState const& displayedPose) noexcept;
    void parkPlayingPreviewOnPause() noexcept;
    [[nodiscard]] static uint64_t previewSeekFinishCount() noexcept;
    void teleportToAnchor(keyframe::CameraRenderState const& anchor) noexcept;

    [[nodiscard]] CapturedCameraPose captureClientCamera(
        std::optional<keyframe::CameraRenderState> const& followedAnchor,
        LivePose const&                            livePose,
        CameraRayClipFn const&                            clipRayFn = {}
    ) const noexcept;

    [[nodiscard]] bool timelinePreviewActive() const noexcept;
    [[nodiscard]] bool wantsPreviewTimelineSample() const noexcept {
        return !mFollowingRecordedPlayer && !(mFullscreenNativeControl && mSuppressTimelinePreview);
    }

    [[nodiscard]] FrameCameraOutput evaluateFrame(
        bool                                              sessionActive,
        bool                                              liveSession,
        std::optional<ReplaySampleTime> const&            camSampleTime,
        std::optional<keyframe::CameraRenderState> const& followedAnchor,
        std::function<std::optional<keyframe::CameraRenderState>(ReplaySampleTime const&, std::string const&)> const&
                               sampleEntityFn,
        LivePose const& livePose,
        PreSampledPreview      preSampledPreview = {},
        CameraRayClipFn const& clipRayFn         = {},
        std::optional<int64_t> resolvedSubjectId = std::nullopt,
        FrameInput             in                = {}
    );

private:
    static constexpr int kMaxParkHoldFrames = 30;

    void endFollow() noexcept;
    void resetFollowOrbitState() noexcept;
    void requestNativePoseSync() noexcept;
    void resetPreviewPark() noexcept;
    void clearPausedPreview() noexcept;
    void seedOrbitFromAnchor(keyframe::CameraRenderState const& anchor) noexcept;
    [[nodiscard]] keyframe::CameraRenderState
    orbitCameraPose(keyframe::CameraRenderState const& anchor, CameraRayClipFn const& clipRayFn) const noexcept;

    FreeCameraPose              mFreePose{};
    keyframe::CameraRenderState mLastAppliedPose{};
    bool                        mHasAppliedPose{false};
    bool                        mFullscreenNativeControl{false};
    bool                        mSuppressTimelinePreview{false};
    bool                        mFollowingRecordedPlayer{false};
    bool                        mFollowThirdPerson{false};
    std::string                 mUserSubjectChoice;
    // An engaged empty string explicitly selects the recorder.
    std::optional<std::string> mShotSubjectOverride;
    std::optional<int64_t>     mResolvedSubjectId;
    std::optional<float>       mLastAnchorFov;
    core::model::Vec3          mOrbitOffset{};
    float                      mOrbitDist{4.0f};
    float                      mOrbitYaw{0.0f};
    float                      mOrbitPitch{15.0f};
    bool                       mOrbitInitialized{false};
    bool                       mWasApplyingOverride{false};
    std::optional<game::ClearCameraMode> mPendingClearOverride;
    bool                       mPreviewTimelineApplied{false};
    bool                       mWasInFirstPersonShot{false};
    bool                       mWasPaused{false};
    std::optional<keyframe::CameraRenderState> mPausedAppliedPose;
    std::optional<keyframe::CameraRenderState> mPausedAppliedTickPose;
    bool                       mPausedFromPreviewLock{false};
    bool                       mPausedPreviewReleasedToFree{false};
    uint64_t                   mPausedReleasedTimelineGen{0};
    uint64_t                   mPausedAppliedSeekCount{0};
    bool                       mPreviewParkPending{false};
    bool                       mParkPosArrived{false};
    int                        mParkHoldFrames{0};
    std::optional<LivePose>    mParkWaitLivePose;
    uint32_t                   mPendingNativeSyncFrames{0};
    bool                       mPendingNativeSyncPushed{false};
    std::optional<bool>        mAppliedThirdPerson;
};

} // namespace playback::core::replay
