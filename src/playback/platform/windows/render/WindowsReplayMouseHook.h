#pragma once

class ClientInstance;

namespace playback::editor::graphics {

// A failed disable may leave a forwarding WndProc in the subclass chain. Retry before unloading.
[[nodiscard]] bool hookReplayMouse(bool enable);

// `window` is the game HWND; the ImGui cursor shape is applied on its thread.
void endReplayMouseFrame(void* window);

// Runs on the client update thread after ClientInstance::$update.
void updateReplayMouseOwnership(ClientInstance& client);

// Marks whether a native game menu is open so replay input yields cleanly.
void setReplayNativeMenuOpen(bool open);

} // namespace playback::editor::graphics
