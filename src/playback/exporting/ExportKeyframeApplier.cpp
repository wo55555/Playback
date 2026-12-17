#include "ExportKeyframeApplier.h"

#include "playback/core/replay/ReplaySampleTime.h"
#include "playback/keyframe/CameraTimelineEvaluator.h"
#include "playback/ports/PlatformHost.h"

#include <utility>

namespace playback::exporting {

ExportKeyframeApplier::ExportKeyframeApplier(ExportKeyframePorts ports) : mPorts(std::move(ports)) {}

ExportKeyframeApplier::~ExportKeyframeApplier() { reset(); }

void ExportKeyframeApplier::configure(
    state::editing::model::EditorStateExt const& project,
    std::optional<std::string>                   cameraFallback
) {
    reset();
    if (project.cameras.empty()) {
        ports::logWarn("Export camera timeline skipped: project has no cameras");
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
    auto* session                  = mPorts.session;
    auto  dimensionTransitionTicks = session ? session->getDimensionTransitionTicks() : std::vector<int>{};
    auto  sampleRecordedPlayerView = mPorts.sampleRecordedPlayerView;
    mTimeline                      = std::make_shared<keyframe::CameraTimelineEvaluator>(
        project,
        std::move(cameraFallback),
        true,
        std::move(dimensionTransitionTicks),
        // Binds the keyframe's subject, then samples it. The render hook refreshes the sleep weight for the frame it
        // actually draws.
        [session, sampleRecordedPlayerView](
            core::replay::ReplaySampleTime const& time,
            std::string const&                    subject,
            bool                                  thirdPerson
        ) -> std::optional<keyframe::CameraRenderState> {
            if (session) session->setShotSubject(subject);
            auto state = sampleRecordedPlayerView ? sampleRecordedPlayerView(time) : std::nullopt;
            if (state && thirdPerson && session) state = session->thirdPersonView(*state);
            return state;
        },
        [session](core::replay::ReplaySampleTime const& time, std::string const& subject)
            -> std::optional<keyframe::CameraRenderState> {
            return session ? session->sampleEntityAnchor(time, subject) : std::nullopt;
        },
        [session](state::editing::model::Vec3 const& anchor, state::editing::model::Vec3 const& target) {
            return session ? session->clipCameraRay(anchor, target) : target;
        }
    );
    keyframe::publishCameraTimeline(keyframe::CameraTimelineSource::Export, mTimeline);
    ports::logDebug(
        "Export camera pose timeline ready (cameras={}, keyframes={}, personKeyframes={})",
        project.cameras.size(),
        keyframeCount,
        personKeyframeCount
    );
}

void ExportKeyframeApplier::resetSubjectPresentation() {
    if (mPorts.setSubjectHidden) mPorts.setSubjectHidden(false);
    if (mPorts.setSubjectThirdPerson) mPorts.setSubjectThirdPerson(false);
}

void ExportKeyframeApplier::reset() {
    resetSubjectPresentation();
    keyframe::clearCameraTimeline(keyframe::CameraTimelineSource::Export, mTimeline);
    // Person tracks pinned their subjects; the user's choice comes back.
    if (mTimeline && mPorts.session) mPorts.session->setShotSubject(std::nullopt);
    mTimeline.reset();
    if (mPorts.session && mPorts.session->isActive()) mPorts.session->publishCompatSnapshot();
}

} // namespace playback::exporting
