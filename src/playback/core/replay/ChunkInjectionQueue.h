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
#include <utility>
#include <vector>

namespace playback::core::replay {

enum class ChunkDrainStatus : uint8_t {
    Idle, Completed, CompletedYieldOneTick, StreamingContinue, HoldsReplay, Failed
};

enum class SubChunkApplyResult : uint8_t {
    Applied, Busy, Failed
};

enum class TerrainSectionState : std::uint8_t {
    Normal, NeedsRequest, Received, Processing, WaitingCache, Processed, Finished, Other
};
enum class TerrainSerializeAction : std::uint8_t { SkipPlaceholder, Serialize, Busy };
enum class TerrainInjectionAction : std::uint8_t { Ignore, Invalid, Apply, ResetAir, ResetAirAndApply };
enum class TerrainSectionResult : std::uint8_t { Other, Success, AllAir };

struct TerrainSectionPosition {
    std::int64_t x{}, y{}, z{};
};

[[nodiscard]] constexpr TerrainSectionPosition terrainSectionPosition(
    std::int32_t x,
    std::int32_t y,
    std::int32_t z,
    std::int8_t  dx,
    std::int8_t  dy,
    std::int8_t  dz
) noexcept {
    return {std::int64_t{x} + dx, std::int64_t{y} + dy, std::int64_t{z} + dz};
}

[[nodiscard]] constexpr bool terrainColumnReady(bool loaded, bool empty, bool allowPlaceholder) noexcept {
    return loaded && (!empty || allowPlaceholder);
}

[[nodiscard]] constexpr bool terrainInjectionColumnReady(bool loaded, bool empty, bool allowPlaceholder) noexcept {
    return terrainColumnReady(loaded, empty, allowPlaceholder);
}

[[nodiscard]] constexpr bool terrainSerializationColumnReady(bool loaded, bool empty) noexcept {
    return terrainColumnReady(loaded, empty, false);
}

[[nodiscard]] constexpr bool terrainSectionReadable(TerrainSectionState s) noexcept {
    using State = TerrainSectionState;
    return s == State::Normal || s == State::NeedsRequest || s == State::Finished;
}

[[nodiscard]] constexpr bool terrainSectionOpenReady(TerrainSectionState s) noexcept {
    return s == TerrainSectionState::Normal || s == TerrainSectionState::Finished;
}

[[nodiscard]] constexpr TerrainSerializeAction planTerrainSerialization(bool placeholder, TerrainSectionState s) noexcept {
    using State = TerrainSectionState;
    if (placeholder) return TerrainSerializeAction::SkipPlaceholder;
    if (s == State::Normal || s == State::Processed || s == State::Finished) return TerrainSerializeAction::Serialize;
    return TerrainSerializeAction::Busy;
}

[[nodiscard]] constexpr bool terrainInjectionBusy(TerrainSectionState s) noexcept {
    using State = TerrainSectionState;
    return s == State::Received || s == State::Processing || s == State::WaitingCache || s == State::Processed;
}

[[nodiscard]] constexpr TerrainInjectionAction
planTerrainInjection(TerrainSectionPosition p, TerrainSectionResult r, bool empty) noexcept {
    using Action = TerrainInjectionAction;
    if (r == TerrainSectionResult::Other) return Action::Ignore;
    if (!std::in_range<std::int32_t>(p.x) || !std::in_range<std::int32_t>(p.z) || !std::in_range<std::int8_t>(p.y)) {
        return Action::Invalid;
    }
    if (r == TerrainSectionResult::Success) return empty ? Action::Invalid : Action::Apply;
    return empty ? Action::ResetAir : Action::ResetAirAndApply;
}

[[nodiscard]] constexpr bool terrainEncodeAllAir(bool optionalBlobId, bool uniformAir) noexcept {
    return !optionalBlobId && uniformAir;
}

struct ChunkPacket {
    uint16_t                packetId{};
    std::string             payload;
    std::optional<uint32_t> serializationMode{};
};

struct ChunkDispatchHooks {
    // Ready means injection-ready (Loaded and non-empty, or Loaded placeholder during isolated replay).
    // Payload views are valid only during the call.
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
    using ColumnResidencyCheck = std::function<bool(int32_t, int32_t, int32_t)>;

    bool enqueue(
        int32_t                     dimensionId,
        std::vector<ChunkPacket>    packets,
        bool                        isSnapshot,
        ColumnResidencyCheck const& isColumnResident = {}
    );
    [[nodiscard]] bool canReload(int32_t dim, int32_t x, int32_t z, int8_t y, bool allowUnreceipted = false) const;
    bool reloadMissing(
        int32_t dim, int32_t x, int32_t z, int8_t y, bool columnMissing, bool allowUnreceipted = false
    );
    void invalidateColumn(int32_t dimensionId, int32_t chunkX, int32_t chunkZ);
    void invalidateDimension(int32_t dimensionId) noexcept;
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
    // Game-thread only: reads non-atomic mDirtyColumns.size().
    [[nodiscard]] std::size_t dirtyColumnCount() const noexcept { return mDirtyColumns.size(); }
    bool flushLanding(int32_t dimensionId, ChunkDispatchHooks const& hooks);
    void cancel() noexcept;
    void cancelPendingForSnapshot() noexcept;
    void resetWorldState() noexcept;
    void setSeekBulkCatchUp(bool active) noexcept { mBulk = active; }

private:
    using Column = std::tuple<int32_t, int32_t, int32_t>; // dimension, x, z
    using Columns = std::map<Column, std::set<int8_t>>;
    struct Packet {
        ChunkPacket data;
        Columns     columns;
        bool        streaming{};
    };
    struct CachedColumn {
        ChunkPacket                   base;
        std::map<int8_t, ChunkPacket> sections;
    };
    struct ColumnSignature {
        uint64_t h1{};
        uint64_t h2{};
        uint64_t totalBytes{};
        uint64_t packetCount{};
        bool operator==(ColumnSignature const&) const = default;
    };
    using Index = std::map<Column, CachedColumn>;
    static bool parse(int32_t dimensionId, Packet& packet, Index& index);
    static ColumnSignature computeColumnSignature(Column const& column, CachedColumn const& cached) noexcept;
    void invalidateStreamingReceipts(Column const& column, std::set<int8_t> const& sections);
    void promoteAppliedColumns();
    Index                             mIndex;
    std::set<Column>                  mReloadingBases;
    std::deque<Packet>                mPackets;
    Columns                           mPending;
    Columns                           mReceipts;
    std::set<Column>                  mLanding;
    std::map<Column, int64_t>         mWaitingSince;
    std::map<Column, int64_t>         mSubChunkBusySince;
    std::map<Column, ColumnSignature> mAppliedSignatures;
    std::map<Column, ColumnSignature> mPendingSignatures;
    std::set<Column>                  mDirtyColumns;
    std::optional<int32_t>            mActiveDimension;
    uint64_t                          mGeneration{};
    bool                              mSnapshotPending{};
    bool                              mBulk{};
};

} // namespace playback::core::replay
