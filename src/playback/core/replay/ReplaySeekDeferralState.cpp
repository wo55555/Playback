#include "playback/core/replay/ReplaySeekDeferralState.h"

namespace playback::core::replay {

bool ReplaySeekDeferralState::defer(bool isDeferralOpen, int index, RecordedChunk const& chunk, bool skipped) {
    if (!isDeferralOpen) return false;

    auto const sequence = ++mSequence;
    if (chunk.isLevelChunk) {
        mDeferredLevelChunks.push_back(DeferredLevelChunk{index, sequence, chunk.column, skipped});
    } else {
        DeferredSubChunk deferred{index, sequence, skipped, {}};
        if (!skipped) deferred.places = chunk.places;
        mDeferredSubChunks.push_back(std::move(deferred));
    }
    if (!skipped) noteChunk(chunk, sequence);
    mChunksDeferred = true;
    return true;
}

void ReplaySeekDeferralState::trackStreaming(RecordedChunk const& chunk, bool skipped) {
    if (skipped) return;
    noteChunk(chunk, ++mSequence);
}

bool ReplaySeekDeferralState::holdsColumn(ChunkColumnKey column) const { return mLatestLevel.contains(column); }

bool ReplaySeekDeferralState::holdsSubChunk(ChunkColumnKey column, int subChunk) const {
    auto const subChunks = mLatestSub.find(column);
    return subChunks != mLatestSub.end() && subChunks->second.contains(subChunk);
}

bool ReplaySeekDeferralState::isLevelChunkSuperseded(ChunkColumnKey column, uint64_t sequence) const {
    return levelChunkAfter(column, sequence);
}

bool ReplaySeekDeferralState::holdBlockPacket(uint16_t id, std::string payload, ChunkColumnKey column, int subChunk) {
    if (!holdsColumn(column) && !holdsSubChunk(column, subChunk)) return false;
    mHeldBlocks.push_back(HeldBlockPacket{id, std::move(payload), column, subChunk, ++mSequence});
    return true;
}

void ReplaySeekDeferralState::interruptForChunk(
    uint16_t    id,
    std::string payload,
    bool        recordedLocalPlayer,
    bool        pendingInjection
) {
    mReleased.push_back(ReleasedPacket{id, std::move(payload), recordedLocalPlayer});
    if (pendingInjection) mTickInterrupted = true;
}

std::vector<ReplaySeekDeferralState::ReleasedPacket> ReplaySeekDeferralState::takeReleased() {
    mTickResuming    = mTickInterrupted;
    mTickInterrupted = false;
    auto packets     = std::move(mReleased);
    mReleased.clear();
    return packets;
}

ReplaySeekDeferralState::FlushResult ReplaySeekDeferralState::flush(FlushOptions options) {
    FlushResult result;
    if (!mChunksDeferred) return result;
    result.hadDeferred = true;

    result.levelChunkIndices.reserve(mDeferredLevelChunks.size());
    for (auto const& deferred : mDeferredLevelChunks) {
        if (!deferred.passthrough && levelChunkAfter(deferred.pos, deferred.sequence)) continue;
        result.levelChunkIndices.push_back(deferred.index);
    }

    result.subChunks.reserve(mDeferredSubChunks.size());
    for (auto const& deferred : mDeferredSubChunks) {
        if (deferred.passthrough) {
            result.subChunks.push_back(FlushedSubChunk{deferred.index, false, {}});
            continue;
        }

        // Failed entries never rewrite a place, so only successful ones can be superseded.
        // A failed place is still replayed: it is not a rewrite and must stay in the mask.
        size_t successful = 0;
        size_t superseded = 0;
        bool   hasFailed  = false;
        for (auto const& place : deferred.places) {
            if (!place.successful) {
                hasFailed = true;
                continue;
            }
            ++successful;
            if (blockLevelChunkAfter(place.column, deferred.sequence)
                || subChunkAfter(place.column, place.subChunk, deferred.sequence)) {
                ++superseded;
            }
        }
        if (superseded == 0) {
            // A failed-only packet placed nothing. Seek flush still replays it; other callers drop it.
            if (successful == 0 && !options.replayFailedOnly) continue;
            result.subChunks.push_back(FlushedSubChunk{deferred.index, false, {}});
            continue;
        }
        // Every successful place was replaced and nothing failed was left to keep.
        if (!hasFailed && superseded == successful) continue;

        FlushedSubChunk partial{deferred.index, true, {}};
        partial.keepEntryMask.reserve(deferred.places.size());
        for (auto const& place : deferred.places) {
            bool const drop = place.successful
                           && (blockLevelChunkAfter(place.column, deferred.sequence)
                               || subChunkAfter(place.column, place.subChunk, deferred.sequence));
            partial.keepEntryMask.push_back(!drop);
        }
        result.subChunks.push_back(std::move(partial));
    }

    releaseSurvivingHeldBlocks();

    mChunksDeferred = false;
    mDeferredLevelChunks.clear();
    mDeferredSubChunks.clear();
    mLatestLevel.clear();
    mLatestBlockLevel.clear();
    mLatestSub.clear();
    mHeldBlocks.clear();
    return result;
}

void ReplaySeekDeferralState::finishStreamingBatch() {
    releaseSurvivingHeldBlocks();
    mLatestLevel.clear();
    mLatestBlockLevel.clear();
    mLatestSub.clear();
    mHeldBlocks.clear();
    mTimelineStreaming = false;
}

void ReplaySeekDeferralState::clear() noexcept {
    mChunksDeferred    = false;
    mFlushedBatch      = false;
    mTimelineStreaming = false;
    mWindowEntered     = false;
    mTickInterrupted   = false;
    mTickResuming      = false;
    mSequence          = 0;
    mDeferredLevelChunks.clear();
    mDeferredSubChunks.clear();
    mHeldBlocks.clear();
    mReleased.clear();
    mLatestLevel.clear();
    mLatestBlockLevel.clear();
    mLatestSub.clear();
}

void ReplaySeekDeferralState::noteChunk(RecordedChunk const& chunk, uint64_t sequence) {
    if (chunk.isLevelChunk) {
        mLatestLevel.insert_or_assign(chunk.column, sequence);
        // A request-mode LevelChunk keeps the subchunks already loaded for that column.
        if (chunk.carriesBlockData) mLatestBlockLevel.insert_or_assign(chunk.column, sequence);
        return;
    }
    for (auto const& place : chunk.places) {
        if (place.successful) mLatestSub[place.column].insert_or_assign(place.subChunk, sequence);
    }
}

void ReplaySeekDeferralState::releaseSurvivingHeldBlocks() {
    for (auto& held : mHeldBlocks) {
        if (blockLevelChunkAfter(held.column, held.sequence)) continue;
        if (subChunkAfter(held.column, held.subChunk, held.sequence)) continue;
        mReleased.push_back(ReleasedPacket{held.id, std::move(held.payload), false});
    }
}

bool ReplaySeekDeferralState::levelChunkAfter(ChunkColumnKey column, uint64_t sequence) const {
    // Sequence 0 is the unrecorded sentinel, not a packet. Equal sequences never dominate.
    if (sequence == 0) return false;
    auto const latest = mLatestLevel.find(column);
    return latest != mLatestLevel.end() && latest->second > sequence;
}

bool ReplaySeekDeferralState::blockLevelChunkAfter(ChunkColumnKey column, uint64_t sequence) const {
    auto const latest = mLatestBlockLevel.find(column);
    return latest != mLatestBlockLevel.end() && latest->second > sequence;
}

bool ReplaySeekDeferralState::subChunkAfter(ChunkColumnKey column, int subChunk, uint64_t sequence) const {
    auto const subChunks = mLatestSub.find(column);
    if (subChunks == mLatestSub.end()) return false;
    auto const latest = subChunks->second.find(subChunk);
    return latest != subChunks->second.end() && latest->second > sequence;
}

} // namespace playback::core::replay
