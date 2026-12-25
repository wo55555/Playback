#pragma once

#include "playback/core/format/PlaybackChunkCodec.h"

#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace playback::core::recording {

struct DimensionTransitionStagingStats {
    uint64_t committedTransitions{0};
    uint64_t discardedOnClose{0};
    uint64_t discardedOnTimeout{0};
    uint64_t supersededTransitions{0};
    uint64_t droppedOverflowPackets{0};
};

class DimensionTransitionStaging {
public:
    static constexpr int         kDefaultTimeoutTicks = 200;
    static constexpr std::size_t kDefaultMaxPackets   = 8192;
    static constexpr std::size_t kDefaultMaxBytes     = 32u * 1024u * 1024u;

    void setTimeoutTicks(int ticks) { mTimeoutTicks = ticks > 0 ? ticks : 1; }

    bool beginOrSupersede(int32_t targetDim) {
        if (active() && mTargetDimensionId == targetDim) return false;
        cancelReturnToOrigin();
        mTargetDimensionId = targetDim;
        mActive            = true;
        return true;
    }

    bool stagePacket(core::format::SerializedPacket pkt) {
        if (!active()) return false;
        auto const bytes = pkt.payload.size();
        if (mPackets.size() >= kDefaultMaxPackets || bytes > kDefaultMaxBytes - mBytes) {
            ++mStats.droppedOverflowPackets;
            return false;
        }
        mPackets.push_back(std::move(pkt));
        mBytes += bytes;
        return true;
    }

    bool advanceTickAndCheckTimeout(int ticks = 1) {
        if (!active() || ticks <= 0) return false;
        if (ticks < mTimeoutTicks - mElapsedTicks) {
            mElapsedTicks += ticks;
            return false;
        }
        ++mStats.discardedOnTimeout;
        clearBucket();
        return true;
    }

    std::vector<core::format::SerializedPacket> commit(int32_t confirmedDim) {
        if (!active()) return {};
        if (confirmedDim != mTargetDimensionId) {
            cancelReturnToOrigin();
            return {};
        }
        ++mStats.committedTransitions;
        auto packets = std::move(mPackets);
        clearBucket();
        return packets;
    }

    void discardOnClose() {
        if (!active()) return;
        ++mStats.discardedOnClose;
        clearBucket();
    }

    void cancelReturnToOrigin() {
        if (!active()) return;
        ++mStats.supersededTransitions;
        clearBucket();
    }

    void reset() {
        clearBucket();
        mStats = {};
    }

    [[nodiscard]] bool        active() const noexcept { return mActive; }
    [[nodiscard]] int32_t     targetDimensionId() const noexcept { return mTargetDimensionId; }
    [[nodiscard]] int         elapsedTicks() const noexcept { return mElapsedTicks; }
    [[nodiscard]] std::size_t stagedPacketCount() const noexcept { return mPackets.size(); }
    [[nodiscard]] DimensionTransitionStagingStats const& stats() const noexcept { return mStats; }

private:
    void clearBucket() {
        mActive            = false;
        mTargetDimensionId = -1;
        mElapsedTicks      = 0;
        mBytes             = 0;
        mPackets.clear();
    }

    bool                                        mActive{false};
    int32_t                                     mTargetDimensionId{-1};
    int                                         mElapsedTicks{0};
    int                                         mTimeoutTicks{kDefaultTimeoutTicks};
    std::size_t                                 mBytes{0};
    std::vector<core::format::SerializedPacket> mPackets;
    DimensionTransitionStagingStats             mStats;
};

} // namespace playback::core::recording
