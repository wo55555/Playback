#pragma once

#include "playback/core/replay/ReplaySampleTime.h"
#include "playback/core/replay/Replayer.h"
#include "playback/keyframe/CameraRenderState.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/state/editing/models/EditorStateExt.h"

#include <memory>
#include <optional>
#include <string>

namespace playback::exporting {

class ExportKeyframeApplier {
public:
    explicit ExportKeyframeApplier(core::replay::Replayer* replay);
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
    core::replay::Replayer*        mReplay;
    keyframe::CameraTimelineHandle mTimeline;
};

} // namespace playback::exporting
