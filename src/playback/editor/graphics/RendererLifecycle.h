#pragma once

namespace playback::editor::graphics {

[[nodiscard]] bool isTimelineRenderingEnabled();
[[nodiscard]] bool isD3D12RendererActive();

[[nodiscard]] bool hookD3D12(bool enable);
[[nodiscard]] bool hookRendererInit(bool enable);

bool waitForActiveDetours();

} // namespace playback::editor::graphics
