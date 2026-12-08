#pragma once

#include "playback/core/format/PlaybackMeta.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string_view>

struct zip;

namespace playback::core::recording {

struct ReplayResourcePackStats {
    std::size_t packs{};
    std::size_t entries{};
    uint64_t    bytes{};
};

using ReplayResourcePackWriterFn =
    std::function<ReplayResourcePackStats(struct zip* archive, std::filesystem::path const& recordDir)>;

class ReplayArchiveExporter {
public:
    [[nodiscard]] static std::optional<format::PlaybackMeta> tryReadMeta(std::filesystem::path const& file);

    [[nodiscard]] static bool exportReplay(
        std::filesystem::path const&      recordDir,
        std::filesystem::path const&      outputFile,
        std::string_view                  name,
        ReplayResourcePackWriterFn const& writeResourcePacks = {}
    );
};

} // namespace playback::core::recording
