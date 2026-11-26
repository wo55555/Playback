#pragma once

#include "playback/state/EditorAction.h"

namespace playback::state {
class EditorContext;
class EditorController;
} // namespace playback::state

namespace playback::editor {

void bindEditorApp(state::EditorContext* context, state::EditorController* controller);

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

} // namespace playback::editor
