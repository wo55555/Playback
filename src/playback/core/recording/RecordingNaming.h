#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace playback::core::recording {

// Formats the current local time as an ISO-like filename-safe timestamp (e.g. "2026-12-08T14-00-00").
[[nodiscard]] std::string formatTimestampName();

// Sanitizes a replay file stem by replacing invalid filename characters with '_',
// trimming trailing spaces/dots, and falling back to "replay" if empty.
[[nodiscard]] std::string sanitizeReplayFileName(std::string_view input);

// Resolves a non-colliding ".playback" path in replayDir from baseName,
// trying "<sanitized>.playback" then "<sanitized> (1).playback".." (9999).playback", else a UUID fallback.
[[nodiscard]] std::filesystem::path
resolveUniqueReplayPath(std::filesystem::path const& replayDir, std::string_view baseName);

} // namespace playback::core::recording
