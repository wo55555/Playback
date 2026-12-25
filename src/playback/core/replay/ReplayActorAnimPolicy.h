#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <unordered_map>

namespace playback::core::replay {

struct WalkAnimTracker {
    float speedOld{};
    float speedNew{};
    float pos{};
    int   lastTick{-1};

    void reset() noexcept { *this = {}; }
};

// A riding actor retains the previous swing while its target speed drops to zero.
inline void stepWalkAnimation(WalkAnimTracker& state, float dx, float dz, bool riding, int tick) noexcept {
    float const target = riding ? 0.0f : std::min(std::hypot(dx, dz) * 4.0f, 1.0f);
    state.speedOld     = state.speedNew;
    state.speedNew    += (target - state.speedNew) * 0.4f;
    state.pos         += state.speedNew;
    state.lastTick     = tick;
}

// Run after movement. A settled track can be removed after publishing its final position.
enum class WalkIdleResult { Skipped, Advanced, Settled };

inline WalkIdleResult decayIdleWalkAnimation(WalkAnimTracker& state, int tick) noexcept {
    if (state.lastTick == tick) return WalkIdleResult::Skipped;
    stepWalkAnimation(state, 0.0f, 0.0f, false, tick);
    if (state.speedNew < 1e-4f && state.speedOld < 1e-4f) {
        state.speedOld = state.speedNew = 0.0f;
        return WalkIdleResult::Settled;
    }
    return WalkIdleResult::Advanced;
}

inline constexpr int kMinGlidingSeekTicks = 10;

constexpr int stepFallFlyTicks(int ticks, bool gliding, bool snapToFull) noexcept {
    if (!gliding) return 0;
    return snapToFull ? std::max(ticks, kMinGlidingSeekTicks) : ticks + 1;
}

constexpr bool shouldDecrementItemUse(bool hasItemInUseTicksDuringMovement, int duration) noexcept {
    return hasItemInUseTicksDuringMovement && duration > 1;
}

class ItemUseTickTracker {
public:
    // Call once before visiting players, including ticks with no active item use.
    void beginTick(bool bulkCatchUp) noexcept {
        mHeld.clear();
        mBulkCatchUp = bulkCatchUp;
    }

    int step(
        std::int64_t playerId,
        bool         recordedPlayer,
        void const*  item,
        int          duration,
        bool         hasItemInUseTicksDuringMovement
    ) {
        if (!recordedPlayer) return duration;
        if (shouldDecrementItemUse(hasItemInUseTicksDuringMovement, duration)) --duration;
        if (!mBulkCatchUp) mHeld[playerId] = {item, duration};
        return duration;
    }

    // Between replay ticks a longer duration indicates a restarted or reloaded use.
    int holdBaseline(std::int64_t playerId, bool recordedPlayer, void const* item, int duration) {
        if (!recordedPlayer) return duration;
        auto const it = mHeld.find(playerId);
        if (it != mHeld.end() && it->second.item == item && duration <= it->second.duration) {
            return it->second.duration;
        }
        mHeld[playerId] = {item, duration};
        return duration;
    }

    void endUse(std::int64_t playerId) { mHeld.erase(playerId); }

private:
    struct Baseline {
        void const* item; // Opaque identity only; never dereferenced.
        int         duration;
    };
    std::unordered_map<std::int64_t, Baseline> mHeld;
    bool                                       mBulkCatchUp{};
};

} // namespace playback::core::replay
