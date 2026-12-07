#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

namespace playback::exporting {

// The bundled tools\ffmpeg.exe, else the first one on PATH; empty when neither exists. Resolved once.
[[nodiscard]] std::filesystem::path const& ffmpegExecutable();

[[nodiscard]] std::wstring quoteWindowsArgument(std::wstring const& argument);

// Runs ffmpeg without a console window, with stdout and stderr in logPath, and kills it after timeoutMs.
// Returns the exit code, or nothing when it could not start or timed out.
[[nodiscard]] std::optional<uint32_t>
runFfmpeg(std::wstring const& arguments, std::filesystem::path const& logPath, uint32_t timeoutMs);

} // namespace playback::exporting
