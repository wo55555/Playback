#pragma once

#include "playback/core/replay/ReplaySeekDeferralState.h" // Shared ChunkColumnKey (x, z).

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace playback::core::replay {

enum class ChunkDrainStatus : uint8_t {
    Idle, Completed, CompletedYieldOneTick, StreamingContinue, HoldsReplay, Failed
};

enum class SubChunkApplyResult : uint8_t {
    Applied, Busy, Failed
};

struct ChunkPacket {
    uint16_t                packetId{};
    std::string             payload;
    std::optional<uint32_t> serializationMode{};
};

struct ChunkDispatchHooks {
    // Ready means Loaded and non-empty. Payload views are valid only during the call.
    std::function<bool(int32_t, int32_t, int32_t)>                isColumnReady;
    std::function<bool(uint16_t, std::string_view)>               dispatchPacket;
    std::function<SubChunkApplyResult(std::string_view)>          applySubChunk;
    std::function<bool(int32_t, int32_t, int32_t, int8_t)>        notifySubChunkLoaded;
    std::function<bool(int32_t, int32_t, int32_t)>                markChunkDirty;
};

struct SubChunkPayload {
    int32_t              dimensionId{};
    int32_t              chunkX{};
    int32_t              chunkZ{};
    int8_t               subChunkY{};
    std::vector<uint8_t> serializedBytes;
    std::vector<uint8_t> heightMapBytes;
};

enum class SubChunkWireLayout { Legacy, Cereal };
[[nodiscard]] bool validateSubChunkPayload(SubChunkPayload const& payload, std::string* error = nullptr);
[[nodiscard]] std::string
buildSubChunkWirePacket(SubChunkPayload const& payload, SubChunkWireLayout layout = SubChunkWireLayout::Cereal);

// Game-thread owned. Hooks may cancel or replace a snapshot synchronously.
class ChunkInjectionQueue {
public:
    bool enqueue(int32_t dimensionId, std::vector<ChunkPacket> packets, bool isSnapshot);
    [[nodiscard]] bool canReload(int32_t dim, int32_t x, int32_t z, int8_t y) const;
    bool reloadMissing(int32_t dim, int32_t x, int32_t z, int8_t y, bool columnMissing);
    bool invalidateReceipt(int32_t dim, int32_t x, int32_t z, int8_t y);
    ChunkDrainStatus drain(
        std::optional<int64_t>    deadlineSteadyNs,
        bool                      isExportSeek,
        int64_t                   nowSteadyNs,
        ChunkDispatchHooks const& hooks
    );
    [[nodiscard]] bool holdsReplay() const noexcept { return mSnapshotPending; }
    [[nodiscard]] bool isSettled() const noexcept { return mPackets.empty() && mPending.empty() && mLanding.empty(); }
    [[nodiscard]] std::size_t pendingPacketCount() const noexcept { return mPackets.size(); }
    [[nodiscard]] std::size_t pendingColumnCount() const noexcept { return mPending.size(); }
    bool flushLanding(int32_t dimensionId, ChunkDispatchHooks const& hooks);
    void cancel() noexcept;
    void resetWorldState() noexcept;
    void setSeekBulkCatchUp(bool active) noexcept { mBulk = active; }

private:
    using Column = std::tuple<int32_t, int32_t, int32_t>; // dimension, x, z
    using Columns = std::map<Column, std::set<int8_t>>;
    struct Packet {
        ChunkPacket data;
        Columns     columns;
    };
    struct CachedColumn {
        ChunkPacket                   base;
        std::map<int8_t, ChunkPacket> sections;
    };
    using Index = std::map<Column, CachedColumn>;
    static bool parse(int32_t dimensionId, Packet& packet, Index& index);
    Index                     mIndex;
    std::set<Column>          mReloadingBases;
    std::deque<Packet>        mPackets;
    Columns                   mPending;
    Columns                   mReceipts;
    std::set<Column>          mLanding;
    std::map<Column, int64_t> mWaitingSince;
    std::map<Column, int64_t> mSubChunkBusySince;
    uint64_t                  mGeneration{};
    bool                      mSnapshotPending{};
    bool                      mBulk{};
};

} // namespace playback::core::replay
