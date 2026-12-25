#pragma once

#include "playback/configuration/Config.h"
#include "playback/core/ui/DisplayMetrics.h"
#include "playback/core/ui/HostTypes.h"
#include "playback/game/PlatformHost.h"

#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace playback::configuration {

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
    float                                          uiScaleFactor{0.0f};
    core::ui::LayoutPreference                     layoutPreference{core::ui::LayoutPreference::Auto};
    std::optional<core::ui::InputMode>             simulatedInputMode{};
    bool                                           compactTimelineExpanded{false};
    bool                                           shortcutKeyframeLensFreeCamera{false};
    float                                          trackListWidthRatio{0.18f};
    std::map<std::string, TimelineViewPreferences> timelineViews;
    std::map<std::string, bool>                    hudVisibility;
    std::optional<PreviewAudioPreferences>         previewAudio;
};

class PreferencesStore {
public:
    explicit PreferencesStore(game::IPlatformHost& host) : mHost(host) {}
    explicit PreferencesStore(game::Context& context) : PreferencesStore(game::host(context)) {}

    [[nodiscard]] EditorLayoutPreferences                   loadEditorLayout();
    void                                                    saveEditorLayout(EditorLayoutPreferences const& prefs);
    [[nodiscard]] configuration::RecordingIndicatorPosition loadRecordingIndicator();
    void                            saveRecordingIndicator(configuration::RecordingIndicatorPosition position);
    [[nodiscard]] ReplayPreferences loadReplayPreferences();
    void                            saveReplayPreferences(ReplayPreferences const& prefs);

private:
    game::IPlatformHost& mHost;
    std::mutex     mMutex;
};
} // namespace playback::configuration
