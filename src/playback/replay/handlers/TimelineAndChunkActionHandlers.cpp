#include "playback/replay/ReplaySession.h"

#include "playback/integration/CompatClock.h"
#include "playback/replay/ReplaySessionInternal.h"

#include "mc/world/level/Level.h"

#include <cstdint>

namespace playback::replay {
using namespace detail;

void ReplaySession::onNextTick() {
    if (mIsProcessingSnapshot) {
        failAction("Can't go to next tick while processing snapshot");
        return;
    }
    if (isInSeekBulkCatchUp()) {
        mCurrentTick += 1;
        integration::setCompatReplayClock(mCurrentTick, false);
        if (mReplayTime && mRecordedDoDaylightCycle) {
            ++*mReplayTime;
        }
        mSeekBulkCatchUpDirty = true;
        return;
    }
    // A tick a player did not move still has to settle that player's map bob; the last step would otherwise stick.
    if (mReplayPlayer) {
        auto& level = mReplayPlayer->getLevel();
        for (auto& [rawId, bobTick] : gReplayHandBobTick) {
            if (bobTick == mCurrentTick) continue;
            ActorUniqueID const id{rawId};
            if (!mRecordedEntityIds.contains(id)) continue;
            auto* actor = level.fetchEntity(id, false);
            if (!actor || actor == mReplayPlayer || !actor->isPlayer()) continue;
            updateReplayHandBob(*actor, 0.0f);
            bobTick = mCurrentTick;
        }
        decayIdleReplayWalkAnimation(level, mReplayPlayer, mRecordedEntityIds, mEntityRenderKeys, mCurrentTick);
        level.forEachPlayer([&](Player& player) {
            if (&player == mReplayPlayer) return true;
            if (!mRecordedEntityIds.contains(player.getOrCreateUniqueID())) return true;
            updateReplayGlidingTicks(player, false);
            return true;
        });
    }
    visuals::commitReplayEntityPoses(static_cast<int64_t>(mCurrentTick) + 1);
    if (mReplayPlayer) {
        visuals::refreshReplayRidingAttachments(
            collectEntityRenderTargets(mReplayPlayer->getLevel(), mEntityRenderKeys)
        );
    }
    mCurrentTick += 1;
    integration::setCompatReplayClock(mCurrentTick, false);
    if (mReplayTime && mRecordedDoDaylightCycle) {
        ++*mReplayTime;
    }
    enforceReplayWorldTime();
    updateReplaySubjectPosture(false);
}

void ReplaySession::onSnapshotContext(core::format::PlaybackSnapshotContext const& context) {
    if (!mIsProcessingSnapshot) {
        failAction("Snapshot context appeared outside a replay snapshot");
        return;
    }
    if (mReaderIndex >= mSnapshotContexts.size() || context != mSnapshotContexts[mReaderIndex]) {
        failAction("Replay snapshot context changed after preflight");
        return;
    }
}

void ReplaySession::onLevelChunkCached(int32_t cacheIndex) {
    if (isCrossVersionMode() && mUsingPersistentChunks) return;
    enqueueCachedChunkPacket(cacheIndex, true);
}

void ReplaySession::onSubChunkCached(int32_t cacheIndex) {
    if (isCrossVersionMode() && mUsingPersistentChunks) return;
    enqueueCachedChunkPacket(cacheIndex, false);
}

} // namespace playback::replay
