#pragma once

#include "playback/core/format/PlaybackMeta.h"
#include "playback/io/ArchiveEntryWriter.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace playback::core::recording {

struct ReplayResourcePackStats {
    std::size_t packs{};
    std::size_t entries{};
    uint64_t    bytes{};
};

using ReplayResourcePackWriterFn =
    std::function<ReplayResourcePackStats(playback::io::ArchiveEntryWriter& writer, std::filesystem::path const& recordDir)>;

class ReplayArchiveExporter {
public:
    [[nodiscard]] static std::optional<format::PlaybackMeta> tryReadMeta(std::filesystem::path const& file);

    [[nodiscard]] static bool exportReplay(
        std::filesystem::path const&      recordDir,
        std::filesystem::path const&      outputFile,
        std::string_view                  name,
        ReplayResourcePackWriterFn const& writeResourcePacks = {},
        std::string*                      error              = nullptr
    );
};

} // namespace playback::core::recording
