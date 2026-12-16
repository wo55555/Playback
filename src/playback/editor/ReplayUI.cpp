#include "ReplayUI.h"

#include "playback/editor/graphics/OverlayRenderer.h"
#include "playback/editor/graphics/RendererLifecycle.h"
#include "playback/editor/graphics/ReplayMouseHook.h"

#include "playback/ports/IWorldPicker.h"
#include "playback/ports/PlatformHost.h"
#include "playback/replay/WindowsReplayHookBridge.h"
#include "playback/state/EditorContext.h"
#include "playback/state/EditorController.h"
#include "playback/state/browser/ReplayBrowserViewModel.h"
#include "playback/state/editor/EditorViewModel.h"
#include "playback/state/recording/RecordingViewModel.h"

#include <atomic>
#include <mutex>
#include <utility>

namespace playback::editor {
using namespace playback::state;

namespace {

class WindowsWorldPicker final : public ports::IWorldPicker {
public:
    [[nodiscard]] std::optional<std::array<int, 3>> pickBlock(
        std::array<float, 3> const& origin,
        std::array<float, 3> const& direction,
        float                       maxDistance
    ) const override {
        auto* bridge = replay::tryActiveReplayHookBridge();
        if (!bridge) {
            return std::nullopt;
        }
        return bridge
            ->pickBlock({origin[0], origin[1], origin[2]}, {direction[0], direction[1], direction[2]}, maxDistance);
    }

    [[nodiscard]] std::uint64_t requestBlockPick(
        std::array<float, 3> const& origin,
        std::array<float, 3> const& direction,
        float                       maxDistance
    ) override {
        auto* bridge = replay::tryActiveReplayHookBridge();
        if (!bridge) {
            return 0;
        }
        return bridge->requestBlockPick(
            {origin[0], origin[1], origin[2]},
            {direction[0], direction[1], direction[2]},
            maxDistance
        );
    }

    [[nodiscard]] ports::BlockPickResult pollBlockPick(std::uint64_t token) const override {
        if (token == 0) {
            return {
                ports::BlockPickState::Idle,
                {0, 0, 0}
            };
        }
        auto* bridge = replay::tryActiveReplayHookBridge();
        if (!bridge) {
            return {
                ports::BlockPickState::Idle,
                {0, 0, 0}
            };
        }
        return bridge->pollBlockPickPort(token);
    }
};

EditorContext*                   gContext     = nullptr;
EditorController*                gController  = nullptr;
browser::ReplayBrowserViewModel* gBrowserVm   = nullptr;
recording::RecordingViewModel*   gRecordingVm = nullptr;
state::editor::EditorViewModel*  gEditorVm    = nullptr;
WindowsWorldPicker               gWorldPicker;
std::atomic_bool                 gUiHooked{false};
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

bool hookReplayUIRendererInit(bool enable) { return graphics::hookRendererInit(enable); }

bool isReplayUiHooked() { return gUiHooked.load(std::memory_order_acquire); }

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
        if (gUiHooked.load(std::memory_order_acquire)) return true;
        if (!gContext || !gController) {
            ports::logError("Cannot hook replay UI before editor runtime is attached");
            return false;
        }
        gController->reset();
        gContext->reset();
        graphics::overlayRenderer().setContext(gContext);
        graphics::overlayRenderer().setViewModels(gBrowserVm, gRecordingVm, gEditorVm);
        gController->setRendererAvailable(true);
        notifyThumbnailCaptureProvider(&graphics::overlayRenderer());
        graphics::setReplayUIActive(true);

        if (gEditorVm) {
            gEditorVm->setWorldPicker(&gWorldPicker);
            gEditorVm->initialize();
        }

        // Install early because the renderer-init callback is not guaranteed during enable().
        if (!hookReplayUIRendererInit(true)) {
            cleanupUiState();
            ports::logError("Unable to install the early D3D12 renderer hook; the replay timeline may be unavailable");
            return false;
        }
        if (!graphics::hookD3D12(true)) {
            (void)hookReplayUIRendererInit(false);
            cleanupUiState();
            ports::logError("Unable to install replay ImGui timeline hooks");
            return false;
        }
        if (!graphics::hookReplayMouse(true)) {
            (void)graphics::hookD3D12(false);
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
    graphics::setReplayUIActive(false);
    graphics::setReplayMouseInputActive(false);
    notifyThumbnailCaptureProvider(nullptr);
    if (gController) gController->setRendererAvailable(false);

    bool ok = true;
    if (!hookReplayUIRendererInit(false)) {
        ports::logError("Unable to remove the early D3D12 renderer hook");
        ok = false;
    }
    if (!graphics::hookD3D12(false)) {
        ports::logError("Unable to remove replay ImGui timeline hooks");
        ok = false;
    }
    if (!graphics::hookReplayMouse(false)) {
        ports::logError("Unable to remove replay mouse hook");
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
    if (auto* bridge = replay::tryActiveReplayHookBridge()) {
        bridge->updateObserverPreview();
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
