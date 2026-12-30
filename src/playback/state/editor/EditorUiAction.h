#pragma once

#include "playback/core/ui/CompositionGuides.h"
#include "playback/core/ui/DisplayMetrics.h"
#include "playback/core/ui/HostTypes.h"
#include "playback/exporting/ExportPageModel.h"
#include "playback/state/EditorAction.h"
#include "playback/state/editor/EditorUiState.h"
#include "playback/state/FeedbackState.h"
#include "playback/visuals/ReplayHudVisibility.h"

#include <cstddef>
#include <optional>
#include <string>
#include <variant>

namespace playback::state::editor {

namespace actions {

// Playback & Domain
struct SeekTo {
    int tick{};
};

struct SeekRelative {
    int tickDelta{};
};

struct Undo {
    std::size_t steps{1};
};

struct Redo {
    std::size_t steps{1};
};

struct SubmitDomain {
    state::EditorAction action{};
};

struct SelectCameraByIndex {
    std::size_t index{};
};

// Viewport & View Prefs
struct SetViewportMaximized {
    bool maximized{false};
};

struct ToggleViewportMaximized {};

struct SetCameraPathVisible {
    bool visible{true};
};

struct ToggleCameraPath {};

struct SetInfoOverlayVisible {
    bool visible{true};
};

struct SetAutoPreviewEnabled {
    bool enabled{true};
};

struct SetCompositionGuides {
    core::ui::guides::GuideSet guides{};
};

struct SetSnapEnabled {
    bool enabled{true};
};

struct SetVideoAspectRatio {
    float ratio{16.0f / 9.0f};
};

struct SetDetailsWidthRatio {
    float ratio{0.215f};
    bool  commit{false};
};

struct SetTimelineHeightRatio {
    float ratio{0.281f};
    bool  commit{false};
};

struct SetTimelineViewMetrics {
    float trackListWidthRatio{0.18f};
    float zoomScale{1.0f};
    float horizontalScroll{0.0f};
    bool  commit{false};
};

// Adaptive UI & Tools
struct SetUiScaleTier {
    core::ui::UiScaleTier tier{core::ui::UiScaleTier::Auto};
};

struct SetUiScaleFactor {
    float factor{0.0f};
};

struct SetLayoutPreference {
    core::ui::LayoutPreference preference{core::ui::LayoutPreference::Auto};
};

struct SetSimulatedInputMode {
    std::optional<core::ui::InputMode> mode{};
};

struct SetInspectorDrawerOpen {
    bool open{false};
};

struct SetCompactTimelineExpanded {
    bool expanded{false};
};

struct SetCompactTimelineHidden {
    bool hidden{false};
};

using SetCompactTimelinePinned = SetCompactTimelineHidden;
struct ToggleCompactTimelineHidden {};

struct SetInspectorPage {
    InspectorPage page{InspectorPage::Selection};
};

struct SetTimelineTool {
    TimelineTool tool{TimelineTool::Select};
};

struct SetShortcutKeyframeLensMode {
    ShortcutKeyframeLensMode mode{ShortcutKeyframeLensMode::FreeCamera};
};

// Modals & Native Tick Input
struct OpenSettingsModal {};

struct OpenExportReceiptModal {};

struct OpenCompactMenu {};

struct CloseActiveModal {};

struct OpenTickInput {
    TickInputTarget target{TickInputTarget::Playhead};
    int             currentTick{0};
    int             minTick{0};
    int             maxTick{0};
};

struct UpdateTickInputDraft {
    int draftTick{0};
};

struct ConfirmTickInput {};

struct CancelTickInput {};

// Export & Range
struct OpenExportDialog {};

struct OpenExportSingleClip {
    std::string clipId;
};

struct OpenExportScene {
    std::string sceneId;
};

struct SetExportRange {
    std::optional<int> startTick;
    std::optional<int> endTick;
};

struct MarkExportPoint {
    bool isStart{true};
    int  tick{0};
};

struct ClearExportRange {};

struct SyncExportState {
    std::optional<int>         startTick;
    std::optional<int>         endTick;
    int                        fps{60};
    exporting::ExportReadiness readiness{};
};

// HUD & Preview Audio
struct SetHudElementShown {
    visuals::HudElement element{visuals::HudElement::Chat};
    bool                shown{true};
};

struct SetPreviewAudioMuted {
    bool muted{false};
};

struct SetPreviewAudioVolume {
    float volume{1.0f};
    bool  commit{false};
};

struct SetPreviewSilentWhilePaused {
    bool silent{true};
};

// Camera & Orbit
struct AdjustThirdPersonOrbit {
    float deltaYaw{0.0f};
    float deltaPitch{0.0f};
    float deltaDistance{0.0f};
};

struct ResetThirdPersonOrbit {};

struct AdjustFreeCamera {
    float forward{0.0f};
    float right{0.0f};
    float up{0.0f};
    float deltaYaw{0.0f};
    float deltaPitch{0.0f};
    float deltaRoll{0.0f};
    bool  resetRoll{false};
};

// Timeline & Clips & Selection
struct DeleteSelection {};

struct AddKeyframeAtPlayhead {};

struct AddCameraKeyframeAtPlayhead {};

struct SelectAllKeyframes {};

struct CopySelection {};

struct PasteAtPlayhead {};

struct AddMarkerAtPlayhead {};

struct SplitClipAtPlayhead {};

struct TrimClipAtPlayhead {
    bool trimIn{true};
};

struct ToggleSelectedClipExport {
    // Tick under the playhead the user sees. Negative means the domain playhead
    // (no pending drag-seek). Callers that know the timeline's pending tick pass it.
    int tick{-1};
};

struct ZoomTimelineIn {};

struct ZoomTimelineOut {};

struct ResetTimelineZoom {};

struct SyncTimelineCapabilities {
    TimelineCapabilities capabilities{};
};

// Inspector Focus
struct ShowSelectionInspector {};

struct FocusCameraKeyframe {
    std::string cameraId;
    int         tick{0};
};

struct FocusSpeedKeyframe {
    int tick{0};
};

struct FocusFreezeKeyframe {
    int tick{0};
};

struct FocusTimelapseKeyframe {
    int tick{0};
};

struct FocusTimeOfDayKeyframe {
    int tick{0};
};

struct FocusWeatherKeyframe {
    int tick{0};
};

// Feedback
struct ShowToast {
    std::string             message;
    float                   durationSeconds{1.8f};
    feedback::ToastSeverity severity{feedback::ToastSeverity::Info};
};

struct ClearToast {};

struct ShowError {
    std::string title;
    std::string message;
};

struct DismissError {};

} // namespace actions

using EditorUiAction = std::variant<
    actions::SeekTo,
    actions::SeekRelative,
    actions::Undo,
    actions::Redo,
    actions::SubmitDomain,
    actions::SelectCameraByIndex,
    actions::SetViewportMaximized,
    actions::ToggleViewportMaximized,
    actions::SetCameraPathVisible,
    actions::ToggleCameraPath,
    actions::SetInfoOverlayVisible,
    actions::SetAutoPreviewEnabled,
    actions::SetCompositionGuides,
    actions::SetSnapEnabled,
    actions::SetVideoAspectRatio,
    actions::SetDetailsWidthRatio,
    actions::SetTimelineHeightRatio,
    actions::SetTimelineViewMetrics,
    actions::SetUiScaleTier,
    actions::SetUiScaleFactor,
    actions::SetLayoutPreference,
    actions::SetSimulatedInputMode,
    actions::SetInspectorDrawerOpen,
    actions::SetCompactTimelineExpanded,
    actions::SetCompactTimelineHidden,
    actions::ToggleCompactTimelineHidden,
    actions::SetInspectorPage,
    actions::SetTimelineTool,
    actions::SetShortcutKeyframeLensMode,
    actions::OpenSettingsModal,
    actions::OpenExportReceiptModal,
    actions::OpenCompactMenu,
    actions::CloseActiveModal,
    actions::OpenTickInput,
    actions::UpdateTickInputDraft,
    actions::ConfirmTickInput,
    actions::CancelTickInput,
    actions::OpenExportDialog,
    actions::OpenExportSingleClip,
    actions::OpenExportScene,
    actions::SetExportRange,
    actions::MarkExportPoint,
    actions::ClearExportRange,
    actions::SyncExportState,
    actions::SetHudElementShown,
    actions::SetPreviewAudioMuted,
    actions::SetPreviewAudioVolume,
    actions::SetPreviewSilentWhilePaused,
    actions::AdjustThirdPersonOrbit,
    actions::ResetThirdPersonOrbit,
    actions::AdjustFreeCamera,
    actions::DeleteSelection,
    actions::AddKeyframeAtPlayhead,
    actions::AddCameraKeyframeAtPlayhead,
    actions::SelectAllKeyframes,
    actions::CopySelection,
    actions::PasteAtPlayhead,
    actions::AddMarkerAtPlayhead,
    actions::SplitClipAtPlayhead,
    actions::TrimClipAtPlayhead,
    actions::ToggleSelectedClipExport,
    actions::ZoomTimelineIn,
    actions::ZoomTimelineOut,
    actions::ResetTimelineZoom,
    actions::SyncTimelineCapabilities,
    actions::ShowSelectionInspector,
    actions::FocusCameraKeyframe,
    actions::FocusSpeedKeyframe,
    actions::FocusFreezeKeyframe,
    actions::FocusTimelapseKeyframe,
    actions::FocusTimeOfDayKeyframe,
    actions::FocusWeatherKeyframe,
    actions::ShowToast,
    actions::ClearToast,
    actions::ShowError,
    actions::DismissError>;

} // namespace playback::state::editor
