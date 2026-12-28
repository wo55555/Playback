#include "playback/editor/EditorRuntimeHost.h"

#include "playback/Playback.h"
#include "playback/audio/PreviewAudio.h"
#include "playback/core/i18n/I18n.h"
#include "playback/core/recording/Recorder.h"
#include "playback/core/replay/ReplayScreenPreviewState.h"
#include "playback/core/replay/Replayer.h"
#include "playback/core/replay/SimulationModePolicy.h"
#include "playback/core/ui/InputModeTracker.h"
#include "playback/core/ui/OverlayFramePolicy.h"
#include "playback/editor/graphics/ReplayUILayout.h"
#include "playback/editor/ui/EditorRootView.h"
#include "playback/editor/ui/components/HistoryLabel.h"
#include "playback/exporting/ExportSession.h"
#include "playback/screen/RecordControlsHooks.h"
#include "playback/screen/RecordDialogs.h"
#include "playback/screen/SelectReplayScreen.h"
#include "playback/state/EditorContext.h"
#include "playback/state/EditorController.h"
#include "playback/state/ReplayBrowserViewModel.h"
#include "playback/state/RecordingViewModel.h"
#include "playback/utils/Log.h"
#include "playback/visuals/ReplayHudVisibility.h"

#include <utility>

namespace playback::editor {
namespace {

using namespace playback::i18n::literals;

state::editor::EditorViewModel::RuntimeCallbacks runtimeCallbacks() {
    state::editor::EditorViewModel::RuntimeCallbacks callbacks{};
    callbacks.onUiScaleTierChanged      = [](core::ui::UiScaleTier tier) { editor::ui::setCurrentUiScaleTier(tier); };
    callbacks.onUiScaleFactorChanged    = [](float factor) { editor::ui::setCurrentCustomUiScaleFactor(factor); };
    callbacks.onLayoutPreferenceChanged = [](core::ui::LayoutPreference pref) {
        editor::ui::setCurrentLayoutPreference(pref);
    };
    callbacks.onSimulatedInputModeChanged = [](std::optional<core::ui::InputMode> mode) {
        core::ui::globalInputModeTracker().setSimulatedInputMode(mode);
    };
    callbacks.onHudElementShownChanged = [](visuals::HudElement element, bool shown) {
        visuals::setHudElementShown(element, shown);
    };
    callbacks.queryHudElementShown = [](visuals::HudElement element) { return visuals::isHudElementShown(element); };
    callbacks.onPreviewAudioMutedChanged             = [](bool muted) { audio::preview::setMuted(muted); };
    callbacks.onPreviewAudioVolumeChanged            = [](float volume) { audio::preview::setVolume(volume); };
    callbacks.onPreviewAudioSilentWhilePausedChanged = [](bool silent) {
        audio::preview::setSilentWhilePaused(silent);
    };
    callbacks.queryPreviewAudio = []() {
        return state::editor::PreviewAudioUiState{
            .muted             = audio::preview::isMuted(),
            .volume            = audio::preview::volume(),
            .silentWhilePaused = audio::preview::isSilentWhilePaused(),
        };
    };
    callbacks.queryPreviewAudioMuted             = []() { return audio::preview::isMuted(); };
    callbacks.queryPreviewAudioVolume            = []() { return audio::preview::volume(); };
    callbacks.queryPreviewAudioSilentWhilePaused = []() { return audio::preview::isSilentWhilePaused(); };
    callbacks.onRecordingIndicatorChanged        = [](configuration::RecordingIndicatorPosition pos) {
        screen::setRecordingIndicatorPosition(pos);
    };
    callbacks.formatHistoryToast = [](state::EditorHistoryEvent const& event) -> std::string {
        if (event.kind == state::EditorHistoryEventKind::None) return {};
        auto const labelText = editor::ui::translateHistoryLabel(event.label);
        if (event.kind == state::EditorHistoryEventKind::Undo) {
            return event.steps > 1 ? "playback.refactorEditor.toast.undoSteps"_tr(event.steps, labelText)
                                   : "playback.refactorEditor.toast.undo"_tr(labelText);
        }
        if (event.kind == state::EditorHistoryEventKind::Redo) {
            return event.steps > 1 ? "playback.refactorEditor.toast.redoSteps"_tr(event.steps, labelText)
                                   : "playback.refactorEditor.toast.redo"_tr(labelText);
        }
        return {};
    };
    return callbacks;
}

} // namespace

EditorRuntimeHost::EditorRuntimeHost(
    game::Context& context,
    core::recording::Recorder& recorder,
    core::replay::Replayer& replayer,
    exporting::ExportSession& exportSession
)
: EditorRuntimeHost(game::host(context), recorder, replayer, exportSession) {}

EditorRuntimeHost::EditorRuntimeHost(
    game::IPlatformHost& host,
    core::recording::Recorder& recorder,
    core::replay::Replayer& replayer,
    exporting::ExportSession& exportSession
)
: mHost(host), mRecorder(recorder), mReplayer(replayer), mExport(exportSession), mPreferences(mHost),
  mEditorContext(std::make_unique<state::EditorContext>(mReplayer)),
  mController(std::make_unique<state::EditorController>(*mEditorContext, mReplayer, mExport)),
  mRecordingVm(std::make_unique<state::recording::RecordingViewModel>(&mRecorder)),
  mBrowserVm(std::make_unique<state::browser::ReplayBrowserViewModel>()),
  mEditorVm(std::make_unique<state::editor::EditorViewModel>(&mPreferences, mHost)),
  mBrowserScreen(std::make_unique<screen::select_replay::SelectReplayScreen>()),
  mEditorRootView(std::make_unique<ui::EditorRootView>()) {
    auto submit = [ctx = mEditorContext.get()](state::EditorAction action) { ctx->submit(std::move(action)); };
    mBrowserVm->setDomainSubmitter(submit);
    mEditorVm->setDomainSubmitter(submit);
    mEditorVm->setRuntimeCallbacks(runtimeCallbacks());
    mEditorVm->initialize();
    mEditorRootView->initializeInput();
}

EditorRuntimeHost::~EditorRuntimeHost() = default;

EditorBinding EditorRuntimeHost::binding() noexcept {
    return {mRecorder, *mEditorContext, *mRecordingVm, *mEditorVm, *mEditorRootView};
}

void EditorRuntimeHost::flushProject() { mController->flushProject(); }

void EditorRuntimeHost::onCapabilitiesChanged(game::CapabilitySnapshot const& caps) {
    // WorldCapture checks async archive export independently of offline video rendering.
    mVideoExportReady = caps.offlineRender.available && caps.frameCapture.available && caps.exportClock.available;
    if (!mVideoExportReady && mExport.isExportActive()) {
        log::warn(mHost.context(), "Cancelling export after loss of render capabilities");
        mExport.cancelExport();
    }
}

void EditorRuntimeHost::applyCommands() {
    mRecordingVm->tick();
    mController->tick(!mReplayer.isReplayWorldTransitioning() && mReplayer.isReplayWorldReady());
}

void EditorRuntimeHost::publish() {
    auto model = mEditorContext->snapshot();
    // Batch labels and the between-jobs Preparing state belong to the controller.
    if (!model.exportStatus.batchTotal) model.exportStatus = mExport.exportStatus();
    model.capabilities.videoExport &= mVideoExportReady;
    model.capabilities.ffmpegVideoExport &= model.capabilities.videoExport;
    bool const exportActive        = mExport.isExportActive();
    bool const recordDialogVisible = mRecordingVm->isDialogVisible();
    bool       nativeMenuOpen      = false;
    bool       nonSpectatorMode    = false;
    if (core::ui::shouldQueryFrameSessionState({
            .editorVisible       = model.editorVisible,
            .browserVisible      = model.browser.visible,
            .recordDialogVisible = recordDialogVisible,
            .exportActive        = exportActive,
        })) {
        auto const session = mHost.clientSession().sessionState();
        bool const nonHudScreen = session.inWorld && !model.browser.visible && !recordDialogVisible && session.screenOpen
                               && !session.screenName.empty() && session.screenName != "hud_screen";
        bool const poppableScreen = nonHudScreen && core::replay::isReplayPoppableScreen(session.screenName);
        bool const screenPreview =
            session.replayPreview
            || (poppableScreen && mReplayer.hasJoinedReplayWorld() && mReplayer.presentation().visibility.screenPreview);
        nativeMenuOpen   = nonHudScreen && !(screenPreview && poppableScreen);
        nonSpectatorMode = model.editorVisible && playback::core::replay::isNonSpectatorSession(session);
    }
    auto const frame = core::ui::evaluateOverlayFramePolicy({
        .transitioning       = mReplayer.isReplayWorldTransitioning(),
        .browserVisible      = model.browser.visible,
        .editorVisible       = model.editorVisible,
        .exportActive        = exportActive,
        .recordDialogVisible = recordDialogVisible,
        .autoPreviewEnabled  = mAutoPreview.load(),
        .nativeMenuOpen      = nativeMenuOpen,
        .editorUiHidden      = model.editorVisible && model.editorUiHidden,
        .nonSpectatorMode    = nonSpectatorMode,
    });
    mReplayer.setFullscreenNativeControl(frame.nativeEditControl, frame.suppressPreview);
    model.browser.visible = frame.browserOpen;
    model.editorVisible = frame.editorOpen;
    auto snapshot = std::make_shared<state::EditorState const>(std::move(model));
    std::lock_guard lock(mFrameMutex);
    mFrame.swap(snapshot);
}

void EditorRuntimeHost::draw(game::SurfaceMetrics const& surface, float dtSeconds) {
    if (!surface.width || !surface.height) return;
    std::shared_ptr<state::EditorState const> model;
    {
        std::lock_guard lock(mFrameMutex);
        model = mFrame;
    }
    if (!model) return;
    if (model->browser.visible) {
        mBrowserVm->syncDomainState(model->browser);
        mBrowserScreen->draw(*mBrowserVm);
    } else if (model->editorVisible) {
        mEditorVm->syncDomainState(*model, dtSeconds);
        mEditorRootView->draw(*mEditorVm);
        mAutoPreview.store(mEditorVm->uiState().autoPreviewEnabled);
    }
    screen::drawRecordingDialogs(*mRecordingVm);
}
} // namespace playback::editor
