#pragma once

namespace playback::editor::graphics {

void setReplayMouseInputActive(bool active);
void setReplayUIActive(bool active);
void setReplayThirdPersonOrbitMode(bool enabled);

void beginReplayMouseFrame(float displayWidth, float displayHeight, bool blockGameMouseInput);
void setReplayGameViewport(float left, float top, float right, float bottom);
// UI drawn over the game viewport (floating transport); clicks inside stay with ImGui.
void setReplayGameViewportExclusion(float left, float top, float right, float bottom);

} // namespace playback::editor::graphics
