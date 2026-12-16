#pragma once

#include "playback/ports/ZipArchive.h"

namespace playback::platform::io {

class LibzipArchive final : public ports::IZipArchive {
public:
    [[nodiscard]] ports::ZipEntryReadResult readEntryDetailed(
        std::filesystem::path const& archivePath,
        std::string_view             entryName,
        std::size_t                  maxBytes
    ) const override;

    [[nodiscard]] bool hasEntry(std::filesystem::path const& archivePath, std::string_view entryName) const override;

    [[nodiscard]] bool replaceEntry(
        std::filesystem::path const& archivePath,
        std::string_view             entryName,
        std::string_view             content,
        std::string&                 error
    ) const override;

    [[nodiscard]] bool writeArchive(
        std::filesystem::path const&             archivePath,
        std::vector<ports::ZipWriteEntry> const& entries,
        std::string&                             error
    ) const;
};

} // namespace playback::platform::io
