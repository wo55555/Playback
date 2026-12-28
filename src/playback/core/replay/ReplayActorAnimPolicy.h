#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <unordered_map>
#include <utility>

namespace playback::core::replay {

enum class ReplayAnimSyncAction : std::uint8_t { Noop, ResetAndHold, AdvanceTick, HoldBetweenTicks };

struct ReplayAnimSyncDecision {
    ReplayAnimSyncAction action{ReplayAnimSyncAction::Noop};
    bool                 resetTracks{};
    bool                 beginTick{};
    bool                 advanceIdle{};
    bool                 runItemUse{};
};

[[nodiscard]] constexpr ReplayAnimSyncDecision planReplayAnimSync(
    bool                guardChanged,
    bool                storeChanged,
    int                 tick,
    int                 committedTick,
    std::optional<bool> bulkCatchUp,
    bool                hold
) noexcept {
    bool const reset = guardChanged || storeChanged || tick < committedTick;
    // Reset clears the item-use baseline and restores the committed tick before the boundary check.
    if (reset) committedTick = -1;
    if (bulkCatchUp.has_value() && tick != committedTick) {
        return {ReplayAnimSyncAction::AdvanceTick, reset, true, !*bulkCatchUp, true};
    }
    if (reset) return {ReplayAnimSyncAction::ResetAndHold, true, false, false, hold};
    if (hold) return {ReplayAnimSyncAction::HoldBetweenTicks, false, false, false, true};
    return {};
}

[[nodiscard]] constexpr bool shouldStepReplayGlide(bool recordedPlayer, bool movedThisTick, bool bulkCatchUp) noexcept {
    return recordedPlayer && (!movedThisTick || bulkCatchUp);
}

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

struct ReplayTrackState {
    WalkAnimTracker walk{};
    bool            walking{}, moved{}, recordedPlayer{}, grounded{};
};

enum class ReplayTrackAction : std::uint8_t { Keep, Replace, Drop };

[[nodiscard]] constexpr ReplayTrackAction planReplayTrack(bool resolved, bool sameIdentity, bool applyingMove) noexcept {
    if (!resolved) return ReplayTrackAction::Drop;
    if (sameIdentity) return ReplayTrackAction::Keep;
    return applyingMove ? ReplayTrackAction::Replace : ReplayTrackAction::Drop;
}

struct ReplayMoveDecision {
    bool firstMove{}, stepGlide{};
};

[[nodiscard]] inline ReplayMoveDecision
beginReplayMove(ReplayTrackState& state, bool samplePlayer, bool livePlayer, bool grounded) noexcept {
    state.grounded       = grounded;
    state.recordedPlayer = samplePlayer && livePlayer;
    bool const first     = !std::exchange(state.moved, true);
    return {first, shouldStepReplayGlide(state.recordedPlayer, !first, false)};
}

struct ReplayWalkUpdate {
    float                previousSpeed{}, previousPos{};
    std::optional<float> distance{};
    bool                 publish{};
};

[[nodiscard]] inline ReplayWalkUpdate stepReplayMoveWalk(
    ReplayTrackState& state,
    float             dx,
    float             dz,
    bool              hasPrev,
    bool              riding,
    int               committed
) noexcept {
    ReplayWalkUpdate update{state.walk.speedNew, state.walk.pos};
    if (hasPrev && !riding) update.distance = std::hypot(dx, dz);
    stepWalkAnimation(state.walk, hasPrev ? dx : 0.0f, hasPrev ? dz : 0.0f, riding, committed);
    state.walking  = true;
    update.publish = true;
    return update;
}

struct ReplayTrackFinish {
    ReplayWalkUpdate walk{};
    bool             stepGlide{}, runItemUse{}, capturePosture{};
};

[[nodiscard]] inline ReplayTrackFinish finishReplayTrack(
    ReplayTrackState&             state,
    ReplayAnimSyncDecision const& sync,
    int                           tick,
    bool                          bulk,
    bool                          livePlayer,
    bool                          subject,
    bool                          allowSubjectSync,
    bool                          followPlayer
) noexcept {
    ReplayTrackFinish finish{};
    bool const recorded = livePlayer && (state.recordedPlayer || (allowSubjectSync && subject));
    finish.runItemUse   = recorded && sync.runItemUse;
    if (!sync.beginTick) return finish;

    // The final tick is only known at commit, after any coalesced movement samples.
    bool const moved = std::exchange(state.moved, false);
    if (moved) state.walk.lastTick = tick;
    if (state.walking && sync.advanceIdle) {
        auto const previous = state.walk;
        auto const result   = decayIdleWalkAnimation(state.walk, tick);
        if (result != WalkIdleResult::Skipped) {
            finish.walk   = {previous.speedNew, previous.pos, std::nullopt, true};
            state.walking = result != WalkIdleResult::Settled;
        }
    }
    finish.stepGlide      = shouldStepReplayGlide(recorded, moved, bulk);
    finish.capturePosture = recorded && followPlayer && subject;
    return finish;
}

[[nodiscard]] constexpr bool
needsReplaySubjectUse(bool ready, bool runItemUse, bool synced, std::optional<std::int64_t> subject) noexcept {
    return ready && runItemUse && !synced && subject.has_value() && *subject != 0 && *subject != -1;
}

struct ReplayAnimCommit {
    bool captureFollower{}, snapFollower{}, commit{};
};

[[nodiscard]] constexpr ReplayAnimCommit planReplayAnimCommit(
    bool beginTick,
    bool hasSubject,
    bool player,
    bool recorder,
    bool bulk,
    int  tick,
    int  committed
) noexcept {
    return {
        beginTick && hasSubject && player && !recorder,
        bulk || committed < 0 || (static_cast<std::int64_t>(tick) - committed) != 1,
        beginTick,
    };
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

struct ActorCaptureDecision {
    bool includeActor{};
    bool captureLocal{};
    bool readMetadata{};
    bool emitActorSpawn{};
    bool emitLocalSpawn{};
    bool stripLocalSpawn{};
    bool stripActorSpawn{};
};

[[nodiscard]] constexpr ActorCaptureDecision planActorCapture(
    bool isLocal,
    bool isExcluded,
    bool isKnown,
    bool includeLocal,
    bool localWithSpawn,
    bool unknownWithSpawn
) noexcept {
    bool const captureLocal = isLocal && includeLocal;
    bool const unknown      = !isExcluded && !isKnown;
    bool const actorSpawn   = unknown && unknownWithSpawn;
    bool const localSpawn   = captureLocal && localWithSpawn;
    bool const sharedState  = captureLocal && !isExcluded;
    return {
        !isExcluded,
        captureLocal,
        unknown || localSpawn, // Unknown pose queries also supply labels for the entity picker.
        actorSpawn,
        localSpawn,
        sharedState && !localSpawn,
        sharedState && !actorSpawn,
    };
}

inline constexpr std::array<int, 3> kSnapshotInventoryContainerOrder{0, 120, 119};
inline constexpr int kInventorySlotCount = 36, kArmorSlotCount = 4, kHotbarSlotCount = 9;

[[nodiscard]] constexpr bool isValidHotbarSlot(int slot) noexcept {
    return slot >= 0 && slot < kHotbarSlotCount;
}

[[nodiscard]] constexpr bool
shouldUseObservedEquipmentSlot(bool isOffhand, bool hasExplicitLocalOffhandInventory) noexcept {
    return isOffhand && !hasExplicitLocalOffhandInventory;
}

} // namespace playback::core::replay
