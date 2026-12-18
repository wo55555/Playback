#pragma once

#include "playback/state/EditorAction.h"

#include <cstdint>
#include <functional>

namespace playback::ports {
class IWorldPicker;
} // namespace playback::ports

namespace playback::visuals {
class ReplayThumbnailCaptureProvider;
} // namespace playback::visuals

namespace playback::state {
class EditorContext;
class EditorController;
namespace browser {
class ReplayBrowserViewModel;
} // namespace browser
namespace editor {
class EditorViewModel;
} // namespace editor
namespace recording {
class RecordingViewModel;
enum class RecordDialogKind : std::uint8_t;
} // namespace recording
} // namespace playback::state

namespace playback::editor {

struct OverlayLifecycleCallbacks {
    std::function<bool(bool)> hookRendererInit;
    std::function<bool(bool)> hookOverlay;
    std::function<bool(bool)> hookInput;
    std::function<void()>     onTickObserverPreview;
};

// The platform owns the picker and must keep it alive until the UI is unhooked.
void setPlatformOverlayBindings(ports::IWorldPicker* picker, OverlayLifecycleCallbacks callbacks);

using ThumbnailCaptureProviderSink = std::function<void(visuals::ReplayThumbnailCaptureProvider*)>;

void setThumbnailCaptureProviderSink(ThumbnailCaptureProviderSink sink);

void bindEditorApp(
    state::EditorContext*                   context,
    state::EditorController*                controller,
    state::browser::ReplayBrowserViewModel* browserVm   = nullptr,
    state::recording::RecordingViewModel*   recordingVm = nullptr,
    state::editor::EditorViewModel*         editorVm    = nullptr
);

[[nodiscard]] bool hookReplayUIRendererInit(bool enable);

[[nodiscard]] bool hookReplayUI(bool enable);

// Whether the ImGui UI layer is hooked and able to draw record dialogs outside replay mode.
[[nodiscard]] bool isReplayUiHooked();

[[nodiscard]] bool isReplayBrowserVisible();

void tickReplayExportBeforeClientUpdate();
// Export waits resolve on the graphics path, so it also has to advance there instead of once per client tick.
void tickReplayExportDuringGraphics();
void tickReplayUI(bool hudVisible);

void submitEditorAction(state::EditorAction action);

void openRecordingDialog(state::recording::RecordDialogKind kind);
void tickRecordingDialogs();

} // namespace playback::editor
