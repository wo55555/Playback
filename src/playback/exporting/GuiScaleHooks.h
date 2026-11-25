#pragma once

namespace playback::exporting {

// On 26.51+, MinecraftGame::setUISizeAndScale and GuiData::calculateGuiScale's forcedGuiScale
// parameter were removed. This hook restores the per-request override where calculateGuiScale runs.
// On 26.10..26.40 where setUISizeAndScale still exists, these functions are inert no-ops.
[[nodiscard]] bool hookGuiScale(bool enable);

void forceGuiScale(float scale);
void clearForcedGuiScale();

} // namespace playback::exporting
