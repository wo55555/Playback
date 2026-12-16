#pragma once

namespace playback::screen {

[[nodiscard]] bool hookMainMenu(bool enable);
[[nodiscard]] bool isMainMenuHooksReady() noexcept;

} // namespace playback::screen
