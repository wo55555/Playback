#pragma once

#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/io/ReplayPackArchive.h"

#include <filesystem>
#include <optional>
#include <vector>

class IResourcePackRepository;
class ResourcePackStackPacket;
class ResourcePacksInfoPacket;

namespace playback::io::packs {

using core::io::packs::completeServerPacks;
using core::io::packs::EmbedJobResult;
using core::io::packs::embedServerPacks;
using core::io::packs::PackEmbedWorker;
using core::io::packs::PackExportStats;
using core::io::packs::ServerPackSnapshot;
using core::io::packs::ServerPackSource;
using core::io::packs::writeReplayResourcePacks;

// Client thread: resolves the packs announced by the latest recorded ResourcePacksInfo to the loaded packs.
[[nodiscard]] ServerPackSnapshot
collectServerPacks(std::vector<core::format::SerializedPacket> const& configurationPackets);

[[nodiscard]] bool areReplayPacksReady(
    IResourcePackRepository&       repository,
    ResourcePacksInfoPacket const& info,
    ResourcePackStackPacket const* stack = nullptr
) noexcept;

// Client thread, after addCachedResourcePacks: mounts the embedded packs, plus local cache copies of announced packs
// the replay lacks, as the only cache pack source. Returns nullopt when using the local repository alone.
[[nodiscard]] std::optional<std::filesystem::path> mountReplayPacks(
    IResourcePackRepository&       repository,
    ResourcePacksInfoPacket const& info,
    std::filesystem::path const&   replayFile
);

// Keeps the extraction in the cache for the next load of the same replay, or deletes it.
void removeMountedPacks(std::filesystem::path const& mountDir);

} // namespace playback::io::packs
