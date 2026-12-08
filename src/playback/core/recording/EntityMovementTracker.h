#pragma once

#include "playback/core/format/PlaybackChunkCodec.h"

#include <cstdint>
#include <span>
#include <unordered_map>
#include <vector>

namespace playback::core::recording {

// Deduplicates per-tick entity movement samples across consecutive ticks.
class EntityMovementTracker {
public:
    EntityMovementTracker()  = default;
    ~EntityMovementTracker() = default;

    // Returns only entities newly seen this tick or whose pose/ground state changed bitwise,
    // and replaces tracked state with the current tick's entities so despawned ones do not leak.
    [[nodiscard]] std::vector<core::format::EntityMoveSample>
    filterChanged(std::span<core::format::EntityMoveSample const> samples);

    void clear();

private:
    std::unordered_map<int64_t, core::format::EntityMoveSample> mLastSamples;
};

} // namespace playback::core::recording
