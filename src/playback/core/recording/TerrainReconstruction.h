#pragma once

#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/recording/CaptureValues.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace playback::core::recording {

enum class TerrainCaptureDisposition : std::uint8_t {
    NotHandled,
    DeferredForReconstruction,
    ReconstructedImmediate,
    Failed
};
struct TerrainCaptureOutput {
    TerrainCaptureDisposition             disposition{TerrainCaptureDisposition::NotHandled};
    std::vector<format::SerializedPacket> packets;
    std::vector<std::string>              persistentChunks;
};

struct TerrainReconstructCallbacks {
    // Arguments are dimension, chunk X, chunk Z.
    std::function<ColumnState(int32_t, int32_t, int32_t)>                     readColumnState;
    std::function<std::optional<SerializedColumn>(int32_t, int32_t, int32_t)> serializeColumn;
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

[[nodiscard]] std::optional<DecodedColumnSummary> extractDecodedColumnSummary(format::SerializedPacket const& pkt);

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
    [[nodiscard]] TerrainCaptureOutput handleTerrainCapturePacket(uint16_t packetId, std::string_view payload);
    [[nodiscard]] TerrainCaptureOutput drainReconstructed(
        int32_t                             activeDimensionId,
        TerrainReconstructCallbacks const&  callbacks,
        bool                                finish                  = false,
        std::chrono::steady_clock::duration timeBudget              = std::chrono::milliseconds(2),
        std::size_t                         maxReconstructedPerTick = 8,
        std::size_t                         maxInspectedPerTick     = 64
    );

    void stageDimensionTransition(int32_t targetDim);
    void commitDimensionTransition(int32_t confirmedDim);
    void abortDimensionStaging();
    void clear();

    [[nodiscard]] std::size_t      pendingCount() const { return mPending.size() + mStaged.size(); }
    [[nodiscard]] std::string_view lastFailure() const { return mFailure; }

private:
    using Key     = std::tuple<int32_t, int32_t, int32_t>;
    using Pending = std::map<Key, unsigned>;
    Pending                mPending;
    Pending                mStaged;
    std::optional<Key>     mDrainCursor;
    std::optional<int32_t> mTarget;
    std::string            mFailure;
};

} // namespace playback::core::recording
