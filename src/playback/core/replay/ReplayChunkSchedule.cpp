#include "playback/core/replay/ReplayChunkSchedule.h"

#include "playback/core/format/PlaybackArchiveLimits.h"

#include <algorithm>
#include <cstdint>
#include <utility>

namespace playback::core::replay {

void ReplayChunkSchedule::load(
    std::vector<core::format::PlaybackChunkMeta> chunks,
    int                                          totalTicks,
    std::vector<int>                             dimensionTransitionTicks
) {
    clear();
    mTotalTicks               = std::max(0, totalTicks);
    mDimensionTransitionTicks = std::move(dimensionTransitionTicks);
    mChunks.reserve(chunks.size());

    std::int64_t runningTick = 0;
    for (std::size_t i = 0; i < chunks.size(); ++i) {
        int const startTick = static_cast<int>(runningTick);
        if (!core::format::tryAddCheckedDurationMs(runningTick, chunks[i].duration)) {
            clear();
            return;
        }
        mChunks.push_back(
            Entry{
                .name              = "chunk_" + std::to_string(i) + ".bin",
                .startTick         = startTick,
                .duration          = chunks[i].duration,
                .endTick           = static_cast<int>(runningTick),
                .forcePlaySnapshot = chunks[i].forcePlaySnapshot,
            }
        );
    }
}

void ReplayChunkSchedule::clear() noexcept {
    mChunks.clear();
    mDimensionTransitionTicks.clear();
    mTotalTicks = 0;
}

bool ReplayChunkSchedule::empty() const noexcept { return mChunks.empty(); }

std::size_t ReplayChunkSchedule::chunkCount() const noexcept { return mChunks.size(); }

int ReplayChunkSchedule::totalTicks() const noexcept { return mTotalTicks; }

int ReplayChunkSchedule::chunkStartTick(std::size_t chunkIndex) const noexcept {
    return chunkIndex < mChunks.size() ? mChunks[chunkIndex].startTick : 0;
}

int ReplayChunkSchedule::chunkDuration(std::size_t chunkIndex) const noexcept {
    return chunkIndex < mChunks.size() ? mChunks[chunkIndex].duration : 0;
}

bool ReplayChunkSchedule::chunkForcesSnapshot(std::size_t chunkIndex) const noexcept {
    return chunkIndex < mChunks.size() ? mChunks[chunkIndex].forcePlaySnapshot : false;
}

std::string const& ReplayChunkSchedule::chunkName(std::size_t chunkIndex) const {
    static std::string const kEmpty;
    return chunkIndex < mChunks.size() ? mChunks[chunkIndex].name : kEmpty;
}

std::vector<int> const& ReplayChunkSchedule::dimensionTransitionTicks() const noexcept {
    return mDimensionTransitionTicks;
}

ChunkLocation ReplayChunkSchedule::locateTick(int globalTick) const noexcept {
    if (mChunks.empty()) {
        return {};
    }

    int const clamped = std::clamp(globalTick, 0, mTotalTicks);
    for (std::size_t i = 0; i < mChunks.size(); ++i) {
        auto const& chunk = mChunks[i];
        if (clamped >= chunk.startTick && clamped < chunk.endTick) {
            return ChunkLocation{
                .chunkIndex = i,
                .localTick  = clamped - chunk.startTick,
                .valid      = true,
            };
        }
    }

    // Handle the final tick boundary on the last non-empty chunk.
    for (std::size_t i = mChunks.size(); i > 0; --i) {
        std::size_t const idx   = i - 1;
        auto const&       chunk = mChunks[idx];
        if (chunk.duration > 0) {
            int const local = std::clamp(clamped - chunk.startTick, 0, chunk.duration);
            return ChunkLocation{
                .chunkIndex = idx,
                .localTick  = local,
                .valid      = true,
            };
        }
    }

    return ChunkLocation{
        .chunkIndex = 0,
        .localTick  = 0,
        .valid      = true,
    };
}

SeekPlan ReplayChunkSchedule::planSeek(
    std::size_t                                      currentChunkIndex,
    int                                              currentGlobalTick,
    int                                              targetGlobalTick,
    bool                                             chunkCurrentlyLoaded,
    std::span<format::PlaybackSnapshotContext const> contexts
) const noexcept {
    int const clampedTarget = std::clamp(targetGlobalTick, 0, mTotalTicks);
    if (mChunks.empty()) {
        return SeekPlan{
            .strategy          = SeekStrategy::NoOp,
            .targetChunkIndex  = 0,
            .targetLocalTick   = 0,
            .clampedGlobalTick = clampedTarget,
            .forcePlaySnapshot = false,
        };
    }

    ChunkLocation const loc = locateTick(clampedTarget);
    if (chunkCurrentlyLoaded && clampedTarget == currentGlobalTick) {
        return SeekPlan{
            .strategy          = SeekStrategy::NoOp,
            .targetChunkIndex  = loc.chunkIndex,
            .targetLocalTick   = loc.localTick,
            .clampedGlobalTick = clampedTarget,
            .forcePlaySnapshot = false,
        };
    }

    auto const canAdvance = [&] {
        if (loc.chunkIndex < currentChunkIndex) return false;
        int firstTick = currentGlobalTick;
        if (loc.chunkIndex != currentChunkIndex) {
            if (loc.chunkIndex >= contexts.size()) return false;
            // An earlier timeline change can make the current snapshot's dimension stale.
            firstTick = mChunks[currentChunkIndex].startTick;
            // The reader leaves a default context when a chunk has no readable snapshot context.
            auto const& current = contexts[currentChunkIndex];
            if (current == format::PlaybackSnapshotContext{}) return false;
            for (auto i = currentChunkIndex + 1; i <= loc.chunkIndex; ++i) {
                if (mChunks[i].forcePlaySnapshot || contexts[i] == format::PlaybackSnapshotContext{}
                    || contexts[i].dimensionId != current.dimensionId) {
                    return false;
                }
            }
        }
        // Tick batches are indexed before advancing the playhead. Also catch timeline-only changes.
        return std::none_of(mDimensionTransitionTicks.begin(), mDimensionTransitionTicks.end(), [&](int tick) {
            return tick >= firstTick && tick < clampedTarget;
        });
    };
    if (chunkCurrentlyLoaded && clampedTarget > currentGlobalTick && canAdvance()) {
        return SeekPlan{
            .strategy          = SeekStrategy::InPlaceForward,
            .targetChunkIndex  = loc.chunkIndex,
            .targetLocalTick   = loc.localTick,
            .clampedGlobalTick = clampedTarget,
            .forcePlaySnapshot = false,
        };
    }

    return SeekPlan{
        .strategy          = SeekStrategy::ReloadChunkSnapshot,
        .targetChunkIndex  = loc.chunkIndex,
        .targetLocalTick   = loc.localTick,
        .clampedGlobalTick = clampedTarget,
        .forcePlaySnapshot = chunkForcesSnapshot(loc.chunkIndex),
    };
}

} // namespace playback::core::replay
