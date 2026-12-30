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

#include <mutex>
#include <unordered_set>
#include <utility>

namespace playback::editor {
namespace {

using namespace playback::i18n::literals;

std::mutex                                  gNativeMenuStateMutex;
std::unordered_set<EditorRuntimeHost const*> gNativeMenuOpenHosts;

bool loadPrevNativeMenuOpen(EditorRuntimeHost const* host) {
    std::lock_guard lock(gNativeMenuStateMutex);
    return gNativeMenuOpenHosts.contains(host);
}

void storePrevNativeMenuOpen(EditorRuntimeHost const* host, bool open) {
    std::lock_guard lock(gNativeMenuStateMutex);
    if (open) {
        gNativeMenuOpenHosts.insert(host);
    } else {
        gNativeMenuOpenHosts.erase(host);
    }
}

state::editor::EditorViewModel::RuntimeCallbacks runtimeCallbacks(EditorRuntimeHost::AgentControlHooks const& agent) {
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
    if (agent.query) callbacks.queryAgentControl = agent.query;
    if (agent.apply) callbacks.applyAgentControl = agent.apply;
    if (agent.copyAiInstructions) callbacks.copyAgentControlAiInstructions = agent.copyAiInstructions;
    if (agent.copyMcpCommand) callbacks.copyAgentControlMcpCommand = agent.copyMcpCommand;
    return callbacks;
}

char const* inspectorPageLabel(state::editor::InspectorPage page) noexcept {
    switch (page) {
    case state::editor::InspectorPage::Selection: return "selection";
    case state::editor::InspectorPage::World:     return "world";
    case state::editor::InspectorPage::Export:    return "export";
    case state::editor::InspectorPage::Settings:  return "settings";
    }
    return "unknown";
}

char const* editorModalLabel(state::editor::EditorModal modal) noexcept {
    switch (modal) {
    case state::editor::EditorModal::None:          return "none";
    case state::editor::EditorModal::Export:        return "export";
    case state::editor::EditorModal::ExportReceipt: return "export_receipt";
    case state::editor::EditorModal::Settings:      return "settings";
    case state::editor::EditorModal::CompactMenu:  return "compact_menu";
    }
    return "unknown";
}

char const* exportStateLabel(exporting::ExportState state) noexcept {
    switch (state) {
    case exporting::ExportState::Idle:       return "idle";
    case exporting::ExportState::Preparing:  return "preparing";
    case exporting::ExportState::Running:    return "running";
    case exporting::ExportState::Paused:     return "paused";
    case exporting::ExportState::Finalizing: return "finalizing";
    case exporting::ExportState::Cancelling: return "cancelling";
    case exporting::ExportState::Completed:  return "completed";
    case exporting::ExportState::Cancelled:  return "cancelled";
    case exporting::ExportState::Faulted:    return "faulted";
    }
    return "unknown";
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
    mEditorVm->setRuntimeCallbacks(runtimeCallbacks(mAgentControlHooks));
    mEditorVm->initialize();
    mEditorRootView->initializeInput();
}

EditorRuntimeHost::~EditorRuntimeHost() = default;

EditorBinding EditorRuntimeHost::binding() noexcept {
    return {mRecorder, *mEditorContext, *mRecordingVm, *mEditorVm, *mEditorRootView};
}

void EditorRuntimeHost::setAgentControlHooks(AgentControlHooks hooks) {
    mAgentControlHooks = std::move(hooks);
    mEditorVm->setRuntimeCallbacks(runtimeCallbacks(mAgentControlHooks));
}

void EditorRuntimeHost::setUiSemanticTreeEnabled(bool enabled) noexcept { mUiSemanticTree.setEnabled(enabled); }

std::string EditorRuntimeHost::uiSemanticTreeJson(std::size_t maxNodes) const {
    return mUiSemanticTree.toJson(maxNodes);
}

void EditorRuntimeHost::recordUiSemanticTree(state::EditorState const& model, game::SurfaceMetrics const& surface) {
    state::UiRect const screenRect{
        .x = 0.0f,
        .y = 0.0f,
        .w = static_cast<float>(surface.width),
        .h = static_cast<float>(surface.height),
    };
    auto const& ui                  = mEditorVm->uiState();
    bool const  editorShown         = model.editorVisible && !model.editorUiHidden;
    bool const  exportActive        = exporting::isExportActive(model.exportStatus.state);
    bool const  recordingDialogOpen = mRecordingVm && mRecordingVm->isDialogVisible();

    mUiSemanticTree.beginFrame(++mUiTreeFrameIndex);
    mUiSemanticTree.record({
        .path    = "/root",
        .id      = "playback.root",
        .label   = "Playback",
        .kind    = "root",
        .visible = true,
        .enabled = true,
        .value   = model.browser.visible ? "browser" : (model.editorVisible ? "editor" : "hidden"),
        .rect    = screenRect,
    });
    mUiSemanticTree.record({
        .path    = "/browser",
        .id      = "playback.browser",
        .label   = "Replay Browser",
        .kind    = "screen",
        .visible = model.browser.visible,
        .enabled = !model.browser.busy(),
        .value   = model.browser.visible ? (model.browser.busy() ? "busy" : "open") : "closed",
        .rect    = model.browser.visible ? screenRect : state::UiRect{},
    });
    mUiSemanticTree.record({
        .path    = "/editor",
        .id      = "playback.editor",
        .label   = "Replay Editor",
        .kind    = "screen",
        .visible = editorShown,
        .enabled = model.editorVisible,
        .value   = model.editorVisible
                     ? (model.editorUiHidden
                            ? "ui_hidden"
                            : (ui.mode == state::editor::EditorWorkspaceMode::Render ? "render" : "edit"))
                     : "closed",
        .rect    = editorShown ? screenRect : state::UiRect{},
    });
    mUiSemanticTree.record({
        .path    = "/replay",
        .id      = "playback.replay",
        .label   = model.activeReplayWorldName.empty() ? "Replay" : model.activeReplayWorldName,
        .kind    = "status",
        .visible = model.replayVisible,
        .enabled = model.replayVisible,
        .value   = model.replayVisible ? "active" : "inactive",
    });
    mUiSemanticTree.record({
        .path    = "/editor/playback",
        .id      = "playback.transport",
        .label   = "Playback",
        .kind    = "transport",
        .visible = model.editorVisible,
        .enabled = model.replayVisible,
        .value   = model.paused ? "paused" : "playing",
    });
    mUiSemanticTree.record({
        .path    = "/editor/inspector",
        .id      = "playback.inspector",
        .label   = "Inspector",
        .kind    = "tab",
        .visible = editorShown,
        .enabled = model.editorVisible,
        .value   = inspectorPageLabel(ui.inspectorPage),
    });
    mUiSemanticTree.record({
        .path    = "/editor/export",
        .id      = "playback.export",
        .label   = "Export",
        .kind    = "status",
        .visible = exportActive || model.editorVisible,
        .enabled = model.capabilities.videoExport,
        .value   = exportStateLabel(model.exportStatus.state),
    });
    if (ui.activeModal != state::editor::EditorModal::None) {
        mUiSemanticTree.record({
            .path    = "/editor/modal",
            .id      = "playback.modal",
            .label   = editorModalLabel(ui.activeModal),
            .kind    = "modal",
            .visible = true,
            .enabled = true,
            .modal   = true,
            .value   = editorModalLabel(ui.activeModal),
        });
    }
    if (recordingDialogOpen) {
        mUiSemanticTree.record({
            .path    = "/recording/dialog",
            .id      = "playback.recording_dialog",
            .label   = "Recording Dialog",
            .kind    = "modal",
            .visible = true,
            .enabled = true,
            .modal   = true,
            .value   = "open",
        });
    }
    mUiSemanticTree.endFrame();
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
        nativeMenuOpen = core::ui::evaluateNativeMenuOpen({
            .inWorld             = session.inWorld,
            .browserVisible      = model.browser.visible,
            .recordDialogVisible = recordDialogVisible,
            .screenOpen          = session.screenOpen,
            .screenName          = session.screenName,
            .scheduledPopCount   = session.scheduledPopCount,
            .prevNativeMenuOpen  = loadPrevNativeMenuOpen(this),
        });
        storePrevNativeMenuOpen(this, nativeMenuOpen);
        nonSpectatorMode = model.editorVisible && playback::core::replay::isNonSpectatorSession(session);
    } else {
        storePrevNativeMenuOpen(this, false);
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
    if (mUiSemanticTree.isEnabled()) {
        recordUiSemanticTree(*model, surface);
    }
}
} // namespace playback::editor
