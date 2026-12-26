#pragma once

namespace playback::platform::android {

// Installs inline detours on BlockSource::setBlock and BlockSource::setExtraBlock to
// capture local player block edits during active replay preview.
// Safe when anchors are unresolved: logs a warning and returns false.
[[nodiscard]] bool installBlockOverrideCaptureHooks();

// Removes the BlockSource capture detours and clears original trampolines.
// Returns true once neither detour remains installed.
[[nodiscard]] bool uninstallBlockOverrideCaptureHooks();

} // namespace playback::platform::android
