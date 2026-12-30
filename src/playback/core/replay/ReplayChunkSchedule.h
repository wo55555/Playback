#pragma once

#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/format/PlaybackMeta.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace playback::core::replay {

/// Result of mapping a global replay tick to a chunk index and chunk-local tick.
struct ChunkLocation {
    std::size_t chunkIndex{0};
    int         localTick{0};
    bool        valid{false};
};

/// Strategy selected by ReplayChunkSchedule::planSeek for reaching a target tick.
enum class SeekStrategy : uint8_t { NoOp, InPlaceForward, ReloadChunkSnapshot };

/// Execution plan describing how to seek from the current replay position to a target tick.
struct SeekPlan {
    SeekStrategy strategy{SeekStrategy::NoOp};
    std::size_t  targetChunkIndex{0};
    int          targetLocalTick{0};
    int          clampedGlobalTick{0};
    bool         forcePlaySnapshot{false};
};

/// Pure timeline index over replay chunks, global tick ranges, and seek planning.
class ReplayChunkSchedule {
public:
    void load(
        std::vector<core::format::PlaybackChunkMeta> chunks,
        int                                          totalTicks,
        std::vector<int>                             dimensionTransitionTicks = {}
    );
    void clear() noexcept;

    [[nodiscard]] bool        empty() const noexcept;
    [[nodiscard]] std::size_t chunkCount() const noexcept;
    [[nodiscard]] int         totalTicks() const noexcept;

    [[nodiscard]] int                chunkStartTick(std::size_t chunkIndex) const noexcept;
    [[nodiscard]] int                chunkDuration(std::size_t chunkIndex) const noexcept;
    [[nodiscard]] bool               chunkForcesSnapshot(std::size_t chunkIndex) const noexcept;
    [[nodiscard]] std::string const& chunkName(std::size_t chunkIndex) const;

    [[nodiscard]] std::vector<int> const& dimensionTransitionTicks() const noexcept;

    [[nodiscard]] ChunkLocation locateTick(int globalTick) const noexcept;

    /// Without readable snapshot contexts, only same-chunk seeks can advance in place.
    [[nodiscard]] SeekPlan planSeek(
        std::size_t                                      currentChunkIndex,
        int                                              currentGlobalTick,
        int                                              targetGlobalTick,
        bool                                             chunkCurrentlyLoaded,
        std::span<format::PlaybackSnapshotContext const> contexts = {}
    ) const noexcept;

private:
    struct Entry {
        std::string name;
        int         startTick{0};
        int         duration{0};
        int         endTick{0};
        bool        forcePlaySnapshot{false};
    };

    std::vector<Entry> mChunks;
    std::vector<int>   mDimensionTransitionTicks;
    int                mTotalTicks{0};
};

} // namespace playback::core::replay
