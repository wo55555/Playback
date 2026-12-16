#include "playback/core/recording/TerrainPacketFilter.h"

#include "playback/core/protocol/PacketIds.h"

#include <utility>
#include <vector>

namespace playback::core::recording {

TerrainFilterResult filterTerrainPacket(uint16_t packetId, std::string_view payload, ports::IPacketCodec const& codec) {
    TerrainFilterResult result;

    if (packetId == core::protocol::PacketIds::FullChunkData) {
        auto header = codec.parseLevelChunkHeader(payload);
        if (!header.has_value()) {
            result.status = TerrainFilterStatus::DegradedInvalid;
            return result;
        }
        result.decoded = true;
        if (header->cacheEnabled) {
            result.status = TerrainFilterStatus::DegradedBlobDependent;
            return result;
        }
        result.status     = TerrainFilterStatus::Accepted;
        result.levelChunk = *header;
        result.dimension  = header->dimension;
        return result;
    }

    if (packetId == core::protocol::PacketIds::SubChunkPacket) {
        ports::DecodedSubChunkPacket decoded;
        result.decoded = codec.parseSubChunkPacket(payload, decoded);
        if (!result.decoded || decoded.entries.empty()) {
            result.status = TerrainFilterStatus::DegradedInvalid;
            return result;
        }
        if (decoded.cacheEnabled) {
            result.status = TerrainFilterStatus::DegradedBlobDependent;
            return result;
        }

        std::vector<ports::SubChunkEntryData> successfulEntries;
        successfulEntries.reserve(decoded.entries.size());
        std::vector<ports::SubChunkCoord> subChunkCoords;
        subChunkCoords.reserve(decoded.entries.size());

        for (auto const& entry : decoded.entries) {
            if (!isSuccessfulSubChunkResult(entry.result)) {
                continue;
            }
            if (entry.blobId.has_value() && entry.result != ports::kSubChunkResultSuccessAllAir
                && (!entry.serializedSubChunk.has_value() || entry.serializedSubChunk->empty())) {
                result.status = TerrainFilterStatus::DegradedBlobDependent;
                return result;
            }
            subChunkCoords.push_back(entry.coord);
            successfulEntries.push_back(entry);
        }

        if (successfulEntries.empty()) {
            result.status = TerrainFilterStatus::DegradedInvalid;
            return result;
        }

        if (successfulEntries.size() == decoded.entries.size()) {
            result.status         = TerrainFilterStatus::Accepted;
            result.dimension      = decoded.dimension;
            result.subChunkCoords = std::move(subChunkCoords);
            return result;
        }

        std::string encoded = codec.encodeSubChunkPacket(
            decoded.dimension,
            decoded.centerX,
            decoded.centerY,
            decoded.centerZ,
            successfulEntries
        );
        if (encoded.empty()) {
            result.status = TerrainFilterStatus::DegradedInvalid;
            return result;
        }

        result.status           = TerrainFilterStatus::Filtered;
        result.filteredPayload  = std::move(encoded);
        result.dimension        = decoded.dimension;
        result.subChunkCoords   = std::move(subChunkCoords);
        result.droppedSubChunks = decoded.entries.size() - successfulEntries.size();
        return result;
    }

    return result;
}

} // namespace playback::core::recording
