#pragma once

#include "playback/core/replay/ReplaySampleTime.h"
#include "playback/keyframe/CameraRenderState.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/ports/IReplaySession.h"
#include "playback/state/editing/models/EditorStateExt.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace playback::exporting {

struct ExportKeyframePorts {
    ports::IReplaySession* session{nullptr};
    // Recorded-player eye view. Empty skips person-track sampling.
    std::function<std::optional<keyframe::CameraRenderState>(core::replay::ReplaySampleTime const&)>
        sampleRecordedPlayerView;
    // Export-reason subject hide and third-person follow. Empty callbacks are skipped.
    std::function<void(bool)> setSubjectHidden;
    std::function<void(bool)> setSubjectThirdPerson;
};

class ExportKeyframeApplier {
public:
    explicit ExportKeyframeApplier(ExportKeyframePorts ports);
    ~ExportKeyframeApplier();

    ExportKeyframeApplier()                                        = delete;
    ExportKeyframeApplier(ExportKeyframeApplier const&)            = delete;
    ExportKeyframeApplier& operator=(ExportKeyframeApplier const&) = delete;

    void configure(
        state::editing::model::EditorStateExt const& project,
        std::optional<std::string>                   cameraFallback = std::nullopt
    );
    void resetSubjectPresentation();
    void reset();

private:
    ExportKeyframePorts            mPorts;
    keyframe::CameraTimelineHandle mTimeline;
};

} // namespace playback::exporting
