#pragma once

#include "playback/exporting/ExportTypes.h"

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace playback::exporting {

constexpr std::size_t MaxExportFileNameBytes = 120;

// "<world> <YYYY-MM-DD> <scene>", empty parts skipped, sanitized. sceneLabel is already localized ("场景 1").
[[nodiscard]] std::string
buildDefaultExportName(std::string_view worldName, std::chrono::year_month_day date, std::string_view sceneLabel);

// UTF-8 in and out. Drops <>:"/\|?* and control characters, trims spaces and trailing dots, caps the length at
// MaxExportFileNameBytes on a code point boundary and prefixes reserved device names (CON, COM1 ...) with "_".
// Never returns an empty name.
[[nodiscard]] std::string sanitizeFileName(std::string_view name);

// name, or "name (2)", "name (3)" ... when dir already holds any output of that name: the output file (the folder
// for a PNG sequence), its kept audio sidecar "<name>.audio.wav" or its external audio mix "<name>.wav".
[[nodiscard]] std::string
uniqueOutputName(std::filesystem::path const& dir, std::string_view name, ExportContainer container);

[[nodiscard]] std::filesystem::path utf8Path(std::string_view text);

// Exclusively creates an empty sibling of targetPath. The caller owns the returned file until removed or renamed.
[[nodiscard]] std::optional<std::filesystem::path> reserveUniqueScratchPath(
    std::filesystem::path const& targetPath,
    std::string_view             suffixTag,
    std::string_view             extension,
    std::string*                 error = nullptr
);

// The file the export records game audio into. Formats without an audio stream keep it as "<name>.audio.wav"; for
// the others it is muxed and deleted, so it gets a name of its own that never matches a kept sidecar.
[[nodiscard]] std::string audioCaptureFileName(ExportSettings const& settings);

} // namespace playback::exporting
