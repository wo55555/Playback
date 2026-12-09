#pragma once

#include "playback/app/PlaybackUiHost.h"
#include "playback/core/ui/DisplayMetrics.h"
#include "playback/core/ui/FloatingPillModel.h"

#include <string>
#include <vector>

namespace playback::core::recording {
class RecordingEngine;
}

namespace playback::core::replay {
class ReplayEngine;
}

namespace playback::state {
class EditorController;
}

namespace playback::state::recording {
class RecordingViewModel;
}

namespace playback::platform::android {

[[nodiscard]] std::string localizedHudLabel(char const* key, char const* fallback);

void drawFloatingGlassPill(
    int                                   surfaceW,
    int                                   surfaceH,
    float                                 dpiScale,
    bool                                  recording,
    int                                   recordedTicks,
    bool                                  inWorld,
    core::ui::FloatingPillState&          pill,
    core::recording::RecordingEngine&     recordingEngine,
    core::replay::ReplayEngine&           replaySession,
    state::EditorController&              controller,
    state::recording::RecordingViewModel& recordingVm
);

void drawReplayWorldTransitionToast(int surfaceW, int surfaceH, float dpiScale, std::string const& banner);

[[nodiscard]] std::vector<core::ui::RectF>
collectOverlayHitRects(app::ActiveUiSurface active, app::PlaybackUiHost const& uiHost);

} // namespace playback::platform::android
