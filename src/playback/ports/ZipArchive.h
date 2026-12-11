#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace playback::ports {

struct ZipWriteEntry {
    std::string          name;
    std::vector<uint8_t> data;
};

// Narrow ZIP archive port keeping shared io/ReplayLibrary free of libzip/miniz headers.
class IZipArchive {
public:
    virtual ~IZipArchive() = default;

    [[nodiscard]] virtual std::optional<std::string> readEntry(
        std::filesystem::path const& archivePath,
        std::string_view             entryName,
        std::size_t                  maxBytes,
        std::string*                 error = nullptr
    ) const = 0;

    [[nodiscard]] virtual bool hasEntry(std::filesystem::path const& archivePath, std::string_view entryName) const {
        return readEntry(archivePath, entryName, 64ULL * 1024ULL * 1024ULL, nullptr).has_value();
    }

    [[nodiscard]] virtual bool replaceEntry(
        std::filesystem::path const& archivePath,
        std::string_view             entryName,
        std::string_view             content,
        std::string&                 error
    ) const = 0;

    [[nodiscard]] virtual bool writeArchive(
        std::filesystem::path const&      archivePath,
        std::vector<ZipWriteEntry> const& entries,
        std::string&                      error
    ) const = 0;
};

void setZipArchive(IZipArchive* archive) noexcept;

[[nodiscard]] bool hasZipArchive() noexcept;

// Returns the active ZIP archive backend, or a fallback stub returning "ZIP archive backend unavailable".
[[nodiscard]] IZipArchive& zipArchive() noexcept;

} // namespace playback::ports
