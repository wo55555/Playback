#pragma once

#include "playback/configuration/Config.h"
#include "playback/core/ui/DisplayMetrics.h"
#include "playback/ports/PlatformHost.h"

#include <map>
#include <optional>
#include <string>

namespace playback::ports {

struct TimelineViewPreferences {
    float zoomScale{1.0f};
    float horizontalScroll{};
};

struct EditorLayoutPreferences {
    float                                          detailsWidthRatio{0.215f};
    float                                          timelineHeightRatio{0.281f};
    float                                          videoAspectRatio{16.0f / 9.0f};
    bool                                           cameraPathVisible{true};
    bool                                           infoOverlayVisible{false};
    bool                                           autoPreviewEnabled{true};
    bool                                           compositionGuidesThirds{false};
    bool                                           compositionGuidesCentre{false};
    bool                                           compositionGuidesSafe{false};
    bool                                           snapEnabled{true};
    std::string                                    uiScaleTierName{"auto"};
    core::ui::LayoutPreference                     layoutPreference{core::ui::LayoutPreference::Auto};
    std::optional<InputMode>                       simulatedInputMode{};
    bool                                           compactTimelineExpanded{false};
    bool                                           shortcutKeyframeLensFreeCamera{false};
    float                                          trackListWidthRatio{0.18f};
    std::map<std::string, TimelineViewPreferences> timelineViews;
};

class IPreferencesStore {
public:
    virtual ~IPreferencesStore() = default;

    [[nodiscard]] virtual EditorLayoutPreferences                   loadEditorLayout()                            = 0;
    virtual void                                                    saveEditorLayout(EditorLayoutPreferences const& prefs) = 0;
    [[nodiscard]] virtual configuration::RecordingIndicatorPosition loadRecordingIndicator()                      = 0;
    virtual void                                                    saveRecordingIndicator(configuration::RecordingIndicatorPosition position) = 0;
    virtual void                                                    loadIgnoredCustomPackets()                    = 0;
};

} // namespace playback::ports
