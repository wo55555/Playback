#include "playback/state/editor/EditorViewModel.h"

#include "playback/core/ui/CompositionGuides.h"
#include "playback/core/ui/DisplayMetrics.h"
#include "playback/ports/IPreferencesStore.h"
#include "playback/ports/IWorldPicker.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace {

using namespace playback::state;
using namespace playback::state::editor;
using namespace playback::ports;
using namespace playback::core::ui;
using namespace playback::visuals;

int gFailureCount = 0;

void check(bool condition, char const* expr, int line) {
    if (condition) return;
    std::cerr << "FAIL EditorViewModelTests line " << line << ": " << expr << '\n';
    ++gFailureCount;
}

bool near(float a, float b, float eps = 1e-4f) { return std::fabs(a - b) <= eps; }

#define CHECK(cond) check((cond), #cond, __LINE__)

class FakePreferencesStore final : public IPreferencesStore {
public:
    EditorLayoutPreferences                  toLoad{};
    EditorLayoutPreferences                  lastSaved{};
    int                                      loadCount{0};
    int                                      saveCount{0};
    playback::configuration::RecordingIndicatorPosition indicator{
        playback::configuration::RecordingIndicatorPosition::TopRight
    };

    [[nodiscard]] EditorLayoutPreferences loadEditorLayout() override {
        ++loadCount;
        return toLoad;
    }

    void saveEditorLayout(EditorLayoutPreferences const& prefs) override {
        lastSaved = prefs;
        ++saveCount;
    }

    [[nodiscard]] playback::configuration::RecordingIndicatorPosition loadRecordingIndicator() override {
        return indicator;
    }

    void saveRecordingIndicator(playback::configuration::RecordingIndicatorPosition position) override {
        indicator = position;
    }

    void loadIgnoredCustomPackets() override {}
};

class FakeWorldPicker final : public IWorldPicker {
public:
    std::optional<std::array<int, 3>> nextSyncHit;
    std::uint64_t                     nextToken{42};
    BlockPickResult                   nextPollResult;
    mutable std::array<float, 3>      lastOrigin{};
    mutable std::array<float, 3>      lastDirection{};
    mutable float                     lastMaxDistance{0.0f};
    mutable std::uint64_t             lastPolledToken{0};

    [[nodiscard]] std::optional<std::array<int, 3>> pickBlock(
        std::array<float, 3> const& origin,
        std::array<float, 3> const& direction,
        float                       maxDistance
    ) const override {
        lastOrigin      = origin;
        lastDirection   = direction;
        lastMaxDistance = maxDistance;
        return nextSyncHit;
    }

    [[nodiscard]] std::uint64_t requestBlockPick(
        std::array<float, 3> const& origin,
        std::array<float, 3> const& direction,
        float                       maxDistance
    ) override {
        lastOrigin      = origin;
        lastDirection   = direction;
        lastMaxDistance = maxDistance;
        return nextToken++;
    }

    [[nodiscard]] BlockPickResult pollBlockPick(std::uint64_t token) const override {
        lastPolledToken = token;
        return nextPollResult;
    }
};

std::shared_ptr<editing::model::EditorStateExt> makeProject(std::string projectPath) {
    auto proj        = std::make_shared<editing::model::EditorStateExt>();
    proj->projectPath = std::move(projectPath);

    editing::model::CameraEntity cam0;
    cam0.id   = "cam_0";
    cam0.name = "Main Cam";
    editing::model::Clip clip0;
    clip0.id            = "clip_0";
    clip0.inTick        = 0;
    clip0.outTick       = 100;
    clip0.exportEnabled = true;
    cam0.clips.push_back(clip0);

    editing::model::CameraEntity cam1;
    cam1.id   = "cam_1";
    cam1.name = "Side Cam";
    editing::model::Clip clip1;
    clip1.id            = "clip_1";
    clip1.inTick        = 100;
    clip1.outTick       = 200;
    clip1.exportEnabled = false;
    cam1.clips.push_back(clip1);

    proj->cameras.push_back(std::move(cam0));
    proj->cameras.push_back(std::move(cam1));
    return proj;
}

void testInitializeAndPreferencePersistence() {
    FakePreferencesStore prefs;
    prefs.toLoad.detailsWidthRatio              = 0.30f;
    prefs.toLoad.timelineHeightRatio            = 0.35f;
    prefs.toLoad.videoAspectRatio               = 21.0f / 9.0f;
    prefs.toLoad.cameraPathVisible              = false;
    prefs.toLoad.infoOverlayVisible             = false;
    prefs.toLoad.autoPreviewEnabled             = false;
    prefs.toLoad.compositionGuidesThirds        = true;
    prefs.toLoad.compositionGuidesCentre        = true;
    prefs.toLoad.compositionGuidesSafe          = false;
    prefs.toLoad.snapEnabled                    = false;
    prefs.toLoad.uiScaleTierName                = "large";
    prefs.toLoad.layoutPreference               = LayoutPreference::ForceCompactTouch;
    prefs.toLoad.simulatedInputMode             = InputMode::Touch;
    prefs.toLoad.compactTimelineExpanded        = true;
    prefs.toLoad.shortcutKeyframeLensFreeCamera = false;
    prefs.toLoad.trackListWidthRatio            = 0.24f;
    prefs.toLoad.timelineViews.emplace("replays/one.playback", TimelineViewPreferences{3.5f, 120.0f});

    std::vector<UiScaleTier>              scaleCalls;
    std::vector<LayoutPreference>         layoutCalls;
    std::vector<std::optional<InputMode>> inputCalls;

    EditorViewModel vm(&prefs);
    EditorViewModel::RuntimeCallbacks callbacks;
    callbacks.onUiScaleTierChanged       = [&](UiScaleTier tier) { scaleCalls.push_back(tier); };
    callbacks.onLayoutPreferenceChanged  = [&](LayoutPreference pref) { layoutCalls.push_back(pref); };
    callbacks.onSimulatedInputModeChanged = [&](std::optional<InputMode> mode) { inputCalls.push_back(mode); };
    callbacks.queryHudElementShown       = [](HudElement el) { return el != HudElement::Scoreboard; };
    callbacks.queryPreviewAudio          = []() { return PreviewAudioUiState{true, 0.45f, false}; };
    vm.setRuntimeCallbacks(std::move(callbacks));

    vm.initialize();

    CHECK(prefs.loadCount == 1);
    CHECK(near(vm.uiState().detailsWidthRatio, 0.30f));
    CHECK(near(vm.uiState().timelineHeightRatio, 0.35f));
    CHECK(near(vm.uiState().videoAspectRatio, 21.0f / 9.0f));
    CHECK(!vm.uiState().cameraPathVisible);
    CHECK(!vm.uiState().infoOverlayVisible);
    CHECK(!vm.uiState().autoPreviewEnabled);
    CHECK(vm.uiState().compositionGuides.thirds);
    CHECK(vm.uiState().compositionGuides.centre);
    CHECK(!vm.uiState().compositionGuides.safe);
    CHECK(!vm.uiState().snapEnabled);
    CHECK(vm.uiState().uiScaleTier == UiScaleTier::Large);
    CHECK(vm.uiState().layoutPreference == LayoutPreference::ForceCompactTouch);
    CHECK(vm.uiState().simulatedInputMode == InputMode::Touch);
    CHECK(vm.uiState().compactTimelineExpanded);
    CHECK(vm.uiState().shortcutKeyframeLensMode == ShortcutKeyframeLensMode::MatchPreview);
    CHECK(near(vm.uiState().trackListWidthRatio, 0.24f));
    CHECK(scaleCalls.size() == 1 && scaleCalls.back() == UiScaleTier::Large);
    CHECK(layoutCalls.size() == 1 && layoutCalls.back() == LayoutPreference::ForceCompactTouch);
    CHECK(inputCalls.size() == 1 && inputCalls.back() == InputMode::Touch);
    CHECK(!vm.uiState().isHudElementShown(HudElement::Scoreboard));
    CHECK(vm.uiState().isHudElementShown(HudElement::Hotbar));
    CHECK(vm.uiState().previewAudio.muted);
    CHECK(near(vm.uiState().previewAudio.volume, 0.45f));
    CHECK(!vm.uiState().previewAudio.silentWhilePaused);

    // Non-committed ratio drag updates state without saving; commit=true persists.
    vm.dispatch(actions::SetDetailsWidthRatio{0.28f, false});
    CHECK(near(vm.uiState().detailsWidthRatio, 0.28f));
    CHECK(prefs.saveCount == 0);

    vm.dispatch(actions::SetDetailsWidthRatio{0.32f, true});
    CHECK(near(vm.uiState().detailsWidthRatio, 0.32f));
    CHECK(prefs.saveCount == 1);
    CHECK(near(prefs.lastSaved.detailsWidthRatio, 0.32f));

    // Preference-backed toggles persist immediately and invoke callbacks.
    vm.dispatch(actions::ToggleCameraPath{});
    CHECK(vm.uiState().cameraPathVisible);
    CHECK(prefs.saveCount == 2);
    CHECK(prefs.lastSaved.cameraPathVisible);

    vm.dispatch(actions::SetUiScaleTier{UiScaleTier::Huge});
    CHECK(vm.uiState().uiScaleTier == UiScaleTier::Huge);
    CHECK(scaleCalls.size() == 2 && scaleCalls.back() == UiScaleTier::Huge);
    CHECK(prefs.saveCount == 3);
    CHECK(prefs.lastSaved.uiScaleTierName == "huge");

    vm.dispatch(actions::SetLayoutPreference{LayoutPreference::ForceDesktop});
    CHECK(layoutCalls.size() == 2 && layoutCalls.back() == LayoutPreference::ForceDesktop);
    CHECK(prefs.saveCount == 4);

    vm.dispatch(actions::SetSimulatedInputMode{std::nullopt});
    CHECK(!vm.uiState().simulatedInputMode.has_value());
    CHECK(inputCalls.size() == 2 && !inputCalls.back().has_value());
    CHECK(prefs.saveCount == 5);

    vm.dispatch(actions::SetShortcutKeyframeLensMode{ShortcutKeyframeLensMode::FreeCamera});
    CHECK(prefs.saveCount == 6);
    CHECK(prefs.lastSaved.shortcutKeyframeLensFreeCamera);

    vm.dispatch(actions::SetCompositionGuides{guides::GuideSet{false, false, true}});
    CHECK(prefs.saveCount == 7);
    CHECK(prefs.lastSaved.compositionGuidesSafe);
    CHECK(!prefs.lastSaved.compositionGuidesThirds);
}

void testSyncDomainStateModeOrbitReplayViewsAndFeedback() {
    FakePreferencesStore prefs;
    prefs.toLoad.timelineViews.emplace("replays/one.playback", TimelineViewPreferences{4.0f, 85.0f});

    EditorViewModel vm(&prefs);
    EditorViewModel::RuntimeCallbacks callbacks;
    callbacks.formatHistoryToast = [](EditorHistoryEvent const& ev) {
        return std::string("Hist:") + ev.label;
    };
    vm.setRuntimeCallbacks(std::move(callbacks));
    vm.initialize();

    // Open replay one: restores saved timeline view preferences.
    EditorState domain{};
    domain.editorVisible           = true;
    domain.followingRecordedPlayer = true;
    domain.followThirdPerson       = true;
    domain.totalTicks              = 200;
    domain.project                 = makeProject("replays/one.playback");

    vm.syncDomainState(domain, 0.016f);
    CHECK(vm.uiState().mode == EditorWorkspaceMode::Edit);
    CHECK(vm.uiState().thirdPersonOrbitModeActive);
    CHECK(vm.uiState().activeReplayPath == "replays/one.playback");
    CHECK(near(vm.uiState().timelineZoomScale, 4.0f));
    CHECK(near(vm.uiState().timelineHorizontalScroll, 85.0f));

    // Modify selection and timeline view metrics, then switch to replay two.
    vm.selection().select(editing::model::SelectedCamera{"cam_0"});
    CHECK(vm.selection().hasSelection());
    vm.dispatch(actions::SetTimelineViewMetrics{0.21f, 6.0f, 240.0f, false});
    CHECK(near(vm.uiState().timelineZoomScale, 6.0f));
    CHECK(near(vm.uiState().timelineHorizontalScroll, 240.0f));

    domain.project = makeProject("replays/two.playback");
    vm.syncDomainState(domain, 0.016f);
    CHECK(vm.uiState().activeReplayPath == "replays/two.playback");
    CHECK(!vm.selection().hasSelection());
    CHECK(near(vm.uiState().timelineZoomScale, 1.0f));
    CHECK(near(vm.uiState().timelineHorizontalScroll, 0.0f));

    // Switch back to replay one: restores modified (6.0f, 240.0f).
    domain.project = makeProject("replays/one.playback");
    vm.syncDomainState(domain, 0.016f);
    CHECK(near(vm.uiState().timelineZoomScale, 6.0f));
    CHECK(near(vm.uiState().timelineHorizontalScroll, 240.0f));

    // History event triggers toast and ticks to expiry.
    domain.historyEvent = EditorHistoryEvent{1, EditorHistoryEventKind::Undo, "Move Key", 1};
    vm.syncDomainState(domain, 0.1f);
    CHECK(vm.uiState().feedback.toast.visible);
    CHECK(vm.uiState().feedback.toast.message == "Hist:Move Key");

    vm.syncDomainState(domain, 2.0f);
    CHECK(!vm.uiState().feedback.toast.visible);

    // Export active switches mode to Render and disables thirdPersonOrbitModeActive.
    domain.exportStatus.state = playback::exporting::ExportState::Running;
    vm.syncDomainState(domain, 0.016f);
    CHECK(vm.uiState().mode == EditorWorkspaceMode::Render);
    CHECK(!vm.uiState().thirdPersonOrbitModeActive);

    // Export Faulted triggers error feedback once.
    domain.exportStatus.state   = playback::exporting::ExportState::Faulted;
    domain.exportStatus.message = "Encoder crashed";
    vm.syncDomainState(domain, 0.016f);
    CHECK(vm.uiState().mode == EditorWorkspaceMode::Edit);
    CHECK(vm.uiState().feedback.error.open);
    CHECK(vm.uiState().feedback.error.message == "Encoder crashed");

    // Dismissing error stays dismissed while still Faulted.
    vm.dispatch(actions::DismissError{});
    CHECK(!vm.uiState().feedback.error.open);
    vm.syncDomainState(domain, 0.016f);
    CHECK(!vm.uiState().feedback.error.open);

    // resetSession() saves preferences and clears transient/session state.
    vm.dispatch(actions::SetViewportMaximized{true});
    vm.dispatch(actions::SetInspectorDrawerOpen{true});
    vm.selection().select(editing::model::SelectedCamera{"cam_0"});
    int const savesBeforeReset = prefs.saveCount;
    vm.resetSession();
    CHECK(prefs.saveCount == savesBeforeReset + 1);
    CHECK(vm.uiState().activeReplayPath.empty());
    CHECK(!vm.selection().hasSelection());
    CHECK(!vm.uiState().viewportMaximized);
    CHECK(!vm.uiState().inspectorDrawerOpen);
    CHECK(!vm.uiState().thirdPersonOrbitModeActive);
    CHECK(vm.uiState().mode == EditorWorkspaceMode::Edit);
    CHECK(!vm.uiState().feedback.toast.visible);
    CHECK(!vm.uiState().feedback.error.open);
}

void testDispatchExportFocusDomainCameraAudioHudTimelineAndWorldPicker() {
    FakePreferencesStore prefs;
    FakeWorldPicker      picker;
    picker.nextSyncHit    = std::array<int, 3>{12, 64, -8};
    picker.nextPollResult = BlockPickResult{BlockPickState::Hit, {3, 70, 5}};

    std::vector<EditorAction>   emittedDomain;
    std::vector<TimelineIntent> handledIntents;

    EditorViewModel vm(&prefs, &picker, [&](EditorAction act) { emittedDomain.push_back(std::move(act)); });

    std::vector<std::pair<HudElement, bool>> hudEvents;
    std::vector<bool>                        muteEvents;
    std::vector<float>                       volumeEvents;
    std::vector<bool>                        silentEvents;

    EditorViewModel::RuntimeCallbacks callbacks;
    callbacks.onHudElementShownChanged = [&](HudElement el, bool shown) { hudEvents.emplace_back(el, shown); };
    callbacks.onPreviewAudioMutedChanged = [&](bool muted) { muteEvents.push_back(muted); };
    callbacks.onPreviewAudioVolumeChanged = [&](float vol) { volumeEvents.push_back(vol); };
    callbacks.onPreviewAudioSilentWhilePausedChanged = [&](bool silent) { silentEvents.push_back(silent); };
    vm.setRuntimeCallbacks(std::move(callbacks));
    vm.initialize();

    EditorState domain{};
    domain.editorVisible = true;
    domain.currentTick   = 50;
    domain.totalTicks    = 200;
    domain.project       = makeProject("replays/test.playback");
    vm.syncDomainState(domain, 0.0f);

    // Export presets & dialog.
    vm.dispatch(actions::OpenExportDialog{});
    CHECK(vm.uiState().inspectorPage == InspectorPage::Export);
    CHECK(vm.uiState().inspectorDrawerOpen);
    CHECK(vm.uiState().exportPresetRequest.kind == ExportPresetRequest::Kind::Default);
    CHECK(vm.uiState().exportPresetRequest.seq == 1);

    vm.dispatch(actions::OpenExportSingleClip{"clip_0"});
    CHECK(vm.uiState().exportPresetRequest.kind == ExportPresetRequest::Kind::SingleClip);
    CHECK(vm.uiState().exportPresetRequest.targetId == "clip_0");
    CHECK(vm.uiState().exportPresetRequest.seq == 2);

    vm.dispatch(actions::OpenExportScene{"scene_2"});
    CHECK(vm.uiState().exportPresetRequest.kind == ExportPresetRequest::Kind::Scene);
    CHECK(vm.uiState().exportPresetRequest.targetId == "scene_2");
    CHECK(vm.uiState().exportPresetRequest.seq == 3);

    // Inspector focus requests.
    vm.dispatch(actions::FocusCameraKeyframe{"cam_0", 40});
    CHECK(vm.uiState().inspectorPage == InspectorPage::Selection);
    CHECK(vm.uiState().inspectorDrawerOpen);
    CHECK(vm.uiState().focusRequest.target == InspectorFocusRequest::Target::CameraKeyframe);
    CHECK(vm.uiState().focusRequest.cameraId == "cam_0");
    CHECK(vm.uiState().focusRequest.tick == 40);
    CHECK(vm.uiState().focusRequest.seq == 1);

    vm.dispatch(actions::FocusSpeedKeyframe{75});
    CHECK(vm.uiState().focusRequest.target == InspectorFocusRequest::Target::SpeedKeyframe);
    CHECK(vm.uiState().focusRequest.tick == 75);
    CHECK(vm.uiState().focusRequest.seq == 2);

    vm.dispatch(actions::FocusWeatherKeyframe{90});
    CHECK(vm.uiState().focusRequest.target == InspectorFocusRequest::Target::WeatherKeyframe);
    CHECK(vm.uiState().focusRequest.tick == 90);
    CHECK(vm.uiState().focusRequest.seq == 3);

    // Undo / Redo / SelectCameraByIndex / ToggleSelectedClipExport / Camera Orbit & FreeCam.
    vm.dispatch(actions::Undo{2});
    CHECK(emittedDomain.size() == 1);
    CHECK(emittedDomain.back().type == EditorActionType::UndoEditorEdit);
    CHECK(emittedDomain.back().historySteps == 2);

    vm.dispatch(actions::Redo{});
    CHECK(emittedDomain.back().type == EditorActionType::RedoEditorEdit);
    CHECK(emittedDomain.back().historySteps == 1);

    vm.dispatch(actions::SelectCameraByIndex{1});
    CHECK(emittedDomain.back().type == EditorActionType::SetPreviewCamera);
    CHECK(emittedDomain.back().id == "cam_1");
    auto const* selectedCam = vm.selection().getAs<editing::model::SelectedCamera>();
    CHECK(selectedCam != nullptr && selectedCam->cameraId == "cam_1");

    domain.currentTick = 150;
    vm.syncDomainState(domain, 0.0f);
    vm.dispatch(actions::ToggleSelectedClipExport{});
    CHECK(emittedDomain.back().type == EditorActionType::SetClipExportEnabled);
    CHECK(emittedDomain.back().id == "clip_1");
    CHECK(emittedDomain.back().value == true);
    domain.currentTick = 50;
    vm.syncDomainState(domain, 0.0f);

    vm.dispatch(actions::AdjustThirdPersonOrbit{15.0f, -5.0f, 2.5f});
    CHECK(emittedDomain.back().type == EditorActionType::AdjustThirdPersonOrbit);
    CHECK(near(emittedDomain.back().orbitDeltaYaw, 15.0f));
    CHECK(near(emittedDomain.back().orbitDeltaPitch, -5.0f));
    CHECK(near(emittedDomain.back().orbitDeltaDistance, 2.5f));

    vm.dispatch(actions::ResetThirdPersonOrbit{});
    CHECK(emittedDomain.back().type == EditorActionType::ResetThirdPersonOrbit);

    vm.dispatch(actions::AdjustFreeCamera{1.0f, -0.5f, 0.25f, 10.0f, -4.0f});
    CHECK(emittedDomain.back().type == EditorActionType::AdjustFreeCamera);
    CHECK(near(emittedDomain.back().freeCamForward, 1.0f));
    CHECK(near(emittedDomain.back().freeCamRight, -0.5f));
    CHECK(near(emittedDomain.back().freeCamUp, 0.25f));
    CHECK(near(emittedDomain.back().freeCamDeltaYaw, 10.0f));
    CHECK(near(emittedDomain.back().freeCamDeltaPitch, -4.0f));

    // HUD & Preview Audio.
    int const savesBeforeAudio = prefs.saveCount;
    vm.dispatch(actions::SetHudElementShown{HudElement::Hotbar, false});
    CHECK(!vm.uiState().isHudElementShown(HudElement::Hotbar));
    CHECK(hudEvents.size() == 1 && hudEvents.back().first == HudElement::Hotbar && !hudEvents.back().second);
    CHECK(prefs.saveCount == savesBeforeAudio + 1);

    vm.dispatch(actions::SetPreviewAudioVolume{0.35f, false});
    CHECK(near(vm.uiState().previewAudio.volume, 0.35f));
    CHECK(volumeEvents.size() == 1 && near(volumeEvents.back(), 0.35f));
    CHECK(prefs.saveCount == savesBeforeAudio + 1); // commit=false must not save

    vm.dispatch(actions::SetPreviewAudioVolume{0.80f, true});
    CHECK(near(vm.uiState().previewAudio.volume, 0.80f));
    CHECK(volumeEvents.size() == 2 && near(volumeEvents.back(), 0.80f));
    CHECK(prefs.saveCount == savesBeforeAudio + 2); // commit=true saves

    vm.dispatch(actions::SetPreviewAudioMuted{true});
    CHECK(vm.uiState().previewAudio.muted);
    CHECK(muteEvents.size() == 1 && muteEvents.back());

    vm.dispatch(actions::SetPreviewSilentWhilePaused{false});
    CHECK(!vm.uiState().previewAudio.silentWhilePaused);
    CHECK(silentEvents.size() == 1 && !silentEvents.back());

    // Headless fallback for SeekTo / SeekRelative / AddMarkerAtPlayhead.
    std::size_t const domainCountBeforeSeek = emittedDomain.size();
    vm.dispatch(actions::SeekTo{120});
    CHECK(emittedDomain.size() == domainCountBeforeSeek + 1);
    CHECK(emittedDomain.back().type == EditorActionType::Seek);
    CHECK(emittedDomain.back().tick == 120);
    CHECK(vm.uiState().lastTimelineIntent.kind == TimelineIntent::Kind::SeekTo);
    CHECK(vm.uiState().lastTimelineIntent.tickArg == 120);

    vm.dispatch(actions::SeekRelative{-15});
    CHECK(emittedDomain.size() == domainCountBeforeSeek + 2);
    CHECK(emittedDomain.back().type == EditorActionType::Seek);
    CHECK(emittedDomain.back().tick == 35); // currentTick(50) - 15

    vm.dispatch(actions::AddMarkerAtPlayhead{});
    CHECK(emittedDomain.size() == domainCountBeforeSeek + 3);
    CHECK(emittedDomain.back().type == EditorActionType::AddMarker);
    CHECK(emittedDomain.back().tick == 50);

    // Synchronous TimelineActionHandler intercepts timeline intents without headless Seek/AddMarker fallback.
    vm.setTimelineActionHandler([&](TimelineIntent const& intent) { handledIntents.push_back(intent); });
    std::size_t const domainCountWithHandler = emittedDomain.size();
    vm.dispatch(actions::SeekTo{180});
    vm.dispatch(actions::AddMarkerAtPlayhead{});
    vm.dispatch(actions::SplitClipAtPlayhead{});
    vm.dispatch(actions::TrimClipAtPlayhead{true});
    vm.dispatch(actions::ZoomTimelineIn{});
    CHECK(emittedDomain.size() == domainCountWithHandler);
    CHECK(handledIntents.size() == 5);
    CHECK(handledIntents[0].kind == TimelineIntent::Kind::SeekTo && handledIntents[0].tickArg == 180);
    CHECK(handledIntents[1].kind == TimelineIntent::Kind::AddMarkerAtPlayhead);
    CHECK(handledIntents[2].kind == TimelineIntent::Kind::SplitClipAtPlayhead);
    CHECK(handledIntents[3].kind == TimelineIntent::Kind::TrimClipInAtPlayhead);
    CHECK(handledIntents[4].kind == TimelineIntent::Kind::ZoomIn);

    // Feedback actions.
    vm.dispatch(actions::ShowToast{"Saved", 1.5f, feedback::ToastSeverity::Success});
    CHECK(vm.uiState().feedback.toast.visible);
    CHECK(vm.uiState().feedback.toast.message == "Saved");
    CHECK(vm.uiState().feedback.toast.severity == feedback::ToastSeverity::Success);
    vm.dispatch(actions::ClearToast{});
    CHECK(!vm.uiState().feedback.toast.visible);

    vm.dispatch(actions::ShowError{"Oops", "Bad input"});
    CHECK(vm.uiState().feedback.error.open);
    CHECK(vm.uiState().feedback.error.title == "Oops");
    CHECK(vm.uiState().feedback.error.message == "Bad input");
    vm.dispatch(actions::DismissError{});
    CHECK(!vm.uiState().feedback.error.open);

    // WorldPicker delegation.
    auto const hit = vm.pickBlock({1.0f, 2.0f, 3.0f}, {0.0f, -1.0f, 0.0f}, 64.0f);
    CHECK(hit.has_value() && (*hit == std::array<int, 3>{12, 64, -8}));
    CHECK(near(picker.lastMaxDistance, 64.0f));

    auto const token = vm.requestBlockPick({4.0f, 5.0f, 6.0f}, {1.0f, 0.0f, 0.0f}, 32.0f);
    CHECK(token == 42);
    auto const polled = vm.pollBlockPick(token);
    CHECK(picker.lastPolledToken == 42);
    CHECK(polled.state == BlockPickState::Hit);
    CHECK((polled.blockPos == std::array<int, 3>{3, 70, 5}));

    // Null world picker is safe.
    vm.setWorldPicker(nullptr);
    CHECK(!vm.pickBlock({0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, 10.0f).has_value());
    CHECK(vm.requestBlockPick({0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, 10.0f) == 0);
    CHECK(vm.pollBlockPick(42).state == BlockPickState::Idle);
}

} // namespace

void runEditorViewModelTests() {
    gFailureCount = 0;
    testInitializeAndPreferencePersistence();
    testSyncDomainStateModeOrbitReplayViewsAndFeedback();
    testDispatchExportFocusDomainCameraAudioHudTimelineAndWorldPicker();
    if (gFailureCount != 0) {
        std::cerr << gFailureCount << " EditorViewModel test(s) failed\n";
        std::exit(EXIT_FAILURE);
    }
}

namespace {

struct EditorViewModelAutoRunner {
    EditorViewModelAutoRunner() { runEditorViewModelTests(); }
} gEditorViewModelAutoRunner;

} // namespace
