#pragma once

#include "playback/core/ui/CompositionGuides.h"
#include "playback/core/ui/DisplayMetrics.h"
#include "playback/exporting/ExportPageModel.h"
#include "playback/exporting/ExportTypes.h"
#include "playback/ports/IPreferencesStore.h"
#include "playback/ports/PlatformHost.h"
#include "playback/state/EditorState.h"
#include "playback/state/editing/models/SelectionModel.h"
#include "playback/state/feedback/FeedbackState.h"
#include "playback/visuals/ReplayHudVisibility.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>

namespace playback::state::editor {

enum class EditorWorkspaceMode : std::uint8_t { Edit, Render };

enum class InspectorPage : std::uint8_t { Selection, World, Export, Settings };

enum class TimelineTool : std::uint8_t { Select, BoxSelect, Razor, Pen };

enum class ShortcutKeyframeLensMode : std::uint8_t { FreeCamera, MatchPreview };

enum class EditorModal : std::uint8_t { None, Export, ExportReceipt, Settings, CompactMenu };

enum class TickInputTarget : std::uint8_t { Playhead, ExportIn, ExportOut };

struct TickInputState {
    bool            open{false};
    TickInputTarget target{TickInputTarget::Playhead};
    int             draftTick{0};
    int             originTick{0};
    int             minTick{0};
    int             maxTick{0};

    [[nodiscard]] bool operator==(TickInputState const&) const = default;
};

struct PreviewAudioUiState {
    bool  muted{false};
    float volume{1.0f};
    bool  silentWhilePaused{true};

    [[nodiscard]] bool operator==(PreviewAudioUiState const&) const = default;
};

struct ExportUiState {
    std::optional<int>         startTick;
    std::optional<int>         endTick;
    int                        fps{60};
    exporting::ExportReadiness readiness{};
    bool                       hasLastCompletedExport{false};
    exporting::ExportStatus    lastCompletedExport{};
};

struct InspectorFocusRequest {
    enum class Target : std::uint8_t {
        None,
        CameraKeyframe,
        SpeedKeyframe,
        FreezeKeyframe,
        TimelapseKeyframe,
        TimeOfDayKeyframe,
        WeatherKeyframe,
    };

    std::uint64_t seq{0};
    Target        target{Target::None};
    std::string   cameraId;
    int           tick{0};

    [[nodiscard]] bool operator==(InspectorFocusRequest const&) const = default;
};

struct ExportPresetRequest {
    enum class Kind : std::uint8_t { None, Default, SingleClip, Scene };

    std::uint64_t seq{0};
    Kind          kind{Kind::None};
    std::string   targetId;

    [[nodiscard]] bool operator==(ExportPresetRequest const&) const = default;
};

struct TimelineIntent {
    enum class Kind : std::uint8_t {
        None,
        SeekTo,
        SeekRelative,
        DeleteSelection,
        AddKeyframeAtPlayhead,
        AddCameraKeyframeAtPlayhead,
        SelectAllKeyframes,
        CopySelection,
        PasteAtPlayhead,
        AddMarkerAtPlayhead,
        SplitClipAtPlayhead,
        TrimClipInAtPlayhead,
        TrimClipOutAtPlayhead,
        ZoomIn,
        ZoomOut,
        ResetZoom,
    };

    std::uint64_t seq{0};
    Kind          kind{Kind::None};
    int           tickArg{0};

    [[nodiscard]] bool operator==(TimelineIntent const&) const = default;
};

struct TimelineCapabilities {
    std::string addCameraKeyframeBlockedReason;
    bool        canSplitClipAtPlayhead{false};
    bool        canTrimClipInAtPlayhead{false};
    bool        canTrimClipOutAtPlayhead{false};

    [[nodiscard]] bool operator==(TimelineCapabilities const&) const = default;
};

struct EditorUiState {
    state::EditorState                                       domain{};
    state::editing::model::SelectionModel                    selection{};
    EditorWorkspaceMode                                      mode{EditorWorkspaceMode::Edit};
    InspectorPage                                            inspectorPage{InspectorPage::Selection};
    EditorModal                                              activeModal{EditorModal::None};
    TickInputState                                           tickInput{};
    TimelineTool                                             timelineTool{TimelineTool::Select};
    ShortcutKeyframeLensMode                                 shortcutKeyframeLensMode{ShortcutKeyframeLensMode::FreeCamera};
    bool                                                     viewportMaximized{false};
    bool                                                     cameraPathVisible{true};
    bool                                                     infoOverlayVisible{false};
    bool                                                     autoPreviewEnabled{true};
    bool                                                     snapEnabled{true};
    core::ui::guides::GuideSet                               compositionGuides{};
    float                                                    detailsWidthRatio{0.215f};
    float                                                    timelineHeightRatio{0.281f};
    float                                                    trackListWidthRatio{0.18f};
    float                                                    timelineZoomScale{1.0f};
    float                                                    timelineHorizontalScroll{0.0f};
    float                                                    videoAspectRatio{16.0f / 9.0f};
    core::ui::UiScaleTier                                    uiScaleTier{core::ui::UiScaleTier::Auto};
    core::ui::LayoutPreference                               layoutPreference{core::ui::LayoutPreference::Auto};
    std::optional<ports::InputMode>                          simulatedInputMode{};
    bool                                                     inspectorDrawerOpen{false};
    bool                                                     compactTimelineExpanded{false};
    bool                                                     compactTimelinePinned{false};
    bool                                                     thirdPersonOrbitModeActive{false};
    std::array<bool, visuals::HudElementCount>               hudElementsShown{true, true, true, true, true, true, true, true};
    PreviewAudioUiState                                      previewAudio{};
    ExportUiState                                            exportUi{};
    TimelineCapabilities                                     timelineCapabilities{};
    feedback::FeedbackState                                  feedback{};
    InspectorFocusRequest                                    focusRequest{};
    ExportPresetRequest                                      exportPresetRequest{};
    TimelineIntent                                           lastTimelineIntent{};
    std::string                                              activeReplayPath;
    std::map<std::string, ports::TimelineViewPreferences>    timelineViewPreferences;

    [[nodiscard]] bool isHudElementShown(visuals::HudElement element) const noexcept {
        auto const index = static_cast<std::size_t>(element);
        return index < hudElementsShown.size() ? hudElementsShown[index] : true;
    }

    [[nodiscard]] std::shared_ptr<state::editing::model::EditorStateExt const> project() const noexcept {
        return domain.project;
    }
};

} // namespace playback::state::editor
