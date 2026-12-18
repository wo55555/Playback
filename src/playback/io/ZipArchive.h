#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace playback::io {

enum class ZipEntryReadStatus { Ok, NotFound, TooLarge, Error };

struct ZipEntryReadResult {
    ZipEntryReadStatus status = ZipEntryReadStatus::Error;
    std::string        data;
    std::string        error;
};

struct ZipWriteEntry {
    std::string          name;
    std::vector<uint8_t> data;
};

[[nodiscard]] ZipEntryReadResult
readEntryDetailed(std::filesystem::path const& archivePath, std::string_view entryName, std::size_t maxBytes);

[[nodiscard]] inline std::optional<std::string> readEntry(
    std::filesystem::path const& archivePath,
    std::string_view             entryName,
    std::size_t                  maxBytes,
    std::string*                 error = nullptr
) {
    auto result = readEntryDetailed(archivePath, entryName, maxBytes);
    if (error) {
        *error = std::move(result.error);
    }
    if (result.status != ZipEntryReadStatus::Ok) {
        return std::nullopt;
    }
    return std::move(result.data);
}

[[nodiscard]] bool hasEntry(std::filesystem::path const& archivePath, std::string_view entryName);

[[nodiscard]] bool replaceEntry(
    std::filesystem::path const& archivePath,
    std::string_view             entryName,
    std::string_view             content,
    std::string&                 error
);
[[nodiscard]] bool
writeArchive(std::filesystem::path const& archivePath, std::vector<ZipWriteEntry> const& entries, std::string& error);

} // namespace playback::io
