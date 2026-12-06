#pragma once

#include "playback/configuration/Config.h"
#include "playback/core/ui/DisplayMetrics.h"
#include "playback/ports/PlatformHost.h"

#include <map>
#include <optional>
#include <string>

namespace playback::state {

struct TimelineViewPreferences {
    float zoomScale{1.0f};
    float horizontalScroll{};
};

struct EditorLayoutPreferences {
    float                                          detailsWidthRatio{0.235f};
    float                                          timelineHeightRatio{0.26f};
    float                                          videoAspectRatio{16.0f / 9.0f};
    bool                                           cameraPathVisible{true};
    bool                                           infoOverlayVisible{true};
    bool                                           autoPreviewEnabled{true};
    bool                                           compositionGuidesThirds{false};
    bool                                           compositionGuidesCentre{false};
    bool                                           compositionGuidesSafe{false};
    bool                                           snapEnabled{true};
    std::string                                    uiScaleTierName{"auto"};
    core::ui::LayoutPreference                     layoutPreference{core::ui::LayoutPreference::Auto};
    std::optional<ports::InputMode>                simulatedInputMode{};
    bool                                           compactTimelineExpanded{false};
    bool                                           showTouchVirtualJoystick{false};
    bool                                           shortcutKeyframeLensFreeCamera{false};
    float                                          trackListWidthRatio{0.18f};
    std::map<std::string, TimelineViewPreferences> timelineViews;
};

void loadIgnoredCustomPacketsPreference();

void loadRecordingIndicatorPreference();

void saveRecordingIndicatorPreference(configuration::RecordingIndicatorPosition position);

[[nodiscard]] EditorLayoutPreferences loadEditorLayoutPreferences();

void saveEditorLayoutPreferences(EditorLayoutPreferences const& prefs);

void saveEditorLayoutPreferences();

} // namespace playback::state
