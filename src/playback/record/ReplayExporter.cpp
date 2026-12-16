#include "Recorder.h"

#include "playback/core/recording/ReplayArchiveExporter.h"
#include "playback/io/ReplayResourcePacks.h"
#include "playback/ports/IArchiveEntryWriter.h"

#include <filesystem>
#include <optional>
#include <string_view>

namespace playback::record {

bool ReplayExporter::exportReplay(
    std::filesystem::path const& recordDir,
    std::filesystem::path const& outputFile,
    std::string_view             name
) {
    return core::recording::ReplayArchiveExporter::exportReplay(
        recordDir,
        outputFile,
        name,
        [](ports::IArchiveEntryWriter& writer, std::filesystem::path const& dir) {
            auto const stats = playback::io::packs::writeReplayResourcePacks(writer, dir);
            return core::recording::ReplayResourcePackStats{stats.packs, stats.entries, stats.bytes};
        }
    );
}

std::optional<PlaybackMeta> ReplayExporter::tryReadMeta(std::filesystem::path const& file) {
    return core::recording::ReplayArchiveExporter::tryReadMeta(file);
}

} // namespace playback::record
