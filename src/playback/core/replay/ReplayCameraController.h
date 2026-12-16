#pragma once

#include "playback/core/replay/ReplaySampleTime.h"
#include "playback/keyframe/CameraRenderState.h"
#include "playback/ports/IGameRuntime.h"
#include "playback/ports/IReplaySession.h"
#include "playback/state/editing/models/MathTypes.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>

namespace playback::core::replay {

struct PreSampledPreview {
    bool                                       sampled{false};
    std::optional<keyframe::CameraRenderState> state;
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
    };

    struct FrameCameraOutput {
        bool  applyOverride{false};
        float x{0.0f};
        float y{72.0f};
        float z{0.0f};
        float yaw{0.0f};
        float pitch{0.0f};
        float fov{70.0f};
        bool  clearOverride{false};
        bool  setThirdPerson{false};
        bool  thirdPersonValue{false};
    };

    using PreSampledPreview = playback::core::replay::PreSampledPreview;
    using CameraRayClipFn =
        std::function<state::editing::model::
                          Vec3(state::editing::model::Vec3 const& anchor, state::editing::model::Vec3 const& target)>;

    void reset() noexcept;

    void seedFreeCamera(float x, float y, float z, float yaw, float pitch, float fov = 70.0f) noexcept;
    [[nodiscard]] FreeCameraPose freeCamera() const noexcept;

    void               setFullscreenNativeControl(bool enabled, bool suppressTimelinePreview = false) noexcept;
    [[nodiscard]] bool isFullscreenNativeControl() const noexcept;

    void syncFreeCameraFromLivePose(ports::LivePose const& live) noexcept;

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

    [[nodiscard]] ports::OrbitCameraSnapshot thirdPersonOrbitSnapshot() const noexcept;
    void                                     adjustThirdPersonOrbit(
                                            float                                             deltaYaw,
                                            float                                             deltaPitch,
                                            float                                             deltaDistance,
                                            std::optional<keyframe::CameraRenderState> const& seedAnchor = std::nullopt
                                        ) noexcept;
    void resetThirdPersonOrbit() noexcept;

    void adjustFreeCamera(float forward, float right, float up, float deltaYaw, float deltaPitch) noexcept;
    void parkObserver(keyframe::CameraRenderState const& pose) noexcept;
    void teleportToAnchor(keyframe::CameraRenderState const& anchor) noexcept;

    [[nodiscard]] ports::CapturedCameraPose captureClientCamera(
        std::optional<keyframe::CameraRenderState> const& followedAnchor,
        ports::LivePose const&                            livePose,
        CameraRayClipFn const&                            clipRayFn = {}
    ) const noexcept;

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
        ports::LivePose const& livePose,
        PreSampledPreview      preSampledPreview = {},
        CameraRayClipFn const& clipRayFn         = {},
        std::optional<int64_t> resolvedSubjectId = std::nullopt
    );

private:
    void endFollow() noexcept;
    void resetFollowOrbitState() noexcept;
    void requestNativePoseSync() noexcept;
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
    std::optional<std::string>  mShotSubjectOverride;
    std::optional<int64_t>      mResolvedSubjectId;
    std::optional<float>        mLastAnchorFov;
    state::editing::model::Vec3 mOrbitOffset{};
    float                       mOrbitDist{4.0f};
    float                       mOrbitYaw{0.0f};
    float                       mOrbitPitch{15.0f};
    bool                        mOrbitInitialized{false};
    bool                        mWasApplyingOverride{false};
    uint32_t                    mPendingNativeSyncFrames{0};
    bool                        mPendingNativeSyncPushed{false};
    std::optional<bool>         mAppliedThirdPerson;
};

} // namespace playback::core::replay
