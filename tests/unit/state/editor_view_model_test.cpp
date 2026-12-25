#include "playback/state/editor/EditorViewModel.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "fakes/FakeGame.h"
#include "playback/configuration/PreferencesStore.h"
#include "playback/core/ui/CompositionGuides.h"
#include "playback/core/ui/DisplayMetrics.h"
#include "testing/builders/test_data_builders.h"
#include "testing/test_framework.h"

namespace playback::state::editor {
namespace {

using playback::core::ui::LayoutPreference;
using playback::core::ui::UiScaleTier;
using playback::core::ui::guides::GuideSet;
using playback::exporting::ExportState;
using playback::core::ui::InputMode;
using playback::configuration::TimelineViewPreferences;
using playback::state::EditorAction;
using playback::state::EditorActionType;
using playback::state::EditorHistoryEvent;
using playback::state::EditorHistoryEventKind;
using playback::state::EditorState;
using playback::state::editing::model::CameraEntity;
using playback::state::editing::model::Clip;
using playback::state::editing::model::EditorStateExt;
using playback::state::editing::model::SelectedCamera;
using playback::testing::builders::makeSampleEditorState;
using playback::visuals::HudElement;

class EditorViewModelTest : public ::testing::Test {
protected:
    static std::shared_ptr<EditorStateExt> makeProject(std::string projectPath) {
        auto base         = makeSampleEditorState(200, 0.0).project;
        auto proj         = std::make_shared<EditorStateExt>(*base);
        proj->projectPath = std::move(projectPath);

        CameraEntity cam0;
        cam0.id   = "cam_0";
        cam0.name = "Main Cam";
        Clip clip0;
        clip0.id            = "clip_0";
        clip0.inTick        = 0;
        clip0.outTick       = 100;
        clip0.exportEnabled = true;
        cam0.clips.push_back(clip0);

        CameraEntity cam1;
        cam1.id   = "cam_1";
        cam1.name = "Side Cam";
        Clip clip1;
        clip1.id            = "clip_1";
        clip1.inTick        = 100;
        clip1.outTick       = 200;
        clip1.exportEnabled = false;
        cam1.clips.push_back(clip1);

        proj->cameras.push_back(std::move(cam0));
        proj->cameras.push_back(std::move(cam1));
        proj->totalTicks = 200;
        return proj;
    }

    static EditorState makeDomainState(std::string projectPath, int currentTick = 50) {
        EditorState domain = makeSampleEditorState(200, currentTick);
        domain.project     = makeProject(std::move(projectPath));
        return domain;
    }

    void seedLayout(configuration::EditorLayoutPreferences const& layout) {
        prefs_.saveEditorLayout(layout);
        game::fake::clearTrace(*context_);
    }

    auto saves() const { return std::ranges::count(game::fake::traceSnapshot(*context_), "writePreference"); }

    game::fake::ScopedFakeContext context_;
    configuration::PreferencesStore prefs_{*context_};
    std::vector<EditorAction> emitted_domain_;
    EditorViewModel vm_{&prefs_, &*context_, [this](EditorAction act) { emitted_domain_.push_back(std::move(act)); }};
};

TEST_F(EditorViewModelTest, InitializeLoadsPreferencesAndQueriesRuntimeState) {
    configuration::EditorLayoutPreferences layout;
    layout.detailsWidthRatio              = 0.30f;
    layout.timelineHeightRatio            = 0.35f;
    layout.videoAspectRatio               = 21.0f / 9.0f;
    layout.cameraPathVisible              = false;
    layout.infoOverlayVisible             = false;
    layout.autoPreviewEnabled             = false;
    layout.compositionGuidesThirds        = true;
    layout.compositionGuidesCentre        = true;
    layout.compositionGuidesSafe          = false;
    layout.snapEnabled                    = false;
    layout.uiScaleTierName                = "large";
    layout.layoutPreference               = LayoutPreference::ForceCompactTouch;
    layout.simulatedInputMode             = InputMode::Touch;
    layout.compactTimelineExpanded        = true;
    layout.shortcutKeyframeLensFreeCamera = false;
    layout.trackListWidthRatio            = 0.24f;
    layout.timelineViews.emplace("replays/one.playback", TimelineViewPreferences{3.5f, 120.0f});
    seedLayout(layout);

    std::vector<UiScaleTier>              scaleCalls;
    std::vector<LayoutPreference>         layoutCalls;
    std::vector<std::optional<InputMode>> inputCalls;

    EditorViewModel::RuntimeCallbacks callbacks;
    callbacks.onUiScaleTierChanged        = [&](UiScaleTier tier) { scaleCalls.push_back(tier); };
    callbacks.onLayoutPreferenceChanged   = [&](LayoutPreference pref) { layoutCalls.push_back(pref); };
    callbacks.onSimulatedInputModeChanged = [&](std::optional<InputMode> mode) { inputCalls.push_back(mode); };
    callbacks.queryHudElementShown        = [](HudElement el) { return el != HudElement::Scoreboard; };
    callbacks.queryPreviewAudio           = []() { return PreviewAudioUiState{true, 0.45f, false}; };
    vm_.setRuntimeCallbacks(std::move(callbacks));

    vm_.initialize();

    EXPECT_EQ(std::ranges::count(game::fake::traceSnapshot(*context_), "readPreference"), 1);
    EXPECT_NEAR(vm_.uiState().detailsWidthRatio, 0.30f, 1e-4f);
    EXPECT_NEAR(vm_.uiState().timelineHeightRatio, 0.35f, 1e-4f);
    EXPECT_NEAR(vm_.uiState().videoAspectRatio, 21.0f / 9.0f, 1e-4f);
    EXPECT_FALSE(vm_.uiState().cameraPathVisible);
    EXPECT_FALSE(vm_.uiState().infoOverlayVisible);
    EXPECT_FALSE(vm_.uiState().autoPreviewEnabled);
    EXPECT_TRUE(vm_.uiState().compositionGuides.thirds);
    EXPECT_TRUE(vm_.uiState().compositionGuides.centre);
    EXPECT_FALSE(vm_.uiState().compositionGuides.safe);
    EXPECT_FALSE(vm_.uiState().snapEnabled);
    EXPECT_EQ(vm_.uiState().uiScaleTier, UiScaleTier::Large);
    EXPECT_EQ(vm_.uiState().layoutPreference, LayoutPreference::ForceCompactTouch);
    EXPECT_EQ(vm_.uiState().simulatedInputMode, InputMode::Touch);
    EXPECT_TRUE(vm_.uiState().compactTimelineExpanded);
    EXPECT_EQ(vm_.uiState().shortcutKeyframeLensMode, ShortcutKeyframeLensMode::MatchPreview);
    EXPECT_NEAR(vm_.uiState().trackListWidthRatio, 0.24f, 1e-4f);
    ASSERT_EQ(scaleCalls.size(), 1u);
    EXPECT_EQ(scaleCalls.back(), UiScaleTier::Large);
    ASSERT_EQ(layoutCalls.size(), 1u);
    EXPECT_EQ(layoutCalls.back(), LayoutPreference::ForceCompactTouch);
    ASSERT_EQ(inputCalls.size(), 1u);
    EXPECT_EQ(inputCalls.back(), InputMode::Touch);
    EXPECT_FALSE(vm_.uiState().isHudElementShown(HudElement::Scoreboard));
    EXPECT_TRUE(vm_.uiState().isHudElementShown(HudElement::Hotbar));
    EXPECT_TRUE(vm_.uiState().previewAudio.muted);
    EXPECT_NEAR(vm_.uiState().previewAudio.volume, 0.45f, 1e-4f);
    EXPECT_FALSE(vm_.uiState().previewAudio.silentWhilePaused);
}

TEST_F(EditorViewModelTest, PreferenceBackedUiActionsPersistOnlyWhenCommitted) {
    std::vector<UiScaleTier>              scaleCalls;
    std::vector<LayoutPreference>         layoutCalls;
    std::vector<std::optional<InputMode>> inputCalls;

    EditorViewModel::RuntimeCallbacks callbacks;
    callbacks.onUiScaleTierChanged        = [&](UiScaleTier tier) { scaleCalls.push_back(tier); };
    callbacks.onLayoutPreferenceChanged   = [&](LayoutPreference pref) { layoutCalls.push_back(pref); };
    callbacks.onSimulatedInputModeChanged = [&](std::optional<InputMode> mode) { inputCalls.push_back(mode); };
    vm_.setRuntimeCallbacks(std::move(callbacks));
    configuration::EditorLayoutPreferences layout;
    layout.simulatedInputMode = InputMode::Touch;
    seedLayout(layout);
    vm_.initialize();

    vm_.dispatch(actions::SetDetailsWidthRatio{0.28f, false});
    EXPECT_NEAR(vm_.uiState().detailsWidthRatio, 0.28f, 1e-4f);
    EXPECT_EQ(saves(), 0);

    vm_.dispatch(actions::SetDetailsWidthRatio{0.32f, true});
    EXPECT_NEAR(vm_.uiState().detailsWidthRatio, 0.32f, 1e-4f);
    EXPECT_EQ(saves(), 1);
    EXPECT_NEAR(prefs_.loadEditorLayout().detailsWidthRatio, 0.32f, 1e-4f);

    vm_.dispatch(actions::ToggleCameraPath{});
    EXPECT_FALSE(vm_.uiState().cameraPathVisible);
    EXPECT_EQ(saves(), 2);
    EXPECT_FALSE(prefs_.loadEditorLayout().cameraPathVisible);

    vm_.dispatch(actions::SetUiScaleTier{UiScaleTier::Huge});
    EXPECT_EQ(vm_.uiState().uiScaleTier, UiScaleTier::Huge);
    EXPECT_EQ(scaleCalls.back(), UiScaleTier::Huge);
    EXPECT_EQ(saves(), 3);
    EXPECT_EQ(prefs_.loadEditorLayout().uiScaleTierName, "huge");

    vm_.dispatch(actions::SetLayoutPreference{LayoutPreference::ForceDesktop});
    EXPECT_EQ(layoutCalls.back(), LayoutPreference::ForceDesktop);
    EXPECT_EQ(saves(), 4);

    vm_.dispatch(actions::SetSimulatedInputMode{std::nullopt});
    EXPECT_FALSE(vm_.uiState().simulatedInputMode.has_value());
    EXPECT_FALSE(inputCalls.back().has_value());
    EXPECT_EQ(saves(), 5);

    vm_.dispatch(actions::SetShortcutKeyframeLensMode{ShortcutKeyframeLensMode::FreeCamera});
    EXPECT_EQ(saves(), 6);
    EXPECT_TRUE(prefs_.loadEditorLayout().shortcutKeyframeLensFreeCamera);

    vm_.dispatch(
        actions::SetCompositionGuides{
            GuideSet{false, false, true}
    }
    );
    EXPECT_EQ(saves(), 7);
    EXPECT_TRUE(prefs_.loadEditorLayout().compositionGuidesSafe);
    EXPECT_FALSE(prefs_.loadEditorLayout().compositionGuidesThirds);
}

TEST_F(EditorViewModelTest, SyncDomainStateUpdatesWorkspaceModeOrbitAndPerReplayViewMetrics) {
    configuration::EditorLayoutPreferences layout;
    layout.timelineViews.emplace("replays/one.playback", TimelineViewPreferences{4.0f, 85.0f});
    seedLayout(layout);
    vm_.initialize();

    EditorState domain             = makeDomainState("replays/one.playback", 0);
    domain.followingRecordedPlayer = true;
    domain.followThirdPerson       = true;

    vm_.syncDomainState(domain, 0.016f);
    EXPECT_EQ(vm_.uiState().mode, EditorWorkspaceMode::Edit);
    EXPECT_TRUE(vm_.uiState().thirdPersonOrbitModeActive);
    EXPECT_EQ(vm_.uiState().activeReplayPath, "replays/one.playback");
    EXPECT_NEAR(vm_.uiState().timelineZoomScale, 4.0f, 1e-4f);
    EXPECT_NEAR(vm_.uiState().timelineHorizontalScroll, 85.0f, 1e-4f);

    // Mutate selection and timeline view metrics, then switch to another replay.
    vm_.selection().select(SelectedCamera{"cam_0"});
    EXPECT_TRUE(vm_.selection().hasSelection());
    vm_.dispatch(actions::SetTimelineViewMetrics{0.21f, 6.0f, 240.0f, false});
    EXPECT_NEAR(vm_.uiState().timelineZoomScale, 6.0f, 1e-4f);
    EXPECT_NEAR(vm_.uiState().timelineHorizontalScroll, 240.0f, 1e-4f);

    domain.project = makeProject("replays/two.playback");
    vm_.syncDomainState(domain, 0.016f);
    EXPECT_EQ(vm_.uiState().activeReplayPath, "replays/two.playback");
    EXPECT_FALSE(vm_.selection().hasSelection());
    EXPECT_NEAR(vm_.uiState().timelineZoomScale, 1.0f, 1e-4f);
    EXPECT_NEAR(vm_.uiState().timelineHorizontalScroll, 0.0f, 1e-4f);

    // Returning to replay one restores the updated view metrics.
    domain.project = makeProject("replays/one.playback");
    vm_.syncDomainState(domain, 0.016f);
    EXPECT_NEAR(vm_.uiState().timelineZoomScale, 6.0f, 1e-4f);
    EXPECT_NEAR(vm_.uiState().timelineHorizontalScroll, 240.0f, 1e-4f);

    // Active export switches mode to Render and disables thirdPersonOrbitModeActive.
    domain.exportStatus.state = ExportState::Running;
    vm_.syncDomainState(domain, 0.016f);
    EXPECT_EQ(vm_.uiState().mode, EditorWorkspaceMode::Render);
    EXPECT_FALSE(vm_.uiState().thirdPersonOrbitModeActive);
}

TEST_F(EditorViewModelTest, SyncDomainStateDisplaysHistoryToastAndExportErrorOnce) {
    EditorViewModel::RuntimeCallbacks callbacks;
    callbacks.formatHistoryToast = [](EditorHistoryEvent const& ev) { return std::string("Hist:") + ev.label; };
    vm_.setRuntimeCallbacks(std::move(callbacks));
    vm_.initialize();

    EditorState domain  = makeDomainState("replays/one.playback");
    domain.historyEvent = EditorHistoryEvent{1, EditorHistoryEventKind::Undo, "Move Key", 1};
    vm_.syncDomainState(domain, 0.1f);
    EXPECT_TRUE(vm_.uiState().feedback.toast.visible);
    EXPECT_EQ(vm_.uiState().feedback.toast.message, "Hist:Move Key");

    vm_.syncDomainState(domain, 2.0f);
    EXPECT_FALSE(vm_.uiState().feedback.toast.visible);

    domain.exportStatus.state   = ExportState::Faulted;
    domain.exportStatus.message = "Encoder crashed";
    vm_.syncDomainState(domain, 0.016f);
    EXPECT_EQ(vm_.uiState().mode, EditorWorkspaceMode::Edit);
    EXPECT_TRUE(vm_.uiState().feedback.error.open);
    EXPECT_EQ(vm_.uiState().feedback.error.message, "Encoder crashed");

    // Dismissing stays dismissed across subsequent syncs in the same Faulted state.
    vm_.dispatch(actions::DismissError{});
    EXPECT_FALSE(vm_.uiState().feedback.error.open);
    vm_.syncDomainState(domain, 0.016f);
    EXPECT_FALSE(vm_.uiState().feedback.error.open);

    // A later fault with no message and no error code still opens the dialog.
    domain.exportStatus.state = ExportState::Idle;
    domain.exportStatus.message.clear();
    domain.exportStatus.error = playback::exporting::ExportError::None;
    vm_.syncDomainState(domain, 0.016f);
    domain.exportStatus.state = ExportState::Faulted;
    vm_.syncDomainState(domain, 0.016f);
    EXPECT_TRUE(vm_.uiState().feedback.error.open);
    EXPECT_TRUE(vm_.uiState().feedback.error.message.empty());
}

TEST_F(EditorViewModelTest, ResetSessionSavesPreferencesAndClearsTransientState) {
    vm_.initialize();
    EditorState domain = makeDomainState("replays/one.playback");
    vm_.syncDomainState(domain, 0.016f);

    vm_.dispatch(actions::SetViewportMaximized{true});
    vm_.dispatch(actions::SetInspectorDrawerOpen{true});
    vm_.selection().select(SelectedCamera{"cam_0"});

    auto const savesBeforeReset = saves();
    vm_.resetSession();

    EXPECT_EQ(saves(), savesBeforeReset + 1);
    EXPECT_TRUE(vm_.uiState().activeReplayPath.empty());
    EXPECT_FALSE(vm_.selection().hasSelection());
    EXPECT_FALSE(vm_.uiState().viewportMaximized);
    EXPECT_FALSE(vm_.uiState().inspectorDrawerOpen);
    EXPECT_FALSE(vm_.uiState().thirdPersonOrbitModeActive);
    EXPECT_EQ(vm_.uiState().mode, EditorWorkspaceMode::Edit);
    EXPECT_FALSE(vm_.uiState().feedback.toast.visible);
    EXPECT_FALSE(vm_.uiState().feedback.error.open);
}

TEST_F(EditorViewModelTest, GatesEveryExportPresetBeforeChangingUiOrConsumingSequenceNumbers) {
    vm_.initialize();
    auto domain                     = makeDomainState("replays/test.playback");
    domain.capabilities.videoExport = true;
    vm_.syncDomainState(domain, 0.0f);
    vm_.dispatch(actions::OpenExportScene{"previous_scene"});
    ASSERT_EQ(vm_.uiState().exportPresetRequest.seq, 1ULL);

    auto check = [&](ExportState state, bool allowed, char const* scenario) {
        SCOPED_TRACE(scenario);
        domain.exportStatus.state = state;
        vm_.syncDomainState(domain, 0.0f);
        EXPECT_EQ(canOpenExport(vm_.uiState()), allowed);
        EXPECT_EQ(vm_.canOpenExport(), allowed);

        auto dispatch = [&](EditorUiAction const& action, char const* preset) {
            SCOPED_TRACE(preset);
            vm_.dispatch(actions::OpenSettingsModal{});
            vm_.dispatch(actions::SetInspectorDrawerOpen{true});
            vm_.dispatch(actions::OpenTickInput{TickInputTarget::Playhead, 40, 0, 200});
            auto const previous = vm_.uiState().exportPresetRequest;

            vm_.dispatch(action);
            auto const& ui = vm_.uiState();
            if (allowed) {
                EXPECT_EQ(ui.activeModal, EditorModal::Export);
                EXPECT_FALSE(ui.inspectorDrawerOpen);
                EXPECT_FALSE(ui.tickInput.open);
                EXPECT_EQ(ui.exportPresetRequest.seq, previous.seq + 1);
            } else {
                EXPECT_EQ(ui.activeModal, EditorModal::Settings);
                EXPECT_TRUE(ui.inspectorDrawerOpen);
                EXPECT_TRUE(ui.tickInput.open);
                EXPECT_EQ(ui.exportPresetRequest, previous);
            }
        };
        dispatch(actions::OpenExportDialog{}, "dialog");
        dispatch(actions::OpenExportSingleClip{"clip_0"}, "single clip");
        dispatch(actions::OpenExportScene{"scene_2"}, "scene");
    };

    check(ExportState::Preparing, false, "preparing");
    check(ExportState::Running, false, "running");
    check(ExportState::Paused, false, "paused");
    check(ExportState::Finalizing, false, "finalizing");
    check(ExportState::Cancelling, false, "cancelling");
    check(ExportState::Completed, true, "completed");
    check(ExportState::Cancelled, true, "cancelled");
    check(ExportState::Faulted, true, "faulted");

    domain.capabilities.videoExport = false;
    check(ExportState::Idle, false, "video export unsupported");
    domain.capabilities.videoExport = true;
    domain.totalTicks               = 0;
    check(ExportState::Idle, false, "empty replay");
    domain.totalTicks = 1;
    check(ExportState::Idle, true, "idle with one tick");
}

TEST_F(EditorViewModelTest, DispatchesExportPresetAndInspectorFocusRequests) {
    vm_.initialize();
    auto domain                     = makeDomainState("replays/test.playback");
    domain.capabilities.videoExport = true;
    vm_.syncDomainState(domain, 0.0f);

    auto const initialPage = vm_.uiState().inspectorPage;
    vm_.dispatch(actions::SetInspectorDrawerOpen{true});
    EXPECT_TRUE(vm_.uiState().inspectorDrawerOpen);

    vm_.dispatch(actions::OpenExportDialog{});
    EXPECT_EQ(vm_.uiState().activeModal, EditorModal::Export);
    EXPECT_FALSE(vm_.uiState().inspectorDrawerOpen);
    EXPECT_EQ(vm_.uiState().inspectorPage, initialPage);
    EXPECT_EQ(vm_.uiState().exportPresetRequest.kind, ExportPresetRequest::Kind::Default);
    EXPECT_EQ(vm_.uiState().exportPresetRequest.seq, 1ULL);

    vm_.dispatch(actions::CloseActiveModal{});
    vm_.dispatch(actions::SetInspectorDrawerOpen{true});
    vm_.dispatch(actions::OpenExportSingleClip{"clip_0"});
    EXPECT_EQ(vm_.uiState().activeModal, EditorModal::Export);
    EXPECT_FALSE(vm_.uiState().inspectorDrawerOpen);
    EXPECT_EQ(vm_.uiState().inspectorPage, initialPage);
    EXPECT_EQ(vm_.uiState().exportPresetRequest.kind, ExportPresetRequest::Kind::SingleClip);
    EXPECT_EQ(vm_.uiState().exportPresetRequest.targetId, "clip_0");
    EXPECT_EQ(vm_.uiState().exportPresetRequest.seq, 2ULL);

    vm_.dispatch(actions::CloseActiveModal{});
    vm_.dispatch(actions::SetInspectorDrawerOpen{true});
    vm_.dispatch(actions::OpenExportScene{"scene_2"});
    EXPECT_EQ(vm_.uiState().activeModal, EditorModal::Export);
    EXPECT_FALSE(vm_.uiState().inspectorDrawerOpen);
    EXPECT_EQ(vm_.uiState().inspectorPage, initialPage);
    EXPECT_EQ(vm_.uiState().exportPresetRequest.kind, ExportPresetRequest::Kind::Scene);
    EXPECT_EQ(vm_.uiState().exportPresetRequest.targetId, "scene_2");
    EXPECT_EQ(vm_.uiState().exportPresetRequest.seq, 3ULL);

    vm_.dispatch(actions::FocusCameraKeyframe{"cam_0", 40});
    EXPECT_EQ(vm_.uiState().inspectorPage, InspectorPage::Selection);
    EXPECT_TRUE(vm_.uiState().inspectorDrawerOpen);
    EXPECT_EQ(vm_.uiState().focusRequest.target, InspectorFocusRequest::Target::CameraKeyframe);
    EXPECT_EQ(vm_.uiState().focusRequest.cameraId, "cam_0");
    EXPECT_EQ(vm_.uiState().focusRequest.tick, 40);
    EXPECT_EQ(vm_.uiState().focusRequest.seq, 1ULL);

    vm_.dispatch(actions::FocusSpeedKeyframe{75});
    EXPECT_EQ(vm_.uiState().focusRequest.target, InspectorFocusRequest::Target::SpeedKeyframe);
    EXPECT_EQ(vm_.uiState().focusRequest.tick, 75);
    EXPECT_EQ(vm_.uiState().focusRequest.seq, 2ULL);

    vm_.dispatch(actions::FocusWeatherKeyframe{90});
    EXPECT_EQ(vm_.uiState().focusRequest.target, InspectorFocusRequest::Target::WeatherKeyframe);
    EXPECT_EQ(vm_.uiState().focusRequest.tick, 90);
    EXPECT_EQ(vm_.uiState().focusRequest.seq, 3ULL);
}

TEST_F(EditorViewModelTest, DispatchesHistoryCameraClipAndOrbitFreeCamDomainActions) {
    vm_.initialize();
    EditorState domain = makeDomainState("replays/test.playback", 50);
    vm_.syncDomainState(domain, 0.0f);

    vm_.dispatch(actions::Undo{2});
    ASSERT_EQ(emitted_domain_.size(), 1u);
    EXPECT_EQ(emitted_domain_.back().type, EditorActionType::UndoEditorEdit);
    EXPECT_EQ(emitted_domain_.back().historySteps, 2);

    vm_.dispatch(actions::Redo{});
    EXPECT_EQ(emitted_domain_.back().type, EditorActionType::RedoEditorEdit);
    EXPECT_EQ(emitted_domain_.back().historySteps, 1);

    vm_.dispatch(actions::SelectCameraByIndex{1});
    EXPECT_EQ(emitted_domain_.back().type, EditorActionType::SetPreviewCamera);
    EXPECT_EQ(emitted_domain_.back().id, "cam_1");
    auto const* selectedCam = vm_.selection().getAs<SelectedCamera>();
    ASSERT_NE(selectedCam, nullptr);
    EXPECT_EQ(selectedCam->cameraId, "cam_1");

    domain.currentTick = 150;
    vm_.syncDomainState(domain, 0.0f);
    vm_.dispatch(actions::ToggleSelectedClipExport{});
    ASSERT_FALSE(emitted_domain_.empty());
    EXPECT_EQ(emitted_domain_.back().type, EditorActionType::SetClipExportEnabled);
    EXPECT_EQ(emitted_domain_.back().id, "clip_1");
    EXPECT_TRUE(emitted_domain_.back().value);

    // A drag-seek still shows the pending tick while the domain playhead lags behind.
    // The toggle must resolve the clip under the pending tick, not the stale domain tick.
    vm_.selection().clear();
    std::size_t const beforePending = emitted_domain_.size();
    vm_.dispatch(actions::ToggleSelectedClipExport{40});
    ASSERT_GT(emitted_domain_.size(), beforePending);
    EXPECT_EQ(emitted_domain_.back().type, EditorActionType::SetClipExportEnabled);
    EXPECT_EQ(emitted_domain_.back().id, "clip_0");
    EXPECT_FALSE(emitted_domain_.back().value);

    vm_.dispatch(actions::AdjustThirdPersonOrbit{15.0f, -5.0f, 2.5f});
    EXPECT_EQ(emitted_domain_.back().type, EditorActionType::AdjustThirdPersonOrbit);
    EXPECT_NEAR(emitted_domain_.back().orbitDeltaYaw, 15.0f, 1e-4f);
    EXPECT_NEAR(emitted_domain_.back().orbitDeltaPitch, -5.0f, 1e-4f);
    EXPECT_NEAR(emitted_domain_.back().orbitDeltaDistance, 2.5f, 1e-4f);

    vm_.dispatch(actions::ResetThirdPersonOrbit{});
    EXPECT_EQ(emitted_domain_.back().type, EditorActionType::ResetThirdPersonOrbit);

    vm_.dispatch(actions::AdjustFreeCamera{1.0f, -0.5f, 0.25f, 10.0f, -4.0f});
    EXPECT_EQ(emitted_domain_.back().type, EditorActionType::AdjustFreeCamera);
    EXPECT_NEAR(emitted_domain_.back().freeCamForward, 1.0f, 1e-4f);
    EXPECT_NEAR(emitted_domain_.back().freeCamRight, -0.5f, 1e-4f);
    EXPECT_NEAR(emitted_domain_.back().freeCamUp, 0.25f, 1e-4f);
    EXPECT_NEAR(emitted_domain_.back().freeCamDeltaYaw, 10.0f, 1e-4f);
    EXPECT_NEAR(emitted_domain_.back().freeCamDeltaPitch, -4.0f, 1e-4f);
}

TEST_F(EditorViewModelTest, DispatchesHudAndPreviewAudioActionsWithCommitSemantics) {
    std::vector<std::pair<HudElement, bool>> hudEvents;
    std::vector<bool>                        muteEvents;
    std::vector<float>                       volumeEvents;
    std::vector<bool>                        silentEvents;

    EditorViewModel::RuntimeCallbacks callbacks;
    callbacks.onHudElementShownChanged    = [&](HudElement el, bool shown) { hudEvents.emplace_back(el, shown); };
    callbacks.onPreviewAudioMutedChanged  = [&](bool muted) { muteEvents.push_back(muted); };
    callbacks.onPreviewAudioVolumeChanged = [&](float vol) { volumeEvents.push_back(vol); };
    callbacks.onPreviewAudioSilentWhilePausedChanged = [&](bool silent) { silentEvents.push_back(silent); };
    vm_.setRuntimeCallbacks(std::move(callbacks));
    vm_.initialize();

    auto const savesBefore = saves();
    vm_.dispatch(actions::SetHudElementShown{HudElement::Hotbar, false});
    EXPECT_FALSE(vm_.uiState().isHudElementShown(HudElement::Hotbar));
    ASSERT_EQ(hudEvents.size(), 1u);
    EXPECT_EQ(hudEvents.back().first, HudElement::Hotbar);
    EXPECT_FALSE(hudEvents.back().second);
    EXPECT_EQ(saves(), savesBefore + 1);

    vm_.dispatch(actions::SetPreviewAudioVolume{0.35f, false});
    EXPECT_NEAR(vm_.uiState().previewAudio.volume, 0.35f, 1e-4f);
    ASSERT_EQ(volumeEvents.size(), 1u);
    EXPECT_NEAR(volumeEvents.back(), 0.35f, 1e-4f);
    EXPECT_EQ(saves(), savesBefore + 1);

    vm_.dispatch(actions::SetPreviewAudioVolume{0.80f, true});
    EXPECT_NEAR(vm_.uiState().previewAudio.volume, 0.80f, 1e-4f);
    ASSERT_EQ(volumeEvents.size(), 2u);
    EXPECT_NEAR(volumeEvents.back(), 0.80f, 1e-4f);
    EXPECT_EQ(saves(), savesBefore + 2);

    vm_.dispatch(actions::SetPreviewAudioMuted{true});
    EXPECT_TRUE(vm_.uiState().previewAudio.muted);
    ASSERT_EQ(muteEvents.size(), 1u);
    EXPECT_TRUE(muteEvents.back());

    vm_.dispatch(actions::SetPreviewSilentWhilePaused{false});
    EXPECT_FALSE(vm_.uiState().previewAudio.silentWhilePaused);
    ASSERT_EQ(silentEvents.size(), 1u);
    EXPECT_FALSE(silentEvents.back());
}

TEST_F(EditorViewModelTest, TimelineIntentsUseHandlerWhenSetAndFallBackToDomainActions) {
    vm_.initialize();
    vm_.syncDomainState(makeDomainState("replays/test.playback", 50), 0.0f);

    // Headless fallback emits domain Seek / AddMarker actions.
    vm_.dispatch(actions::SeekTo{120});
    ASSERT_EQ(emitted_domain_.size(), 1u);
    EXPECT_EQ(emitted_domain_.back().type, EditorActionType::Seek);
    EXPECT_EQ(emitted_domain_.back().tick, 120);
    EXPECT_EQ(vm_.uiState().lastTimelineIntent.kind, TimelineIntent::Kind::SeekTo);
    EXPECT_EQ(vm_.uiState().lastTimelineIntent.tickArg, 120);

    vm_.dispatch(actions::SeekRelative{-15});
    ASSERT_EQ(emitted_domain_.size(), 2u);
    EXPECT_EQ(emitted_domain_.back().type, EditorActionType::Seek);
    EXPECT_EQ(emitted_domain_.back().tick, 35);

    vm_.dispatch(actions::AddMarkerAtPlayhead{});
    ASSERT_EQ(emitted_domain_.size(), 3u);
    EXPECT_EQ(emitted_domain_.back().type, EditorActionType::AddMarker);
    EXPECT_EQ(emitted_domain_.back().tick, 50);

    // Synchronous handler intercepts timeline intents without emitting domain fallbacks.
    std::vector<TimelineIntent> handledIntents;
    vm_.setTimelineActionHandler([&](TimelineIntent const& intent) { handledIntents.push_back(intent); });
    std::size_t const domainCountBefore = emitted_domain_.size();

    vm_.dispatch(actions::SeekTo{180});
    vm_.dispatch(actions::AddMarkerAtPlayhead{});
    vm_.dispatch(actions::SplitClipAtPlayhead{});
    vm_.dispatch(actions::TrimClipAtPlayhead{true});
    vm_.dispatch(actions::ZoomTimelineIn{});

    EXPECT_EQ(emitted_domain_.size(), domainCountBefore);
    ASSERT_EQ(handledIntents.size(), 5u);
    EXPECT_EQ(handledIntents[0].kind, TimelineIntent::Kind::SeekTo);
    EXPECT_EQ(handledIntents[0].tickArg, 180);
    EXPECT_EQ(handledIntents[1].kind, TimelineIntent::Kind::AddMarkerAtPlayhead);
    EXPECT_EQ(handledIntents[2].kind, TimelineIntent::Kind::SplitClipAtPlayhead);
    EXPECT_EQ(handledIntents[3].kind, TimelineIntent::Kind::TrimClipInAtPlayhead);
    EXPECT_EQ(handledIntents[4].kind, TimelineIntent::Kind::ZoomIn);
}

TEST_F(EditorViewModelTest, DispatchesToastAndErrorFeedbackActions) {
    vm_.initialize();

    vm_.dispatch(actions::ShowToast{"Saved", 1.5f, feedback::ToastSeverity::Success});
    EXPECT_TRUE(vm_.uiState().feedback.toast.visible);
    EXPECT_EQ(vm_.uiState().feedback.toast.message, "Saved");
    EXPECT_EQ(vm_.uiState().feedback.toast.severity, feedback::ToastSeverity::Success);

    vm_.dispatch(actions::ClearToast{});
    EXPECT_FALSE(vm_.uiState().feedback.toast.visible);

    vm_.dispatch(actions::ShowError{"Oops", "Bad input"});
    EXPECT_TRUE(vm_.uiState().feedback.error.open);
    EXPECT_EQ(vm_.uiState().feedback.error.title, "Oops");
    EXPECT_EQ(vm_.uiState().feedback.error.message, "Bad input");

    vm_.dispatch(actions::DismissError{});
    EXPECT_FALSE(vm_.uiState().feedback.error.open);
}

TEST_F(EditorViewModelTest, DelegatesSyncAndAsyncWorldPickingAndHandlesNullPicker) {
    game::fake::setAllCapabilitiesAvailable(*context_, true);
    game::fake::setNextBlockPickResult(*context_, {true, 12, 64, -8});
    vm_.initialize();

    auto const hit = vm_.pickBlock({1.0f, 2.0f, 3.0f}, {0.0f, -1.0f, 0.0f}, 64.0f);
    ASSERT_TRUE(hit.has_value());
    EXPECT_EQ(*hit, (std::array<int, 3>{12, 64, -8}));
    auto const picks = game::fake::actions(*context_).picks;
    ASSERT_EQ(picks.size(), 1u);
    EXPECT_NEAR(picks.front().first.y - picks.front().second.y, 64.0f, 1e-4f);

    game::fake::setNextBlockPickResult(*context_, {true, 3, 70, 5});
    auto const token = vm_.requestBlockPick({4.0f, 5.0f, 6.0f}, {1.0f, 0.0f, 0.0f}, 32.0f);
    ASSERT_NE(token, 0ULL);
    EXPECT_EQ(vm_.pollBlockPick(token).state, BlockPickState::Pending);
    ASSERT_TRUE(game::fake::runNextTask(*context_));
    EXPECT_EQ(game::fake::actions(*context_).picks.size(), 2u);

    auto const polled = vm_.pollBlockPick(token);
    EXPECT_EQ(polled.state, BlockPickState::Hit);
    EXPECT_EQ(polled.blockPos, (std::array<int, 3>{3, 70, 5}));
    EXPECT_EQ(vm_.pollBlockPick(token + 1).state, BlockPickState::Miss);

    vm_.setGameContext(nullptr);
    EXPECT_FALSE(vm_.pickBlock({0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, 10.0f).has_value());
    EXPECT_EQ(vm_.requestBlockPick({0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, 10.0f), 0ULL);
    EXPECT_EQ(vm_.pollBlockPick(token).state, BlockPickState::Miss);
}

TEST_F(EditorViewModelTest, DispatchesSettingsAndCompactMenuModalsAndClosesActiveModal) {
    vm_.initialize();
    vm_.syncDomainState(makeDomainState("replays/test.playback"), 0.0f);

    vm_.dispatch(actions::SetInspectorDrawerOpen{true});
    EXPECT_TRUE(vm_.uiState().inspectorDrawerOpen);

    vm_.dispatch(actions::OpenSettingsModal{});
    EXPECT_EQ(vm_.uiState().activeModal, EditorModal::Settings);
    EXPECT_FALSE(vm_.uiState().inspectorDrawerOpen);

    vm_.dispatch(actions::OpenCompactMenu{});
    EXPECT_EQ(vm_.uiState().activeModal, EditorModal::CompactMenu);

    vm_.dispatch(actions::CloseActiveModal{});
    EXPECT_EQ(vm_.uiState().activeModal, EditorModal::None);
}

TEST_F(EditorViewModelTest, ClosingCompactMenuClearsInspectorDrawerOpenedWhileModalWasActive) {
    vm_.initialize();
    vm_.syncDomainState(makeDomainState("replays/test.playback"), 0.0f);
    vm_.dispatch(actions::OpenCompactMenu{});
    vm_.dispatch(actions::SetInspectorDrawerOpen{true});
    ASSERT_EQ(vm_.uiState().activeModal, EditorModal::CompactMenu);
    ASSERT_TRUE(vm_.uiState().inspectorDrawerOpen);

    vm_.dispatch(actions::CloseActiveModal{});
    EXPECT_EQ(vm_.uiState().activeModal, EditorModal::None);
    EXPECT_FALSE(vm_.uiState().inspectorDrawerOpen);
}

TEST_F(EditorViewModelTest, ManagesTickInputDraftConfirmClampSwapAndCancel) {
    vm_.initialize();
    vm_.syncDomainState(makeDomainState("replays/test.playback", 50), 0.0f);

    // Playhead tick input clamps out-of-range draft and emits Seek on confirm.
    vm_.dispatch(actions::OpenTickInput{TickInputTarget::Playhead, 50, 0, 200});
    EXPECT_TRUE(vm_.uiState().tickInput.open);
    EXPECT_EQ(vm_.uiState().tickInput.target, TickInputTarget::Playhead);
    EXPECT_EQ(vm_.uiState().tickInput.draftTick, 50);

    vm_.dispatch(actions::UpdateTickInputDraft{999});
    EXPECT_EQ(vm_.uiState().tickInput.draftTick, 999);
    vm_.dispatch(actions::ConfirmTickInput{});
    EXPECT_FALSE(vm_.uiState().tickInput.open);
    ASSERT_FALSE(emitted_domain_.empty());
    EXPECT_EQ(emitted_domain_.back().type, EditorActionType::Seek);
    EXPECT_EQ(emitted_domain_.back().tick, 200);

    // Cancel restores originTick and closes without emitting domain Seek.
    std::size_t const domainBeforeCancel = emitted_domain_.size();
    vm_.dispatch(actions::OpenTickInput{TickInputTarget::Playhead, 60, 0, 200});
    vm_.dispatch(actions::UpdateTickInputDraft{120});
    vm_.dispatch(actions::CancelTickInput{});
    EXPECT_FALSE(vm_.uiState().tickInput.open);
    EXPECT_EQ(vm_.uiState().tickInput.draftTick, 60);
    EXPECT_EQ(emitted_domain_.size(), domainBeforeCancel);

    // ExportIn / ExportOut swap automatically when reversed and clamp to bounds.
    vm_.dispatch(actions::SetExportRange{40, 120});
    vm_.dispatch(actions::OpenTickInput{TickInputTarget::ExportIn, 40, 0, 200});
    vm_.dispatch(actions::UpdateTickInputDraft{150});
    vm_.dispatch(actions::ConfirmTickInput{});
    EXPECT_EQ(vm_.uiState().exportUi.startTick, std::optional<int>{120});
    EXPECT_EQ(vm_.uiState().exportUi.endTick, std::optional<int>{150});

    vm_.dispatch(actions::OpenTickInput{TickInputTarget::ExportOut, 150, 0, 200});
    vm_.dispatch(actions::UpdateTickInputDraft{-25});
    vm_.dispatch(actions::ConfirmTickInput{});
    EXPECT_EQ(vm_.uiState().exportUi.startTick, std::optional<int>{0});
    EXPECT_EQ(vm_.uiState().exportUi.endTick, std::optional<int>{120});
}

TEST_F(EditorViewModelTest, SnapshotsLastCompletedExportAndOpensReceiptModalOnCompletion) {
    vm_.initialize();
    EditorState running                     = makeDomainState("replays/test.playback", 50);
    running.exportStatus.state              = ExportState::Running;
    running.exportStatus.requestedStartTick = 10;
    running.exportStatus.requestedEndTick   = 180;
    running.exportStatus.effectiveStartTick = 15;
    running.exportStatus.effectiveEndTick   = 180;
    running.exportStatus.outputWidth        = 1920;
    running.exportStatus.outputHeight       = 1080;
    vm_.syncDomainState(running, 0.016f);
    EXPECT_EQ(vm_.uiState().mode, EditorWorkspaceMode::Render);
    EXPECT_FALSE(vm_.uiState().exportUi.hasLastCompletedExport);

    EditorState completed                 = running;
    completed.exportStatus.state          = ExportState::Completed;
    completed.exportStatus.outputBytes    = 4096;
    completed.exportStatus.elapsedSeconds = 2.5;
    vm_.syncDomainState(completed, 0.016f);

    EXPECT_EQ(vm_.uiState().mode, EditorWorkspaceMode::Edit);
    EXPECT_TRUE(vm_.uiState().exportUi.hasLastCompletedExport);
    EXPECT_EQ(vm_.uiState().exportUi.lastCompletedExport.state, ExportState::Completed);
    EXPECT_EQ(vm_.uiState().exportUi.lastCompletedExport.outputBytes, 4096u);
    EXPECT_DOUBLE_EQ(vm_.uiState().exportUi.lastCompletedExport.elapsedSeconds, 2.5);
    EXPECT_EQ(vm_.uiState().exportUi.lastCompletedExport.requestedStartTick, 10);
    EXPECT_EQ(vm_.uiState().exportUi.lastCompletedExport.effectiveStartTick, 15);
    EXPECT_EQ(vm_.uiState().activeModal, EditorModal::ExportReceipt);
    EXPECT_FALSE(vm_.uiState().inspectorDrawerOpen);
}

TEST_F(EditorViewModelTest, CompactTimelineStartsVisibleAndRespondsToSetAndToggle) {
    EXPECT_FALSE(vm_.uiState().compactTimelineHidden);

    vm_.dispatch(actions::SetCompactTimelineHidden{false});
    EXPECT_FALSE(vm_.uiState().compactTimelineHidden);

    vm_.dispatch(actions::SetCompactTimelineHidden{true});
    EXPECT_TRUE(vm_.uiState().compactTimelineHidden);

    vm_.dispatch(actions::SetCompactTimelineHidden{true});
    EXPECT_TRUE(vm_.uiState().compactTimelineHidden);

    vm_.dispatch(actions::ToggleCompactTimelineHidden{});
    EXPECT_FALSE(vm_.uiState().compactTimelineHidden);

    vm_.dispatch(actions::ToggleCompactTimelineHidden{});
    EXPECT_TRUE(vm_.uiState().compactTimelineHidden);
}

} // namespace
} // namespace playback::state::editor
