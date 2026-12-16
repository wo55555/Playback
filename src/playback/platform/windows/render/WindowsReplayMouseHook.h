#pragma once

class ClientInstance;

namespace playback::editor::graphics {

[[nodiscard]] bool hookReplayMouse(bool enable);

// `window` is the game HWND; the ImGui cursor shape is applied on its thread.
void endReplayMouseFrame(void* window);

// Runs on the client update thread after ClientInstance::$update.
void updateReplayMouseOwnership(ClientInstance& client);

} // namespace playback::editor::graphics
