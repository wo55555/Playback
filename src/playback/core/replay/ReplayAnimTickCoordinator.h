#pragma once

#include "playback/core/replay/ReplayActorAnimPolicy.h"

#include <cstdint>
#include <optional>

namespace playback::core::replay {

struct ReplayAnimTickInput {
    bool                        guardChanged{};
    bool                        storeChanged{};
    int                         tick{-1};
    int                         committedTick{-1};
    std::optional<bool>         bulkCatchUp{};
    bool                        hold{};
    bool                        itemUseReady{};
    std::optional<std::int64_t> subjectId{};
    bool                        hasFollowerSubject{};
    bool                        followerIsPlayer{};
    bool                        followerIsRecorder{};
    bool                        allowSubjectSync{true};
    bool                        dropOnHold{};
};

struct ReplayAnimTrackRetention {
    bool eraseTrack{};
    bool removeWalk{};
    bool endItemUse{};
    bool process{};
};

template <typename ActorPtr>
struct ReplayTrackResolution {
    ActorPtr actor{};
    bool     sameIdentity{};
    bool     isPlayer{};
    bool     isSubject{};
};

[[nodiscard]] constexpr bool
shouldVisitReplayAnimTrack(bool beginTick, bool recordedPlayer, bool isSubject) noexcept {
    return beginTick || recordedPlayer || isSubject;
}

[[nodiscard]] constexpr ReplayAnimTrackRetention
planReplayAnimTrackRetention(ReplayTrackAction action, bool beginTick, bool dropOnHold = false) noexcept {
    if (action != ReplayTrackAction::Drop) return {.process = true};
    bool const erase = beginTick || dropOnHold;
    return {.eraseTrack = erase, .removeWalk = erase, .endItemUse = true};
}

struct ReplayAnimTickResult {
    ReplayAnimSyncDecision plan{};
    ReplayAnimCommit       commit{};
    bool                   ready{};
    bool                   syncedSubject{};
    bool                   ranSubjectFallback{};
};

template <typename TrackMap, typename Adapter>
ReplayAnimTickResult coordinateReplayAnimTick(
    TrackMap&                  tracks,
    ItemUseTickTracker&        itemUse,
    ReplayAnimTickInput const& input,
    Adapter&&                  adapter
) {
    ReplayAnimTickResult result{};
    result.ready = input.itemUseReady;
    result.plan  = planReplayAnimSync(
        input.guardChanged, input.storeChanged, input.tick, input.committedTick, input.bulkCatchUp, input.hold
    );
    if (result.plan.resetTracks) {
        adapter.onReset();
        itemUse.beginTick(false);
    }
    if (!result.plan.beginTick && !result.plan.runItemUse) return result;

    bool const snap = input.bulkCatchUp.value_or(false);
    if (result.plan.beginTick) itemUse.beginTick(snap);

    result.commit = planReplayAnimCommit(
        result.plan.beginTick,
        input.hasFollowerSubject,
        input.followerIsPlayer,
        input.followerIsRecorder,
        snap,
        input.tick,
        result.plan.resetTracks ? -1 : input.committedTick
    );

    for (auto it = tracks.begin(); it != tracks.end();) {
        auto&      entry     = *it;
        auto const id        = entry.first;
        auto&      track     = entry.second;
        bool const isSubject = input.subjectId.has_value() && id == *input.subjectId;
        if (!shouldVisitReplayAnimTrack(result.plan.beginTick, track.state.recordedPlayer, isSubject)) {
            ++it;
            continue;
        }
        auto const resolved = adapter.resolveTrack(id, track);
        auto const action   = planReplayTrack(resolved.actor != nullptr, resolved.sameIdentity, /*applyingMove=*/false);
        auto const retain   = planReplayAnimTrackRetention(action, result.plan.beginTick, input.dropOnHold);
        if (!retain.process) {
            if (retain.removeWalk) adapter.removeWalk(id, track);
            if (retain.endItemUse) itemUse.endUse(id);
            if (retain.eraseTrack) {
                it = tracks.erase(it);
                continue;
            }
            ++it;
            continue;
        }
        ++it;
        bool const effectiveSubject = isSubject || resolved.isSubject;
        auto const finish           = finishReplayTrack(
            track.state,
            result.plan,
            input.tick,
            snap,
            resolved.isPlayer,
            effectiveSubject,
            input.allowSubjectSync,
            result.commit.captureFollower
        );
        if (result.plan.beginTick) adapter.onBeginTickTrack(id, track, resolved.actor, finish, snap);
        if (input.itemUseReady && finish.runItemUse) {
            adapter.onSyncItemUse(id, resolved.actor, input.hold);
            if (effectiveSubject) result.syncedSubject = true;
        } else if (result.plan.runItemUse) {
            itemUse.endUse(id);
        }
    }

    if (needsReplaySubjectUse(input.itemUseReady, result.plan.runItemUse, result.syncedSubject, input.subjectId)) {
        result.ranSubjectFallback = true;
        adapter.onSyncSubjectFallback(*input.subjectId, input.hold);
    }

    if (result.commit.commit) adapter.onCommit(input.tick, result.commit);
    return result;
}

} // namespace playback::core::replay
