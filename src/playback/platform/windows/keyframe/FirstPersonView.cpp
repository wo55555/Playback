#include "playback/platform/windows/keyframe/FirstPersonView.h"

#include "playback/core/keyframe/RecordedPlayerView.h"
#include "playback/core/replay/ReplaySampleTime.h"
#include "playback/platform/windows/visuals/ReplayEntityInterpolator.h"

namespace playback::keyframe {

std::optional<core::replay::EntityRenderPose> coreSubjectPose(core::replay::ReplaySampleTime const& time) {
    auto const pose = visuals::sampleReplaySubjectPose(time);
    if (!pose) return std::nullopt;
    return core::replay::EntityRenderPose{
        {pose->position.x, pose->position.y, pose->position.z},
        pose->pitch,
        pose->yaw,
        pose->headYaw,
        pose->bodyYaw,
    };
}

std::optional<CameraRenderState> sampleRecordedPlayerView(core::replay::ReplaySampleTime const& time) {
    if (!time.isValid()) return std::nullopt;
    return core::keyframe::recordedPlayerViewFromSubject(coreSubjectPose(time), visuals::sampleReplaySubjectFov(time));
}

} // namespace playback::keyframe
