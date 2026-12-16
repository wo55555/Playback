#pragma once

#include <cstdint>
#include <filesystem>
#include <span>
#include <string_view>

namespace playback::ports {

enum class ArchiveCompression : uint8_t { Store, DeflateFast };

class IArchiveEntryWriter {
public:
    virtual ~IArchiveEntryWriter() = default;

    [[nodiscard]] virtual bool writeBuffer(
        std::string_view         entryName,
        std::span<uint8_t const> data,
        ArchiveCompression       compression = ArchiveCompression::DeflateFast
    ) = 0;
    [[nodiscard]] virtual bool writeFile(
        std::string_view             entryName,
        std::filesystem::path const& file,
        ArchiveCompression           compression = ArchiveCompression::DeflateFast
    ) = 0;
};

} // namespace playback::ports
