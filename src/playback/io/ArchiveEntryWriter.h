#pragma once

#include <cstdint>
#include <filesystem>
#include <span>
#include <string_view>

#include <string>
struct zip;
struct zip_source;
namespace playback::io {

enum class ArchiveCompression : uint8_t { Store, DeflateFast };

class ArchiveEntryWriter {
public:
    // The caller owns the archive and commits it only if good() is true.
    explicit ArchiveEntryWriter(zip* archive) : mZip(archive) {}
    [[nodiscard]] bool               good() const noexcept { return mGood; }
    [[nodiscard]] std::string const& error() const noexcept { return mError; }

    [[nodiscard]] bool writeBuffer(
        std::string_view         entryName,
        std::span<uint8_t const> data,
        ArchiveCompression       compression = ArchiveCompression::DeflateFast
    );
    [[nodiscard]] bool writeFile(
        std::string_view             entryName,
        std::filesystem::path const& file,
        ArchiveCompression           compression = ArchiveCompression::DeflateFast
    );

private:
    bool        fail(std::string const& name);
    bool        add(std::string const& name, zip_source* source, ArchiveCompression compression);
    zip*        mZip;
    bool        mGood{true};
    std::string mError;
};

} // namespace playback::io
