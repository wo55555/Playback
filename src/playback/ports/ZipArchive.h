#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace playback::ports {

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

// Narrow ZIP archive port keeping shared io/ReplayLibrary free of libzip/miniz headers.
class IZipArchive {
public:
    virtual ~IZipArchive() = default;

    [[nodiscard]] virtual ZipEntryReadResult readEntryDetailed(
        std::filesystem::path const& archivePath,
        std::string_view             entryName,
        std::size_t                  maxBytes
    ) const = 0;

    [[nodiscard]] std::optional<std::string> readEntry(
        std::filesystem::path const& archivePath,
        std::string_view             entryName,
        std::size_t                  maxBytes,
        std::string*                 error = nullptr
    ) const {
        auto result = readEntryDetailed(archivePath, entryName, maxBytes);
        if (error) {
            *error = std::move(result.error);
        }
        if (result.status != ZipEntryReadStatus::Ok) {
            return std::nullopt;
        }
        return std::move(result.data);
    }

    [[nodiscard]] virtual bool hasEntry(std::filesystem::path const& archivePath, std::string_view entryName) const = 0;

    [[nodiscard]] virtual bool replaceEntry(
        std::filesystem::path const& archivePath,
        std::string_view             entryName,
        std::string_view             content,
        std::string&                 error
    ) const = 0;
};

void setZipArchive(IZipArchive* archive) noexcept;

[[nodiscard]] bool hasZipArchive() noexcept;

[[nodiscard]] IZipArchive* tryZipArchive() noexcept;

// Returns the active ZIP archive backend, or a fallback stub returning "ZIP archive backend unavailable".
[[nodiscard]] IZipArchive& zipArchive() noexcept;

} // namespace playback::ports
