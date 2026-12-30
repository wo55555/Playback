#pragma once

#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/protocol/WorldConfiguration.h"
#include <optional>
#include <string>
#include <string_view>

namespace playback::core::protocol {

// Payload views borrow the input buffer. Integer fields are in host order.
struct LevelChunkPacket {
    int32_t                 chunkX{}, chunkZ{}, dimensionId{};
    uint32_t                subChunkCount{UINT32_MAX};
    std::optional<uint16_t> limit;
    bool                    cacheEnabled{};
    std::vector<uint64_t>   blobHashes;
    std::string_view        payload;
    std::optional<bool>     clientBiomeUpdate;
};

struct SubChunkHeightMap {
    uint8_t     type{};
    std::string bytes; // 16 by 16, row-major
};
struct SubChunkEntry {
    int8_t                          dx{}, dy{}, dz{};
    uint8_t                         result{1};
    std::optional<std::string_view> payload;
    SubChunkHeightMap               heightMap, renderHeightMap;
    std::optional<uint64_t>         blobId;
};
struct SubChunkPacket {
    int32_t                    dimensionId{}, originX{}, originY{}, originZ{};
    bool                       cacheEnabled{}, legacy{};
    std::vector<SubChunkEntry> entries;
};
[[nodiscard]] std::optional<LevelChunkPacket> parseLevelChunkPacket(std::string_view);
[[nodiscard]] std::optional<SubChunkPacket>   parseSubChunkPacket(std::string_view);
[[nodiscard]] format::SerializedPacket        encodeLevelChunkPacket(
           int32_t                 x,
           int32_t                 z,
           int32_t                 dimensionId,
           std::string_view        payload,
           std::optional<uint16_t> limit = {}
       );
[[nodiscard]] format::SerializedPacket                   encodeSubChunkPacket(SubChunkPacket const&);
[[nodiscard]] std::optional<std::pair<int32_t, int32_t>> parseBlockUpdateColumn(uint16_t id, std::string_view);
[[nodiscard]] std::optional<uint64_t>                    readVarUInt(std::string_view&);
[[nodiscard]] std::optional<float>                       readFloat(std::string_view&);
[[nodiscard]] bool validateStartGamePacket(std::string_view payload, std::string* outError = nullptr);
[[nodiscard]] bool validateItemRegistryPacket(std::string_view payload, std::string* outError = nullptr);
[[nodiscard]] bool parseDimensionDataPacket(
    std::string_view               payload,
    std::vector<DimensionProfile>& outProfiles,
    std::string*                   outError = nullptr
);

[[nodiscard]] uint8_t                  quantizeAngleByte(float degrees) noexcept;
[[nodiscard]] bool                     isValidMoveSample(format::EntityMoveSample const& sample) noexcept;
[[nodiscard]] format::SerializedPacket encodeRemoveActorPacket(int64_t actorUniqueId);
[[nodiscard]] format::SerializedPacket
encodeMoveActorAbsolutePacket(format::EntityMoveSample const& sample, uint64_t runtimeId);

// A matching or unrecognized layout returns nullopt so callers can forward the original payload.
[[nodiscard]] std::optional<std::string>
adaptLevelChunkClientBiomeUpdate(std::string_view payload, bool targetIncludesClientBiomeUpdate);

// Returns deduplicated player inventory slots (cid=0, 0..35) cleared (amount==0) by an ItemStackResponse (148).
// Fails closed (empty) on malformed, truncated, trailing-byte, or unsupported protocol payloads.
[[nodiscard]] std::vector<uint8_t>
parseItemStackResponseClears(std::string_view payload, int protocolVersion);

// Encodes a minimal empty InventorySlot (50) packet for (containerId, slot) matching the protocol's descriptor width.
[[nodiscard]] format::SerializedPacket
encodeEmptyInventorySlotPacket(uint32_t containerId, uint32_t slot, int protocolVersion);

} // namespace playback::core::protocol
