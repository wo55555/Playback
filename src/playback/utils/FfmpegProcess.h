#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

namespace playback::utils {

// Runs the located ffmpeg executable with `arguments`, redirecting stdin from NUL and stdout/stderr to `logPath`
// (or NUL if empty). Returns the process exit code, or std::nullopt if ffmpeg could not be found, launched, or timed
// out.
[[nodiscard]] std::optional<uint32_t>
runFfmpeg(std::wstring const& arguments, std::filesystem::path const& logPath, uint32_t timeoutMs);

} // namespace playback::utils
