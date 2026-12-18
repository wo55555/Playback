#pragma once

#include "playback/game/World.h"

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace playback::platform::android::mc {

struct TerrainReconstructCallbacks {
    // Arguments are dimension, chunk X, chunk Z. An empty subchunk batch signals an incomplete column.
    std::function<bool(int32_t, int32_t, int32_t)>                                      isChunkResident;
    std::function<std::optional<game::SerializedPacketData>(int32_t, int32_t, int32_t)> serializeLevelChunk;
    std::function<std::vector<game::SerializedPacketData>(int32_t, int32_t, int32_t)>   serializeSubChunks;
};

struct DecodedColumnSummary {
    uint16_t packetId{};
    int32_t  dimensionId{};
    int32_t  chunkX{};
    int32_t  chunkZ{};
    uint32_t subChunkCount{};
    bool     cacheEnabled{};
    uint64_t payloadHash{};

    bool operator==(DecodedColumnSummary const&) const = default;
};

[[nodiscard]] std::optional<DecodedColumnSummary> extractDecodedColumnSummary(game::SerializedPacketData const& pkt);

struct DecodedTerrainPacket {
    DecodedColumnSummary                               summary;
    std::set<std::tuple<int32_t, int32_t, int32_t>>    columns;  // dimension, X, Z for all entries
    std::vector<std::tuple<int32_t, int32_t, int32_t>> sections; // successful absolute X, Y, Z
    bool                                               complete{true};
};

[[nodiscard]] std::optional<DecodedTerrainPacket> decodeTerrainPacket(uint16_t id, std::string_view payload);

// Game-thread owned. Only column keys survive the capture call.
class TerrainReconstruction {
public:
    static constexpr unsigned kMaxDeferRetries = 60;

    // Called before native dispatch. Resident data is only safe to sample on the following tick.
    [[nodiscard]] game::TerrainCaptureOutput handleTerrainCapturePacket(
        uint16_t                           packetId,
        std::string_view                   payload,
        TerrainReconstructCallbacks const& callbacks
    );
    [[nodiscard]] game::TerrainCaptureOutput
    drainReconstructed(int32_t activeDimensionId, TerrainReconstructCallbacks const& callbacks);

    void stageDimensionTransition(int32_t targetDim);
    void commitDimensionTransition(int32_t confirmedDim);
    void abortDimensionStaging();
    void clear();

    [[nodiscard]] std::size_t      pendingCount() const { return mPending.size() + mStaged.size(); }
    [[nodiscard]] std::string_view lastFailure() const { return mFailure; }

private:
    using Pending = std::map<std::tuple<int32_t, int32_t, int32_t>, unsigned>;
    Pending                mPending;
    Pending                mStaged;
    std::optional<int32_t> mTarget;
    std::string            mFailure;
};

} // namespace playback::platform::android::mc
