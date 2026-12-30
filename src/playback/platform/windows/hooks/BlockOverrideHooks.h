#pragma once

namespace playback::platform::windows::hooks {

[[nodiscard]] bool hookBlockOverrideCapture(bool install) noexcept;
[[nodiscard]] bool isBlockOverrideCaptureInstalled() noexcept;

} // namespace playback::platform::windows::hooks
