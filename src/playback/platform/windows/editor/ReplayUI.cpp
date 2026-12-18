#include "playback/platform/windows/editor/ReplayUI.h"

#include "playback/editor/graphics/OverlayRenderer.h"
#include "playback/editor/graphics/ReplayMouseHook.h"

#include "playback/ports/PlatformHost.h"
#include "playback/state/EditorContext.h"
#include "playback/state/EditorController.h"
#include "playback/state/browser/ReplayBrowserViewModel.h"
#include "playback/state/editor/EditorViewModel.h"
#include "playback/state/recording/RecordingViewModel.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <utility>

namespace playback::editor {
using namespace playback::state;

namespace {

struct OverlayBindings {
    ports::IWorldPicker*      picker;
    OverlayLifecycleCallbacks callbacks;
};

std::atomic<std::shared_ptr<OverlayBindings const>> gOverlayBindings;
// Teardown must use the same hooks that succeeded, even if the platform has since reset its bindings.
std::atomic<std::shared_ptr<OverlayBindings const>> gActiveBindings;

EditorContext*                   gContext     = nullptr;
EditorController*                gController  = nullptr;
browser::ReplayBrowserViewModel* gBrowserVm   = nullptr;
recording::RecordingViewModel*   gRecordingVm = nullptr;
state::editor::EditorViewModel*  gEditorVm    = nullptr;
std::mutex                       gThumbnailSinkMutex;
ThumbnailCaptureProviderSink     gThumbnailSink;

void notifyThumbnailCaptureProvider(visuals::ReplayThumbnailCaptureProvider* provider) {
    ThumbnailCaptureProviderSink sink;
    {
        std::lock_guard lock(gThumbnailSinkMutex);
        sink = gThumbnailSink;
    }
    if (sink) {
        sink(provider);
    }
}
} // namespace

void setPlatformOverlayBindings(ports::IWorldPicker* picker, OverlayLifecycleCallbacks callbacks) {
    gOverlayBindings.store(std::make_shared<OverlayBindings>(picker, std::move(callbacks)), std::memory_order_release);
}

void setThumbnailCaptureProviderSink(ThumbnailCaptureProviderSink sink) {
    std::lock_guard lock(gThumbnailSinkMutex);
    gThumbnailSink = std::move(sink);
}

void bindEditorApp(
    EditorContext*                   context,
    EditorController*                controller,
    browser::ReplayBrowserViewModel* browserVm,
    recording::RecordingViewModel*   recordingVm,
    state::editor::EditorViewModel*  editorVm
) {
    gContext     = context;
    gController  = controller;
    gBrowserVm   = browserVm;
    gRecordingVm = recordingVm;
    gEditorVm    = editorVm;
}

bool hookReplayUIRendererInit(bool enable) {
    auto bindings = gOverlayBindings.load(std::memory_order_acquire);
    if (!bindings || !bindings->callbacks.hookRendererInit) return !enable;
    return bindings->callbacks.hookRendererInit(enable);
}

bool isReplayUiHooked() { return gActiveBindings.load(std::memory_order_acquire) != nullptr; }

bool hookReplayUI(bool enable) {
    auto cleanupUiState = [] {
        graphics::setReplayUIActive(false);
        graphics::setReplayMouseInputActive(false);
        notifyThumbnailCaptureProvider(nullptr);
        if (gController) gController->setRendererAvailable(false);
        if (gEditorVm) {
            gEditorVm->setWorldPicker(nullptr);
            gEditorVm->resetSession();
        }
        graphics::overlayRenderer().setViewModels(nullptr, nullptr, nullptr);
        graphics::overlayRenderer().setContext(nullptr);
        if (gController) gController->reset();
        if (gContext) gContext->reset();
    };

    if (enable) {
        if (isReplayUiHooked()) return true;
        if (!gContext || !gController) {
            ports::logError("Cannot hook replay UI before editor runtime is attached");
            return false;
        }
        auto bindings = gOverlayBindings.load(std::memory_order_acquire);
        if (!bindings || !bindings->callbacks.hookRendererInit || !bindings->callbacks.hookOverlay
            || !bindings->callbacks.hookInput) {
            ports::logError("Cannot hook replay UI without platform overlay hooks");
            return false;
        }
        auto const& callbacks = bindings->callbacks;
        gController->reset();
        gContext->reset();
        graphics::overlayRenderer().setContext(gContext);
        graphics::overlayRenderer().setViewModels(gBrowserVm, gRecordingVm, gEditorVm);
        gController->setRendererAvailable(true);
        notifyThumbnailCaptureProvider(&graphics::overlayRenderer());
        graphics::setReplayUIActive(true);

        if (gEditorVm) {
            gEditorVm->setWorldPicker(bindings->picker);
            gEditorVm->initialize();
        }

        // Install early because the renderer-init callback is not guaranteed during enable().
        if (!callbacks.hookRendererInit(true)) {
            cleanupUiState();
            ports::logError("Unable to install the replay renderer initialization hook");
            return false;
        }
        if (!callbacks.hookOverlay(true)) {
            (void)callbacks.hookRendererInit(false);
            cleanupUiState();
            ports::logError("Unable to install replay overlay hook");
            return false;
        }
        if (!callbacks.hookInput(true)) {
            (void)callbacks.hookOverlay(false);
            (void)callbacks.hookRendererInit(false);
            cleanupUiState();
            ports::logError("Unable to install replay input hook");
            return false;
        }
        gActiveBindings.store(std::move(bindings), std::memory_order_release);
        return true;
    }

    auto bindings = gActiveBindings.exchange(nullptr, std::memory_order_acq_rel);
    if (!bindings) return true;

    graphics::setReplayUIActive(false);
    graphics::setReplayMouseInputActive(false);
    notifyThumbnailCaptureProvider(nullptr);
    if (gController) gController->setRendererAvailable(false);

    auto const& callbacks = bindings->callbacks;
    bool        ok        = true;
    if (!callbacks.hookRendererInit(false)) {
        ports::logError("Unable to remove the replay renderer initialization hook");
        ok = false;
    }
    if (!callbacks.hookOverlay(false)) {
        ports::logError("Unable to remove replay overlay hook");
        ok = false;
    }
    if (!callbacks.hookInput(false)) {
        ports::logError("Unable to remove replay input hook");
        ok = false;
    }

    if (gEditorVm) {
        gEditorVm->setWorldPicker(nullptr);
        gEditorVm->resetSession();
    }
    graphics::overlayRenderer().setViewModels(nullptr, nullptr, nullptr);
    graphics::overlayRenderer().setContext(nullptr);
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
    auto bindings = gOverlayBindings.load(std::memory_order_acquire);
    if (bindings && bindings->callbacks.onTickObserverPreview) {
        bindings->callbacks.onTickObserverPreview();
    }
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
