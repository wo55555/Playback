#pragma once

#include "playback/configuration/Config.h"
#include "playback/core/ui/DisplayMetrics.h"
#include "playback/ports/PlatformHost.h"

#include <map>
#include <optional>
#include <string>
#include <vector>

namespace playback::ports {

struct TimelineViewPreferences {
    float zoomScale{1.0f};
    float horizontalScroll{};
};

struct PreviewAudioPreferences {
    bool  muted{false};
    float volume{1.0f};
    bool  silentWhilePaused{true};
};

struct ReplayPreferences {
    bool                     disableServerResourcePacks{false};
    std::vector<std::string> ignoredCustomPackets;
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
    std::map<std::string, bool>                    hudVisibility;
    std::optional<PreviewAudioPreferences>         previewAudio;
};

class IPreferencesStore {
public:
    virtual ~IPreferencesStore() = default;

    [[nodiscard]] virtual EditorLayoutPreferences loadEditorLayout()                                     = 0;
    virtual void                                  saveEditorLayout(EditorLayoutPreferences const& prefs) = 0;
    [[nodiscard]] virtual configuration::RecordingIndicatorPosition loadRecordingIndicator()             = 0;
    virtual void saveRecordingIndicator(configuration::RecordingIndicatorPosition position)              = 0;
    [[nodiscard]] virtual ReplayPreferences loadReplayPreferences()                                      = 0;
    virtual void                            saveReplayPreferences(ReplayPreferences const& prefs)        = 0;
};

void                             setPreferencesStore(IPreferencesStore* store) noexcept;
[[nodiscard]] bool               hasPreferencesStore() noexcept;
[[nodiscard]] IPreferencesStore* tryPreferencesStore() noexcept;

} // namespace playback::ports
