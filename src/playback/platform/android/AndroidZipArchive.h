#pragma once

#include "playback/ports/ZipArchive.h"

namespace playback::platform::android {

class AndroidZipArchive final : public ports::IZipArchive {
public:
    AndroidZipArchive()           = default;
    ~AndroidZipArchive() override = default;

    [[nodiscard]] std::optional<std::string> readEntry(
        std::filesystem::path const& archivePath,
        std::string_view             entryName,
        std::size_t                  maxBytes,
        std::string*                 error = nullptr
    ) const override;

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
    ) const override;
};

} // namespace playback::platform::android
