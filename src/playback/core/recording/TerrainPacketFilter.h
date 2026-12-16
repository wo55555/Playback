#pragma once

#include "playback/ports/PacketCodec.h"
#include "playback/ports/PacketModels.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace playback::core::recording {

[[nodiscard]] constexpr bool isSuccessfulSubChunkResult(uint8_t result) noexcept {
    return result == ports::kSubChunkResultSuccess || result == ports::kSubChunkResultSuccessAllAir;
}

enum class TerrainFilterStatus : uint8_t {
    NotTerrain,
    Accepted,
    Filtered,
    DegradedBlobDependent,
    DegradedInvalid,
};

struct TerrainFilterResult {
    TerrainFilterStatus                    status{TerrainFilterStatus::NotTerrain};
    std::string                            filteredPayload;
    std::optional<ports::LevelChunkHeader> levelChunk;
    std::optional<int32_t>                 dimension;
    std::vector<ports::SubChunkCoord>      subChunkCoords;
    std::size_t                            droppedSubChunks{0};
    bool                                   decoded{false};
};

struct TerrainFilterStats {
    uint64_t filteredSubChunkPackets{0};
    uint64_t droppedSubChunkEntries{0};
    uint64_t degradedBlobTerrainPackets{0};
    uint64_t degradedInvalidTerrainPackets{0};
    uint64_t degradedUnparsedTerrainPackets{0};
    uint64_t deferredTerrainReconstructions{0};
    uint64_t reconstructedTerrainPackets{0};
};

[[nodiscard]] TerrainFilterResult
filterTerrainPacket(uint16_t packetId, std::string_view payload, ports::IPacketCodec const& codec);

} // namespace playback::core::recording
