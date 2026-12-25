#include "ExportKeyframeApplier.h"

#include "playback/core/replay/ReplaySampleTime.h"
#include "playback/keyframe/CameraTimelineEvaluator.h"
#include "playback/utils/Log.h"

#include <utility>

namespace playback::exporting {

ExportKeyframeApplier::ExportKeyframeApplier(core::replay::Replayer* replay) : mReplay(replay) {}

ExportKeyframeApplier::~ExportKeyframeApplier() { reset(); }

void ExportKeyframeApplier::configure(
    state::editing::model::EditorStateExt const& project,
    std::optional<std::string>                   cameraFallback
) {
    reset();
    if (!mReplay) return;
    if (project.cameras.empty()) {
        log::warn(mReplay->context(), "Export camera timeline skipped: project has no cameras");
        return;
    }
    size_t keyframeCount       = 0;
    size_t personKeyframeCount = 0;
    for (auto const& camera : project.cameras) {
        keyframeCount += camera.keysByTick.size();
        for (auto const& [_, key] : camera.keysByTick) {
            if (key.mode != state::editing::model::CameraKeyframeMode::Interpolated) ++personKeyframeCount;
        }
    }
    auto* session = mReplay;
    mTimeline     = std::make_shared<keyframe::CameraTimelineEvaluator>(
        project,
        std::move(cameraFallback),
        true,
        session->getDimensionTransitionTicks(),
        // Binds the keyframe's subject, then samples it. The render hook refreshes the sleep weight for the frame it
        // actually draws.
        [session](core::replay::ReplaySampleTime const& time, std::string const& subject, bool thirdPerson)
            -> std::optional<keyframe::CameraRenderState> {
            session->setShotSubject(subject);
            auto state = session->sampleRecordedPlayerView(time);
            if (state && thirdPerson) state = session->thirdPersonView(*state);
            return state;
        },
        [session](core::replay::ReplaySampleTime const& time, std::string const& subject)
            -> std::optional<keyframe::CameraRenderState> { return session->sampleEntityAnchor(time, subject); },
        [session](state::editing::model::Vec3 const& anchor, state::editing::model::Vec3 const& target) {
            return session->clipCameraRay(anchor, target);
        }
    );
    keyframe::publishCameraTimeline(keyframe::CameraTimelineSource::Export, mTimeline);
    log::debug(
        mReplay->context(),
        "Export camera pose timeline ready (cameras={}, keyframes={}, personKeyframes={})",
        project.cameras.size(),
        keyframeCount,
        personKeyframeCount
    );
}

void ExportKeyframeApplier::resetSubjectPresentation() {
    if (mReplay && mTimeline) {
        mReplay->setExportCompatCamera(core::model::CameraKeyframeMode::Interpolated, std::nullopt);
        mReplay->setShotSubject(std::nullopt);
    }
}

void ExportKeyframeApplier::reset() {
    if (!mTimeline) return;
    resetSubjectPresentation();
    keyframe::clearCameraTimeline(keyframe::CameraTimelineSource::Export, mTimeline);
    mTimeline.reset();
    if (mReplay && mReplay->isActive()) mReplay->publishCompatSnapshot();
}

} // namespace playback::exporting
