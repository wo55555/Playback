#include "playback/editor/ui/ReplayEditor.h"

#include "playback/audio/PreviewAudio.h"
#include "playback/core/ui/InputModeTracker.h"
#include "playback/editor/input/EditorInput.h"
#include "playback/editor/input/KeyMap.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/ErrorDialog.h"
#include "playback/editor/ui/components/HistoryLabel.h"
#include "playback/editor/ui/components/Widgets.h"
#include "playback/ports/PlatformHost.h"
#include "playback/state/EditorLayoutStore.h"
#include "playback/state/editing/ClipOps.h"
#include "playback/state/editing/TimelineNavigation.h"

#include "imgui.h"
#include "imgui_internal.h"
#include "playback/core/i18n/I18n.h"

#include <algorithm>
#include <ranges>
#include <utility>

namespace playback::editor::ui {

using namespace playback::i18n::literals;

namespace {

constexpr float kExitHoldDuration      = 0.8f;
constexpr float kExitHoldFeedbackDelay = 0.12f;

bool usesOverlayInspectorDrawer(core::ui::LayoutClass layoutClass) noexcept {
    return layoutClass == core::ui::LayoutClass::Medium || layoutClass == core::ui::LayoutClass::Compact;
}

} // namespace

void loadIgnoredCustomPacketsPreference() { playback::state::loadIgnoredCustomPacketsPreference(); }

void loadRecordingIndicatorPreference() { playback::state::loadRecordingIndicatorPreference(); }

void saveRecordingIndicatorPreference(configuration::RecordingIndicatorPosition position) {
    playback::state::saveRecordingIndicatorPreference(position);
}

ReplayEditor& ReplayEditor::getInstance() {
    static ReplayEditor instance;
    return instance;
}

void ReplayEditor::initialize() {
    input::KeyMap::initialize();
    mModeManager.switchTo(EditorMode::Edit);
    loadLayoutPreferences();
}

void ReplayEditor::shutdown() {
    saveLayoutPreferences();
    mTimelineViewPreferences.clear();
    mActiveReplayPath.clear();
    mViewportMaximized   = false;
    mInspectorDrawerOpen = false;
    mTouchCameraRig.reset();
    mViewportPanel.clearCameraPath();
    mFrameState = nullptr;
    mSubmit     = nullptr;
    mSelection.clear();
    mLastExportState = exporting::ExportState::Idle;
    mToast.clear();
    mLastHistoryEventSeq        = 0;
    mExitHoldSeconds            = 0.0f;
    mExitHoldBlocked            = false;
    mLastTouchBackTimeSec       = -10.0;
    mEscapeConsumedByPopup      = false;
    mThirdPersonOrbitModeActive = false;
}

void ReplayEditor::setVideoAspectRatio(float aspectRatio) {
    mVideoAspectRatio = std::clamp(aspectRatio, 0.25f, 4.0f);
    mViewportPanel.setVideoAspectRatio(mVideoAspectRatio);
    saveLayoutPreferences();
}

void ReplayEditor::toggleCameraPath() {
    mCameraPathVisible = !mCameraPathVisible;
    saveLayoutPreferences();
}

void ReplayEditor::setInfoOverlayVisible(bool visible) {
    mViewportPanel.setInfoOverlayVisible(visible);
    saveLayoutPreferences();
}

void ReplayEditor::setAutoPreviewEnabled(bool enabled) {
    mViewportPanel.setAutoPreviewEnabled(enabled);
    saveLayoutPreferences();
}

void ReplayEditor::setCompositionGuides(guides::GuideSet set) {
    mViewportPanel.setCompositionGuides(set);
    saveLayoutPreferences();
}

void ReplayEditor::setSnapEnabled(bool enabled) {
    mTimelinePanel.setSnapEnabled(enabled);
    saveLayoutPreferences();
}

void ReplayEditor::setUiScaleTier(UiScaleTier tier) {
    mUiScaleTier = tier;
    setCurrentUiScaleTier(tier);
    saveLayoutPreferences();
}

void ReplayEditor::setLayoutPreference(core::ui::LayoutPreference pref) {
    mLayoutPreference = pref;
    setCurrentLayoutPreference(pref);
    saveLayoutPreferences();
}

std::optional<ports::InputMode> ReplayEditor::simulatedInputMode() const { return mSimulatedInputMode; }

void ReplayEditor::setSimulatedInputMode(std::optional<ports::InputMode> mode) {
    mSimulatedInputMode = mode;
    core::ui::globalInputModeTracker().setSimulatedInputMode(mode);
    saveLayoutPreferences();
}

void ReplayEditor::setCompactTimelineExpanded(bool expanded) {
    mCompactTimelineExpanded = expanded;
    saveLayoutPreferences();
}

void ReplayEditor::setTouchVirtualJoystickEnabled(bool enabled) {
    mShowTouchVirtualJoystick = enabled;
    saveLayoutPreferences();
}

bool ReplayEditor::isHudElementShown(visuals::HudElement element) const { return visuals::isHudElementShown(element); }

void ReplayEditor::setHudElementShown(visuals::HudElement element, bool shown) {
    visuals::setHudElementShown(element, shown);
    saveLayoutPreferences();
}

bool ReplayEditor::isPreviewAudioMuted() const { return audio::preview::isMuted(); }

void ReplayEditor::setPreviewAudioMuted(bool muted) {
    audio::preview::setMuted(muted);
    saveLayoutPreferences();
}

float ReplayEditor::previewAudioVolume() const { return audio::preview::volume(); }

void ReplayEditor::setPreviewAudioVolume(float volume, bool commit) {
    audio::preview::setVolume(volume);
    if (commit) saveLayoutPreferences();
}

bool ReplayEditor::isPreviewSilentWhilePaused() const { return audio::preview::isSilentWhilePaused(); }

void ReplayEditor::setPreviewSilentWhilePaused(bool silent) {
    audio::preview::setSilentWhilePaused(silent);
    saveLayoutPreferences();
}

void ReplayEditor::setShortcutKeyframeLensMode(ShortcutKeyframeLensMode mode) {
    mShortcutKeyframeLensMode = mode;
    saveLayoutPreferences();
}

void ReplayEditor::adjustThirdPersonOrbit(float deltaYaw, float deltaPitch, float deltaDistance) {
    playback::state::EditorAction action{playback::state::EditorActionType::AdjustThirdPersonOrbit};
    action.orbitDeltaYaw      = deltaYaw;
    action.orbitDeltaPitch    = deltaPitch;
    action.orbitDeltaDistance = deltaDistance;
    submitAction(std::move(action));
}

void ReplayEditor::resetThirdPersonOrbit() { submitAction({playback::state::EditorActionType::ResetThirdPersonOrbit}); }

void ReplayEditor::adjustFreeCamera(float forward, float right, float up, float deltaYaw, float deltaPitch) {
    submitAction(
        playback::state::EditorAction{
            .type              = playback::state::EditorActionType::AdjustFreeCamera,
            .freeCamForward    = forward,
            .freeCamRight      = right,
            .freeCamUp         = up,
            .freeCamDeltaYaw   = deltaYaw,
            .freeCamDeltaPitch = deltaPitch,
        }
    );
}

void ReplayEditor::showSelectionInspector() {
    mDetailsPanel.setPage(InspectorPage::Selection);
    if (usesOverlayInspectorDrawer(mEditorLayoutSolution.layoutClass)) {
        mInspectorDrawerOpen = true;
    }
}

void ReplayEditor::focusCameraKeyframe(std::string const& cameraId, int tick) {
    mTimelinePanel.queueCameraKeyframeSelection(cameraId, tick);
    showSelectionInspector();
}

void ReplayEditor::focusSpeedKeyframe(int tick) {
    mTimelinePanel.queueSpeedKeyframeSelection(tick);
    showSelectionInspector();
}

void ReplayEditor::focusFreezeKeyframe(int tick) {
    mTimelinePanel.queueFreezeKeyframeSelection(tick);
    showSelectionInspector();
}

void ReplayEditor::focusTimelapseKeyframe(int tick) {
    mTimelinePanel.queueTimelapseKeyframeSelection(tick);
    showSelectionInspector();
}

void ReplayEditor::focusTimeOfDayKeyframe(int tick) {
    mTimelinePanel.queueTimeOfDayKeyframeSelection(tick);
    showSelectionInspector();
}

void ReplayEditor::focusWeatherKeyframe(int tick) {
    mTimelinePanel.queueWeatherKeyframeSelection(tick);
    showSelectionInspector();
}

void ReplayEditor::loadLayoutPreferences() {
    auto const prefs          = playback::state::loadEditorLayoutPreferences();
    mDetailsWidthRatio        = prefs.detailsWidthRatio;
    mTimelineHeightRatio      = prefs.timelineHeightRatio;
    mVideoAspectRatio         = prefs.videoAspectRatio;
    mCameraPathVisible        = prefs.cameraPathVisible;
    mUiScaleTier              = uiScaleTierFromName(prefs.uiScaleTierName);
    mShortcutKeyframeLensMode = prefs.shortcutKeyframeLensFreeCamera ? ShortcutKeyframeLensMode::FreeCamera
                                                                     : ShortcutKeyframeLensMode::MatchPreview;
    mLayoutPreference         = prefs.layoutPreference;
    mSimulatedInputMode       = prefs.simulatedInputMode;
    mCompactTimelineExpanded  = prefs.compactTimelineExpanded;
    mShowTouchVirtualJoystick = prefs.showTouchVirtualJoystick;
    mViewportPanel.setInfoOverlayVisible(prefs.infoOverlayVisible);
    mViewportPanel.setAutoPreviewEnabled(prefs.autoPreviewEnabled);
    mViewportPanel.setCompositionGuides({
        .thirds = prefs.compositionGuidesThirds,
        .centre = prefs.compositionGuidesCentre,
        .safe   = prefs.compositionGuidesSafe,
    });
    mTimelinePanel.setSnapEnabled(prefs.snapEnabled);
    mTimelinePanel.setViewPreferences(prefs.trackListWidthRatio, 1.0f, 0.0f);
    mTimelineViewPreferences.clear();
    for (auto const& [replayPath, view] : prefs.timelineViews) {
        mTimelineViewPreferences.insert_or_assign(
            replayPath,
            TimelineViewPreferences{view.zoomScale, view.horizontalScroll}
        );
    }
    mActiveReplayPath.clear();
    mViewportPanel.setVideoAspectRatio(mVideoAspectRatio);
    setCurrentUiScaleTier(mUiScaleTier);
    setCurrentLayoutPreference(mLayoutPreference);
    core::ui::globalInputModeTracker().setSimulatedInputMode(mSimulatedInputMode);
}

void ReplayEditor::saveLayoutPreferences() const {
    playback::state::EditorLayoutPreferences prefs;
    prefs.detailsWidthRatio              = mDetailsWidthRatio;
    prefs.timelineHeightRatio            = mTimelineHeightRatio;
    prefs.videoAspectRatio               = mVideoAspectRatio;
    prefs.cameraPathVisible              = mCameraPathVisible;
    prefs.infoOverlayVisible             = mViewportPanel.isInfoOverlayVisible();
    prefs.autoPreviewEnabled             = mViewportPanel.isAutoPreviewEnabled();
    auto const guides                    = mViewportPanel.compositionGuides();
    prefs.compositionGuidesThirds        = guides.thirds;
    prefs.compositionGuidesCentre        = guides.centre;
    prefs.compositionGuidesSafe          = guides.safe;
    prefs.snapEnabled                    = mTimelinePanel.isSnapEnabled();
    prefs.uiScaleTierName                = std::string(uiScaleTierName(mUiScaleTier));
    prefs.layoutPreference               = mLayoutPreference;
    prefs.simulatedInputMode             = mSimulatedInputMode;
    prefs.compactTimelineExpanded        = mCompactTimelineExpanded;
    prefs.showTouchVirtualJoystick       = mShowTouchVirtualJoystick;
    prefs.shortcutKeyframeLensFreeCamera = (mShortcutKeyframeLensMode == ShortcutKeyframeLensMode::FreeCamera);
    prefs.trackListWidthRatio            = mTimelinePanel.trackListWidthRatio();
    for (auto const& [replayPath, preferences] : mTimelineViewPreferences) {
        if (replayPath == mActiveReplayPath) continue;
        prefs.timelineViews.insert_or_assign(
            replayPath,
            playback::state::TimelineViewPreferences{preferences.zoomScale, preferences.horizontalScroll}
        );
    }
    if (!mActiveReplayPath.empty()) {
        prefs.timelineViews.insert_or_assign(
            mActiveReplayPath,
            playback::state::TimelineViewPreferences{mTimelinePanel.zoomScale(), mTimelinePanel.horizontalScroll()}
        );
    }
    playback::state::saveEditorLayoutPreferences(prefs);
}

void ReplayEditor::syncTimelineViewPreferences(std::string_view replayPath) {
    if (mActiveReplayPath == replayPath) return;
    mViewportPanel.clearCameraPath();
    bool const enteringReplay = mActiveReplayPath.empty() && !replayPath.empty();

    if (!mActiveReplayPath.empty()) {
        mTimelineViewPreferences.insert_or_assign(
            mActiveReplayPath,
            TimelineViewPreferences{mTimelinePanel.zoomScale(), mTimelinePanel.horizontalScroll()}
        );
    }

    mActiveReplayPath.assign(replayPath);
    auto const preferences = mTimelineViewPreferences.find(mActiveReplayPath);
    if (enteringReplay || preferences == mTimelineViewPreferences.end()) {
        mTimelinePanel.setViewPreferences(mTimelinePanel.trackListWidthRatio(), 1.0f, 0.0f);
    } else {
        mTimelinePanel.setViewPreferences(
            mTimelinePanel.trackListWidthRatio(),
            preferences->second.zoomScale,
            preferences->second.horizontalScroll
        );
    }
}

playback::state::EditorState const& ReplayEditor::state() const {
    static playback::state::EditorState const empty;
    return mFrameState ? *mFrameState : empty;
}

void ReplayEditor::submitAction(playback::state::EditorAction action) const {
    if (mSubmit) (*mSubmit)(std::move(action));
}

bool ReplayEditor::prepareExportPage() {
    auto const& currentState = state();
    if (!currentState.capabilities.videoExport || currentState.totalTicks <= 0
        || exporting::isExportActive(currentState.exportStatus.state)) {
        return false;
    }
    mDetailsPanel.exportPage().prepare(
        currentState.totalTicks,
        currentState.capabilities.ffmpegVideoExport,
        exportStartTick(),
        exportEndTick()
    );
    mDetailsPanel.setPage(InspectorPage::Export);
    if (usesOverlayInspectorDrawer(mEditorLayoutSolution.layoutClass)) {
        mInspectorDrawerOpen = true;
    }
    return true;
}

void ReplayEditor::openExportDialog() { prepareExportPage(); }

void ReplayEditor::openExportSingleClip(std::string const& clipId) {
    if (prepareExportPage()) mDetailsPanel.exportPage().presetSingleClip(clipId);
}

void ReplayEditor::openExportScene(std::string const& sceneId) {
    if (!prepareExportPage()) return;
    auto const& project = state().project;
    mDetailsPanel.exportPage().presetScene(
        sceneId,
        project ? project->activeSceneId : std::string{},
        project ? project->scenes.size() : std::size_t{0}
    );
}

int ReplayEditor::exportStartTick() const { return state().project ? state().project->exportInTick : -1; }

int ReplayEditor::exportEndTick() const { return state().project ? state().project->exportOutTick : -1; }

void ReplayEditor::setExportRange(int inTick, int outTick) {
    playback::state::EditorAction action{playback::state::EditorActionType::SetSceneExportRange};
    action.tick          = inTick;
    action.secondaryTick = outTick;
    submitAction(std::move(action));
}

void ReplayEditor::markExportPoint(bool isIn) {
    int const totalTicks = std::max(0, state().totalTicks);
    if (totalTicks <= 0) return;
    auto const ctx  = frameContext();
    int const  tick = std::clamp(mTimelinePanel.displayTick(ctx), 0, totalTicks);
    mTimelinePanel.flushDebouncedSeek(ctx);
    int start = exportStartTick() < 0 ? 0 : std::clamp(exportStartTick(), 0, totalTicks);
    int end   = exportEndTick() < 0 ? totalTicks : std::clamp(exportEndTick(), 0, totalTicks);
    if (isIn) {
        if (tick >= end) end = totalTicks;
        start = tick;
    } else {
        if (tick <= start) start = 0;
        end = tick;
    }
    if (start >= end || (start <= 0 && end >= totalTicks)) {
        setExportRange(-1, -1);
    } else {
        setExportRange(start, end);
    }
}

void ReplayEditor::clearExportRange() { setExportRange(-1, -1); }

PanelContext ReplayEditor::frameContext() {
    static SubmitAction const noSubmit{};
    return {
        state(),
        mSelection,
        mSubmit ? *mSubmit : noSubmit,
        *this,
        graphics::currentRenderCameraProjection(),
        currentDisplayMetrics(),
        currentUiMetrics(),
        mEditorLayoutSolution,
        currentGestureOutput()
    };
}

void ReplayEditor::seekTo(int tick) { mTimelinePanel.seekTo(frameContext(), tick); }

void ReplayEditor::seekRelative(int tickDelta) { mTimelinePanel.seekRelative(frameContext(), tickDelta); }

void ReplayEditor::undo(std::size_t steps) {
    playback::state::EditorAction action{playback::state::EditorActionType::UndoEditorEdit};
    action.historySteps = std::max<std::size_t>(1, steps);
    submitAction(std::move(action));
}

void ReplayEditor::redo(std::size_t steps) {
    playback::state::EditorAction action{playback::state::EditorActionType::RedoEditorEdit};
    action.historySteps = std::max<std::size_t>(1, steps);
    submitAction(std::move(action));
}

bool ReplayEditor::deleteSelection() { return mTimelinePanel.deleteSelection(frameContext()); }

bool ReplayEditor::addKeyframeAtPlayhead() {
    auto const ctx = frameContext();
    mTimelinePanel.flushDebouncedSeek(ctx);
    return mTimelinePanel.addKeyframeAtPlayhead(ctx);
}

bool ReplayEditor::addCameraKeyframeAtPlayhead() {
    if (!addCameraKeyframeBlockedReason().empty()) return false;
    auto const ctx  = frameContext();
    int const  tick = std::clamp(mTimelinePanel.displayTick(ctx), 0, std::max(0, state().totalTicks));
    mTimelinePanel.flushDebouncedSeek(ctx);
    auto target = state::editing::ClipOps::resolveCameraKeyframeTarget(*state().project, mSelection, tick);
    playback::state::EditorAction action{playback::state::EditorActionType::AddCameraKeyframe};
    action.id   = target.cameraId;
    action.tick = tick;
    if (mShortcutKeyframeLensMode == ShortcutKeyframeLensMode::FreeCamera) {
        action.value = true;
        action.kind  = static_cast<int>(state::editing::model::CameraKeyframeMode::Interpolated);
    }
    submitAction(std::move(action));
    mTimelinePanel.queueCameraKeyframeSelection(std::move(target.cameraId), tick);
    showSelectionInspector();
    return true;
}

std::string ReplayEditor::addCameraKeyframeBlockedReason() {
    if (exporting::isExportActive(state().exportStatus.state)) {
        return "playback.refactorEditor.timeline.whyExporting"_tr();
    }
    auto const project = state().project;
    if (!project) return "playback.refactorEditor.timeline.whyNoProject"_tr();
    auto const ctx  = frameContext();
    int const  tick = std::clamp(mTimelinePanel.displayTick(ctx), 0, std::max(0, state().totalTicks));
    using state::editing::ClipOps::CameraKeyframeBlock;
    switch (state::editing::ClipOps::resolveCameraKeyframeTarget(*project, mSelection, tick).block) {
    case CameraKeyframeBlock::None:
        return {};
    case CameraKeyframeBlock::SelectedCameraLocked:
        return "playback.refactorEditor.timeline.whyTrackLocked"_tr();
    case CameraKeyframeBlock::KeyframeExists:
        return "playback.refactorEditor.timeline.whyKeyframeExists"_tr();
    case CameraKeyframeBlock::NoCamera:
        break;
    }
    return "playback.refactorEditor.timeline.whyNoKeyframeCamera"_tr();
}

bool ReplayEditor::selectAllKeyframes() { return mTimelinePanel.selectAllKeyframes(frameContext()); }

bool ReplayEditor::copySelection() { return mTimelinePanel.copySelection(frameContext()); }

bool ReplayEditor::pasteAtPlayhead() {
    auto const ctx = frameContext();
    mTimelinePanel.flushDebouncedSeek(ctx);
    return mTimelinePanel.pasteAtPlayhead(ctx);
}

bool ReplayEditor::addMarkerAtPlayhead() {
    auto const ctx = frameContext();
    mTimelinePanel.flushDebouncedSeek(ctx);
    return mTimelinePanel.addMarkerAtPlayhead(ctx);
}

bool ReplayEditor::canSplitClipAtPlayhead() { return mTimelinePanel.canSplitClipAtPlayhead(frameContext()); }

bool ReplayEditor::splitClipAtPlayhead() {
    auto const ctx = frameContext();
    mTimelinePanel.flushDebouncedSeek(ctx);
    return mTimelinePanel.splitClipAtPlayhead(ctx);
}

bool ReplayEditor::canTrimClipAtPlayhead(bool trimIn) {
    return mTimelinePanel.canTrimClipAtPlayhead(frameContext(), trimIn);
}

bool ReplayEditor::trimClipAtPlayhead(bool trimIn) {
    auto const ctx = frameContext();
    mTimelinePanel.flushDebouncedSeek(ctx);
    return mTimelinePanel.trimClipAtPlayhead(ctx, trimIn);
}

bool ReplayEditor::toggleSelectedClipExport() {
    auto const project = state().project;
    if (!project) return false;
    auto const ctx  = frameContext();
    int const  tick = mTimelinePanel.displayTick(ctx);
    mTimelinePanel.flushDebouncedSeek(ctx);
    static std::vector<int> const emptyTransitions;
    auto const&                   transitions =
        state().cameraTimeline ? state().cameraTimeline->dimensionTransitionTicks() : emptyTransitions;
    auto const hit =
        state::editing::ClipOps::resolveExportToggleClip(*project, mSelection, tick, state().totalTicks, transitions);
    if (!hit || hit.camera->locked) return false;
    playback::state::EditorAction action{playback::state::EditorActionType::SetClipExportEnabled};
    action.id    = hit.clip->id;
    action.value = !hit.clip->exportEnabled;
    submitAction(std::move(action));
    return true;
}

bool ReplayEditor::selectCameraByIndex(std::size_t index) {
    auto const project = state().project;
    if (!project || index >= project->cameras.size()) return false;

    auto const& camera = project->cameras[index];
    mSelection.select(state::editing::model::SelectedCamera{camera.id});
    // Matches the viewport dropdown: selecting a camera also previews through it.
    playback::state::EditorAction action{playback::state::EditorActionType::SetPreviewCamera};
    action.id = camera.id;
    submitAction(std::move(action));
    return true;
}

std::optional<std::array<int, 3>> ReplayEditor::pickBlock(
    state::editing::model::Vec3 const& origin,
    state::editing::model::Vec3 const& direction,
    float                              maxDistance
) const {
    return mBlockPicker ? mBlockPicker(origin, direction, maxDistance) : std::nullopt;
}

uint64_t ReplayEditor::requestBlockPick(
    state::editing::model::Vec3 const& origin,
    state::editing::model::Vec3 const& direction,
    float                              maxDistance
) {
    return mBlockPickRequester ? mBlockPickRequester(origin, direction, maxDistance) : 0;
}

EditorCommands::BlockPickResult ReplayEditor::pollBlockPick(uint64_t token) const {
    return mBlockPickPoller ? mBlockPickPoller(token) : EditorCommands::BlockPickResult{};
}

void ReplayEditor::draw(playback::state::EditorState const& state, SubmitAction const& submit) {
    bool const exportActive = exporting::isExportActive(state.exportStatus.state);
    if (!state.editorVisible && !exportActive) {
        mFrameState = &state;
        mSubmit     = &submit;
        mTimelinePanel.flushDebouncedSeek(frameContext());
        mFrameState                 = nullptr;
        mSubmit                     = nullptr;
        mThirdPersonOrbitModeActive = false;
        mToast.clear();
        if (!mActiveReplayPath.empty()) {
            mTimelineViewPreferences.insert_or_assign(
                mActiveReplayPath,
                TimelineViewPreferences{mTimelinePanel.zoomScale(), mTimelinePanel.horizontalScroll()}
            );
            mActiveReplayPath.clear();
        }
        return;
    }
    std::string_view replayPath;
    if (state.project) replayPath = state.project->projectPath;
    syncTimelineViewPreferences(replayPath);
    mFrameState       = &state;
    mSubmit           = &submit;
    mShellOverlayRect = {};
    mThirdPersonOrbitModeActive =
        state.editorVisible && state.followingRecordedPlayer && state.followThirdPerson && !exportActive;
    // A reloaded or edited project can drop the selected object; without this the inspector shows "missing".
    if (state.project) mSelection.pruneInvalid(*state.project);

    theme::apply();

    if (exportActive && mModeManager.current() != EditorMode::Render) {
        mModeManager.switchTo(EditorMode::Render);
        mRenderMode.reset();
    } else if (!exportActive && mModeManager.current() != EditorMode::Edit) {
        mModeManager.switchTo(EditorMode::Edit);
    }
    if (state.exportStatus.state == exporting::ExportState::Faulted
        && mLastExportState != exporting::ExportState::Faulted) {
        ErrorDialog::getInstance().show(std::string_view{}, state.exportStatus.message);
    }
    mLastExportState = state.exportStatus.state;

    auto        displayMetrics = currentDisplayMetrics();
    auto const& uiMetrics      = currentUiMetrics();
    if (displayMetrics.framebufferWidth <= 0.0f || displayMetrics.framebufferHeight <= 0.0f) {
        ImVec2 const displaySize         = ImGui::GetIO().DisplaySize;
        displayMetrics.framebufferWidth  = std::max(1.0f, displaySize.x);
        displayMetrics.framebufferHeight = std::max(1.0f, displaySize.y);
    }
    core::ui::EditorLayoutInput layoutIn{};
    layoutIn.displayMetrics      = displayMetrics;
    layoutIn.uiMetrics           = uiMetrics;
    layoutIn.previousClass       = mLastEditorLayoutClass;
    layoutIn.inspectorOpen       = mInspectorDrawerOpen;
    layoutIn.multiTrackOpen      = mCompactTimelineExpanded;
    layoutIn.focusCleanMode      = mViewportMaximized;
    layoutIn.inspectorWidthRatio = mDetailsWidthRatio;
    layoutIn.timelineHeightRatio = mTimelineHeightRatio;
    layoutIn.targetAspectRatio   = mVideoAspectRatio;
    mEditorLayoutSolution        = core::ui::solveEditorLayout(layoutIn);
    mLastEditorLayoutClass       = mEditorLayoutSolution.layoutClass;

    bool const isCompact  = mEditorLayoutSolution.layoutClass == core::ui::LayoutClass::Compact;
    bool const usesDrawer = usesOverlayInspectorDrawer(mEditorLayoutSolution.layoutClass);
    bool const popupOrTextOpen =
        ImGui::GetIO().WantTextInput || ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId);
    mEscapeConsumedByPopup        = !exportActive && popupOrTextOpen;
    bool const escapeConsumedByUi = !exportActive
                                 && (mViewportMaximized || (usesDrawer && mInspectorDrawerOpen)
                                     || (isCompact && mCompactTimelineExpanded) || popupOrTextOpen);
    if (!exportActive && state.editorVisible) widgets::closeTopPopupOnEscape();

    if (state.historyEvent.seq != mLastHistoryEventSeq) {
        mLastHistoryEventSeq = state.historyEvent.seq;
        if (state.historyEvent.kind != playback::state::EditorHistoryEventKind::None && !exportActive
            && state.editorVisible) {
            auto const  labelText = translateHistoryLabel(state.historyEvent.label);
            std::string message;
            if (state.historyEvent.kind == playback::state::EditorHistoryEventKind::Undo) {
                message = state.historyEvent.steps > 1
                            ? "playback.refactorEditor.toast.undoSteps"_tr(state.historyEvent.steps, labelText)
                            : "playback.refactorEditor.toast.undo"_tr(labelText);
            } else if (state.historyEvent.kind == playback::state::EditorHistoryEventKind::Redo) {
                message = state.historyEvent.steps > 1
                            ? "playback.refactorEditor.toast.redoSteps"_tr(state.historyEvent.steps, labelText)
                            : "playback.refactorEditor.toast.redo"_tr(labelText);
            }
            if (!message.empty()) mToast.show(std::move(message));
        }
    }

    auto const ctx = frameContext();
    mTimelinePanel.applyPendingSelection(ctx);
    if (mModeManager.current() == EditorMode::Render) {
        mRenderMode.draw(ctx);
    } else {
        mEditMode.draw(ctx);
        if (mDetailsPanel.exportPage().takeWorldPageRequest()) {
            mDetailsPanel.setPage(InspectorPage::World);
            if (usesDrawer) mInspectorDrawerOpen = true;
        }
        // Keep the live 3D preview running behind non-modal drawers while excluding the drawer rect from camera
        // capture.
        if (mInspectorDrawerOpen && (mShellOverlayRect.GetWidth() <= 0.0f || mShellOverlayRect.GetHeight() <= 0.0f)) {
            char const* const drawerWindow = isCompact ? "##CompactDetailsDrawer" : "##MediumInspectorDrawer";
            if (ImGuiWindow const* drawer = ImGui::FindWindowByName(drawerWindow);
                drawer && drawer->Active && drawer->Size.x > 0.0f && drawer->Size.y > 0.0f) {
                mShellOverlayRect = {
                    drawer->Pos,
                    {drawer->Pos.x + drawer->Size.x, drawer->Pos.y + drawer->Size.y}
                };
            }
        }
    }

    if (exportActive || !state.editorVisible) {
        mToast.clear();
    } else {
        ImVec2     toastPos{};
        ImVec2     toastSize{};
        Rect const vpRect = mViewportPanel.videoRect();
        if (vpRect.GetWidth() > 0.0f && vpRect.GetHeight() > 0.0f) {
            toastPos           = vpRect.min;
            toastSize          = {vpRect.GetWidth(), vpRect.GetHeight()};
            Rect const overlay = mViewportPanel.overlayRect();
            if (mViewportMaximized && overlay.GetHeight() > 0.0f && overlay.min.y > toastPos.y) {
                toastSize.y = std::min(toastSize.y, overlay.min.y - toastPos.y);
            }
        }
        mToast.draw(toastPos, toastSize, ImGui::GetIO().DeltaTime);
    }

    ErrorDialog::getInstance().draw();
    if (!currentUiMetrics().isTouch()) {
        updateExitHold(escapeConsumedByUi);
    } else {
        mExitHoldSeconds = 0.0f;
        mExitHoldBlocked = false;
    }
    if (!exportActive) {
        handleKeyboardShortcuts();
        updateFollowExitTap();
    }

    mFrameState = nullptr;
    mSubmit     = nullptr;
}

// `escapeConsumedByUi` is sampled before the panels draw: a press that closes a popup, leaves a text field or
// restores the maximized viewport is already spent and must not also count towards leaving the editor.
void ReplayEditor::updateExitHold(bool escapeConsumedByUi) {
    ImGuiIO const& io = ImGui::GetIO();
    if (!ImGui::IsKeyDown(ImGuiKey_Escape)) {
        mExitHoldSeconds = 0.0f;
        mExitHoldBlocked = false;
        return;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) mExitHoldBlocked = escapeConsumedByUi;
    if (mExitHoldBlocked) {
        mExitHoldSeconds = 0.0f;
        return;
    }

    float const previous  = mExitHoldSeconds;
    mExitHoldSeconds     += io.DeltaTime;
    if (previous < kExitHoldDuration && mExitHoldSeconds >= kExitHoldDuration) {
        submitAction({playback::state::EditorActionType::StopReplay});
        return;
    }
    if (mExitHoldSeconds < kExitHoldFeedbackDelay) return;

    float const  progress = std::clamp(mExitHoldSeconds / kExitHoldDuration, 0.0f, 1.0f);
    auto const   label    = "playback.refactorEditor.menu.exitHoldPrompt"_tr();
    float const  pad      = 10.0f * metrics::scale();
    ImVec2 const textSize = ImGui::CalcTextSize(label.c_str());
    ImVec2 const size{textSize.x + pad * 2.0f, textSize.y + pad * 2.0f};
    ImVec2 const origin{
        ImGui::GetMainViewport()->Pos.x + (ImGui::GetMainViewport()->Size.x - size.x) * 0.5f,
        ImGui::GetMainViewport()->Pos.y + metrics::font() * 3.0f
    };
    float const barHeight = std::max(3.0f, 3.0f * metrics::scale());

    auto* drawList = ImGui::GetForegroundDrawList();
    drawList->AddRectFilled(origin, {origin.x + size.x, origin.y + size.y}, theme::kOverlayBg, size.y * 0.5f);
    drawList->AddText({origin.x + pad, origin.y + pad}, theme::kText, label.c_str());
    ImVec2 const barMin{origin.x + size.y * 0.5f, origin.y + size.y - barHeight - 3.0f};
    float const  barWidth = size.x - size.y;
    drawList->AddRectFilled(barMin, {barMin.x + barWidth, barMin.y + barHeight}, theme::kRangeTrack, barHeight * 0.5f);
    drawList->AddRectFilled(
        barMin,
        {barMin.x + barWidth * progress, barMin.y + barHeight},
        theme::kWarning,
        barHeight * 0.5f
    );
}

// A lone Shift tap leaves spectating, so Shift+click and Ctrl+Shift chords stay free.
void ReplayEditor::updateFollowExitTap() {
    ImGuiIO const& io        = ImGui::GetIO();
    bool const     shiftDown = ImGui::IsKeyDown(ImGuiKey_LeftShift) || ImGui::IsKeyDown(ImGuiKey_RightShift);
    if (!shiftDown) {
        bool const tapped   = mFollowExitTapArmed;
        mFollowExitTapArmed = false;
        if (!tapped || !state().followingRecordedPlayer || input::isGameInputCaptured() || io.WantTextInput
            || ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId)) {
            return;
        }
        playback::state::EditorAction action{playback::state::EditorActionType::SetFollowRecordedPlayer};
        action.value = false;
        submitAction(std::move(action));
        return;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_LeftShift, false) || ImGui::IsKeyPressed(ImGuiKey_RightShift, false)) {
        mFollowExitTapArmed = !io.KeyCtrl && !io.KeyAlt && !ImGui::IsAnyMouseDown();
        return;
    }
    if (!mFollowExitTapArmed) return;
    if (io.KeyCtrl || io.KeyAlt || ImGui::IsAnyMouseDown() || io.MouseWheel != 0.0f || io.MouseWheelH != 0.0f) {
        mFollowExitTapArmed = false;
        return;
    }
    for (int key = ImGuiKey_NamedKey_BEGIN; key < ImGuiKey_ReservedForModCtrl; ++key) {
        if (key == ImGuiKey_LeftShift || key == ImGuiKey_RightShift) continue;
        if (ImGui::IsKeyPressed(static_cast<ImGuiKey>(key), false)) {
            mFollowExitTapArmed = false;
            return;
        }
    }
}

void ReplayEditor::handleKeyboardShortcuts() {
    using input::EditorKeybind;

    // While the camera is being driven the game owns the keyboard; only the exit hold stays live.
    if (input::isGameInputCaptured()) return;

    ImGuiIO& io = ImGui::GetIO();
    if (io.WantTextInput || ImGui::IsAnyItemActive() || ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId)) {
        return;
    }

    if (!mEscapeConsumedByPopup && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        if (usesOverlayInspectorDrawer(mEditorLayoutSolution.layoutClass) && mInspectorDrawerOpen) {
            mLastTouchBackTimeSec = -10.0;
            mInspectorDrawerOpen  = false;
            return;
        }
        if (mEditorLayoutSolution.layoutClass == core::ui::LayoutClass::Compact && mCompactTimelineExpanded) {
            mLastTouchBackTimeSec = -10.0;
            setCompactTimelineExpanded(false);
            return;
        }
        if (mViewportMaximized) {
            mLastTouchBackTimeSec = -10.0;
            mViewportMaximized    = false;
            return;
        }
        if (mSelection.hasSelection()) {
            mLastTouchBackTimeSec = -10.0;
            mSelection.clear();
            return;
        }
        if (currentUiMetrics().isTouch()) {
            double const nowSec = ImGui::GetTime();
            if (nowSec - mLastTouchBackTimeSec <= 2.0) {
                mLastTouchBackTimeSec = -10.0;
                submitAction({playback::state::EditorActionType::StopReplay});
            } else {
                mLastTouchBackTimeSec = nowSec;
                mToast.show("editor.toast.back_again_to_exit"_tr());
            }
            return;
        }
    }
    if (input::KeyMap::pressed(EditorKeybind::ClearSelection)) {
        mSelection.clear();
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::SelectAll)) {
        (void)selectAllKeyframes();
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::Copy)) {
        (void)copySelection();
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::Paste)) {
        (void)pasteAtPlayhead();
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::InsertMarker)) {
        (void)addMarkerAtPlayhead();
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::SelectTool)) {
        setTimelineTool(TimelineTool::Select);
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::BoxSelectTool)) {
        setTimelineTool(TimelineTool::BoxSelect);
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::RazorTool)) {
        setTimelineTool(TimelineTool::Razor);
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::PenTool)) {
        setTimelineTool(TimelineTool::Pen);
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::SplitClip)) {
        (void)splitClipAtPlayhead();
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::ToggleClipExport)) {
        (void)toggleSelectedClipExport();
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::TrimClipInToPlayhead)) {
        (void)trimClipAtPlayhead(true);
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::TrimClipOutToPlayhead)) {
        (void)trimClipAtPlayhead(false);
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::ClearExportRange)) {
        clearExportRange();
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::PreviousMarker, true)) {
        mTimelinePanel.seekAdjacentMarker(frameContext(), false);
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::NextMarker, true)) {
        mTimelinePanel.seekAdjacentMarker(frameContext(), true);
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::SaveProject)) {
        submitAction({playback::state::EditorActionType::SaveProject});
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::Undo, true)) {
        undo();
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::Redo, true)) {
        redo();
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::ToggleViewportMaximized)) {
        toggleViewportMaximized();
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::OpenExport)) {
        openExportDialog();
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::DeleteSelection)) {
        (void)deleteSelection();
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::AddKeyframe)) {
        (void)addKeyframeAtPlayhead();
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::AddCameraTrack)) {
        submitAction({playback::state::EditorActionType::AddFreeCamera});
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::ToggleFollowPerspective)) {
        if (state().followingRecordedPlayer) {
            playback::state::EditorAction action{playback::state::EditorActionType::SetFollowThirdPerson};
            action.value = !state().followThirdPerson;
            submitAction(std::move(action));
        }
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::SelectCamera1)) {
        (void)selectCameraByIndex(0);
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::SelectCamera2)) {
        (void)selectCameraByIndex(1);
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::SelectCamera3)) {
        (void)selectCameraByIndex(2);
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::JumpStart)) {
        mTimelinePanel.seekSmartEdge(frameContext(), false);
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::JumpEnd)) {
        mTimelinePanel.seekSmartEdge(frameContext(), true);
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::SeekTickLeft, true)) {
        mTimelinePanel.seekRelative(frameContext(), -1);
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::SeekTickRight, true)) {
        mTimelinePanel.seekRelative(frameContext(), 1);
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::SeekSecondLeft, true)) {
        mTimelinePanel.seekRelative(frameContext(), -20);
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::SeekSecondRight, true)) {
        mTimelinePanel.seekRelative(frameContext(), 20);
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::PreviousEditPoint, true)) {
        mTimelinePanel.seekAdjacentEditPoint(frameContext(), false);
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::NextEditPoint, true)) {
        mTimelinePanel.seekAdjacentEditPoint(frameContext(), true);
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::ZoomOutTimeline, true)) {
        mTimelinePanel.zoomOut();
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::ZoomInTimeline, true)) {
        mTimelinePanel.zoomIn();
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::ResetTimelineZoom)) {
        mTimelinePanel.resetZoom();
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::IncreaseUiScale)) {
        setUiScaleTier(steppedUiScaleTier(mUiScaleTier, 1, ImGui::GetIO().DisplaySize.y));
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::DecreaseUiScale)) {
        setUiScaleTier(steppedUiScaleTier(mUiScaleTier, -1, ImGui::GetIO().DisplaySize.y));
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::ResetUiScale)) {
        setUiScaleTier(UiScaleTier::Auto);
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::TogglePlayback)) {
        mTimelinePanel.flushDebouncedSeek(frameContext());
        submitAction({playback::state::EditorActionType::TogglePause});
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::MarkExportIn)) {
        markExportPoint(true);
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::MarkExportOut)) {
        markExportPoint(false);
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::JumpExportIn)) {
        seekTo(
            state::editing::TimelineNavigation::resolveExportPointTick(
                state().totalTicks,
                exportStartTick(),
                exportEndTick(),
                false
            )
        );
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::JumpExportOut)) {
        seekTo(
            state::editing::TimelineNavigation::resolveExportPointTick(
                state().totalTicks,
                exportStartTick(),
                exportEndTick(),
                true
            )
        );
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::DecreaseSpeed, true)) {
        submitAction({playback::state::EditorActionType::DecreaseSpeed});
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::IncreaseSpeed, true)) {
        submitAction({playback::state::EditorActionType::IncreaseSpeed});
    }
}

} // namespace playback::editor::ui
