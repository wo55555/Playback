#pragma once

#include <cstdint>

namespace playback::visuals {

// The replay observer is a spectator, so every container screen controller judges itself invalid on its first tick
// and leaves. While enabled, the controllers' validity check is forced to pass so the previewed screen stays up for
// the recorded interval, including while the replay is paused or stepped. Installs the hook on first use.
// Disabling only stops overrides; the Windows hook stays installed across previews and seeks.
[[nodiscard]] bool setReplayContainerKeepOpen(bool enable);

// Windows unload: disable overrides and remove the hook, retaining the installed state for retry on failure.
[[nodiscard]] bool tryUnhookReplayContainerKeepOpen();

namespace containerKeepOpen {
// Both queries require a successful live installation, even when overrides are currently disabled.
[[nodiscard]] bool isInstalled() noexcept;
[[nodiscard]] bool isAvailable() noexcept;
[[nodiscard]] bool prepareForPreview() noexcept;
} // namespace containerKeepOpen

// Removes the hook; called when the mod unloads.
void releaseReplayContainerKeepOpen();

// Number of validity checks overridden since the hook was installed.
[[nodiscard]] uint64_t replayContainerKeepOpenOverrides();

} // namespace playback::visuals
