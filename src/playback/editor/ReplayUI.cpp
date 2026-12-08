#include "ReplayUI.h"

#include "playback/editor/graphics/OverlayRenderer.h"
#include "playback/editor/graphics/RendererLifecycle.h"
#include "playback/editor/graphics/ReplayMouseHook.h"

#include "playback/editor/ui/ReplayEditor.h"
#include "playback/ports/PlatformHost.h"
#include "playback/record/Recorder.h"
#include "playback/replay/ReplaySession.h"
#include "playback/state/EditorContext.h"
#include "playback/state/EditorController.h"
#include "playback/state/browser/ReplayBrowserViewModel.h"
#include "playback/state/recording/RecordingViewModel.h"

#include <atomic>
#include <utility>

namespace playback::editor {
using namespace playback::state;

namespace {
EditorContext*                   gContext     = nullptr;
EditorController*                gController  = nullptr;
browser::ReplayBrowserViewModel* gBrowserVm   = nullptr;
recording::RecordingViewModel*   gRecordingVm = nullptr;
std::atomic_bool                 gUiHooked{false};
} // namespace

void bindEditorApp(
    EditorContext*                   context,
    EditorController*                controller,
    browser::ReplayBrowserViewModel* browserVm,
    recording::RecordingViewModel*   recordingVm
) {
    gContext     = context;
    gController  = controller;
    gBrowserVm   = browserVm;
    gRecordingVm = recordingVm;
}

bool hookReplayUIRendererInit(bool enable) { return editor::graphics::hookRendererInit(enable); }

bool isReplayUiHooked() { return gUiHooked.load(std::memory_order_acquire); }

bool hookReplayUI(bool enable) {
    auto cleanupUiState = [] {
        editor::graphics::setReplayUIActive(false);
        editor::graphics::setReplayMouseInputActive(false);
        record::Recorder::getInstance().setThumbnailCaptureProvider(nullptr);
        if (gController) gController->setRendererAvailable(false);
        ui::ReplayEditor::getInstance().shutdown();
        ui::ReplayEditor::getInstance().setBlockPicker({});
        ui::ReplayEditor::getInstance().setBlockPickRequester({});
        ui::ReplayEditor::getInstance().setBlockPickPoller({});
        editor::graphics::overlayRenderer().setViewModels(nullptr, nullptr);
        editor::graphics::overlayRenderer().setContext(nullptr);
        if (gController) gController->reset();
        if (gContext) gContext->reset();
    };

    if (enable) {
        if (gUiHooked.load(std::memory_order_acquire)) return true;
        if (!gContext || !gController) {
            ports::logError("Cannot hook replay UI before editor runtime is attached");
            return false;
        }
        gController->reset();
        gContext->reset();
        editor::graphics::overlayRenderer().setContext(gContext);
        editor::graphics::overlayRenderer().setViewModels(gBrowserVm, gRecordingVm);
        gController->setRendererAvailable(true);
        record::Recorder::getInstance().setThumbnailCaptureProvider(&editor::graphics::overlayRenderer());
        editor::graphics::setReplayUIActive(true);

        ui::ReplayEditor::getInstance().initialize();
        ui::ReplayEditor::getInstance().setBlockPicker([](state::editing::model::Vec3 const& origin,
                                                          state::editing::model::Vec3 const& direction,
                                                          float                              maxDistance) {
            return replay::ReplaySession::getInstance().pickBlock(origin, direction, maxDistance);
        });
        ui::ReplayEditor::getInstance().setBlockPickRequester([](state::editing::model::Vec3 const& origin,
                                                                 state::editing::model::Vec3 const& direction,
                                                                 float                              maxDistance) {
            return replay::ReplaySession::getInstance().requestBlockPick(origin, direction, maxDistance);
        });
        ui::ReplayEditor::getInstance().setBlockPickPoller([](uint64_t token) {
            auto const result = replay::ReplaySession::getInstance().pollBlockPick(token);
            return ui::EditorCommands::BlockPickResult{result.ready, result.block};
        });

        // Install early because the renderer-init callback is not guaranteed during enable().
        if (!hookReplayUIRendererInit(true)) {
            cleanupUiState();
            ports::logError("Unable to install the early D3D12 renderer hook; the replay timeline may be unavailable");
            return false;
        }
        if (!editor::graphics::hookD3D12(true)) {
            (void)hookReplayUIRendererInit(false);
            cleanupUiState();
            ports::logError("Unable to install replay ImGui timeline hooks");
            return false;
        }
        if (!editor::graphics::hookReplayMouse(true)) {
            (void)editor::graphics::hookD3D12(false);
            (void)hookReplayUIRendererInit(false);
            cleanupUiState();
            ports::logError("Unable to install replay mouse hook");
            return false;
        }
        gUiHooked.store(true, std::memory_order_release);
        return true;
    }

    if (!gUiHooked.load(std::memory_order_acquire)) return true;

    gUiHooked.store(false, std::memory_order_release);
    editor::graphics::setReplayUIActive(false);
    editor::graphics::setReplayMouseInputActive(false);
    record::Recorder::getInstance().setThumbnailCaptureProvider(nullptr);
    if (gController) gController->setRendererAvailable(false);

    bool ok = true;
    if (!hookReplayUIRendererInit(false)) {
        ports::logError("Unable to remove the early D3D12 renderer hook");
        ok = false;
    }
    if (!editor::graphics::hookD3D12(false)) {
        ports::logError("Unable to remove replay ImGui timeline hooks");
        ok = false;
    }
    if (!editor::graphics::hookReplayMouse(false)) {
        ports::logError("Unable to remove replay mouse hook");
        ok = false;
    }

    ui::ReplayEditor::getInstance().shutdown();
    ui::ReplayEditor::getInstance().setBlockPicker({});
    ui::ReplayEditor::getInstance().setBlockPickRequester({});
    ui::ReplayEditor::getInstance().setBlockPickPoller({});
    editor::graphics::overlayRenderer().setViewModels(nullptr, nullptr);
    editor::graphics::overlayRenderer().setContext(nullptr);
    if (gController) gController->reset();
    if (gContext) gContext->reset();
    return ok;
}

bool isReplayBrowserVisible() { return gContext ? gContext->snapshot().browser.visible : false; }

void tickReplayExportBeforeClientUpdate() {
    if (gController) gController->tickExportBeforeClientUpdate();
}

void tickReplayExportDuringGraphics() {
    if (gController) gController->tickExportDuringGraphics();
}

void tickReplayUI(bool hudVisible) {
    if (gController) gController->tick(hudVisible);
    replay::ReplaySession::getInstance().updateObserverPreview();
}

void submitEditorAction(EditorAction action) {
    if (gContext) gContext->submit(std::move(action));
}

void openRecordingDialog(recording::RecordDialogKind kind) {
    if (gRecordingVm) gRecordingVm->openDialog(kind);
}

void tickRecordingDialogs() {
    if (gRecordingVm) gRecordingVm->tick();
}

} // namespace playback::editor
