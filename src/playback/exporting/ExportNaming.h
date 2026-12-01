#pragma once

#include "playback/exporting/ExportTypes.h"

#include <chrono>
#include <cstddef>
#include <filesystem>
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

// name, or "name (2)", "name (3)" ... when dir already holds the output file (the folder for a PNG sequence).
[[nodiscard]] std::string
uniqueOutputName(std::filesystem::path const& dir, std::string_view name, ExportContainer container);

[[nodiscard]] std::filesystem::path utf8Path(std::string_view text);

} // namespace playback::exporting
