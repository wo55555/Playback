#pragma once

#include <filesystem>

namespace playback::platform::windows {

void preloadBundledFfmpegDlls(std::filesystem::path const& modDir) noexcept;

} // namespace playback::platform::windows
