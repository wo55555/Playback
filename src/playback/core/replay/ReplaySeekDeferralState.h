#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace playback::core::replay {

struct ChunkColumnKey {
    int32_t x{};
    int32_t z{};

    friend constexpr bool operator==(ChunkColumnKey, ChunkColumnKey) = default;
};

struct ChunkColumnKeyHash {
    [[nodiscard]] std::size_t operator()(ChunkColumnKey key) const noexcept {
        auto const packed = (static_cast<uint64_t>(static_cast<uint32_t>(key.x)) << 32)
                          | static_cast<uint64_t>(static_cast<uint32_t>(key.z));
        return static_cast<std::size_t>(packed);
    }
};

// Pure record of a seek's held chunk packets and the later packets that replace them.
// A later packet for the same place wins only when its sequence is strictly greater.
class ReplaySeekDeferralState {
public:
    struct DeferredLevelChunk {
        int            index{};
        uint64_t       sequence{};
        ChunkColumnKey pos{};
        bool           passthrough{};
    };

    struct DeferredSubChunkPlace {
        ChunkColumnKey column{};
        int            subChunk{};
        bool           successful{};
    };

    struct DeferredSubChunk {
        int                                index{};
        uint64_t                           sequence{};
        bool                               passthrough{};
        std::vector<DeferredSubChunkPlace> places;
    };

    struct HeldBlockPacket {
        uint16_t       id{};
        std::string    payload;
        ChunkColumnKey column{};
        int            subChunk{};
        uint64_t       sequence{};
    };

    struct ReleasedPacket {
        uint16_t    id{};
        std::string payload;
        bool        recordedLocalPlayer{};
    };

    // Decoded shape the session already has. carriesBlockData is false for a request-mode LevelChunk.
    struct RecordedChunk {
        bool                               isLevelChunk{};
        ChunkColumnKey                     column{};
        bool                               carriesBlockData{};
        std::vector<DeferredSubChunkPlace> places;
    };

    // partial == false means the recorded index is replayed whole.
    // partial == true means the caller keeps places[i] only where keepEntryMask[i] is true.
    struct FlushedSubChunk {
        int               index{};
        bool              partial{false};
        std::vector<bool> keepEntryMask;
    };

    // replayFailedOnly keeps a packet that placed nothing. Seek flush drops those; streaming callers leave it false.
    struct FlushOptions {
        bool replayFailedOnly{false};
    };

    struct FlushResult {
        std::vector<int>             levelChunkIndices;
        std::vector<FlushedSubChunk> subChunks;
        bool                         hadDeferred{false};

        [[nodiscard]] bool empty() const noexcept { return levelChunkIndices.empty() && subChunks.empty(); }
    };

    [[nodiscard]] bool chunksDeferred() const noexcept { return mChunksDeferred; }
    [[nodiscard]] bool flushedBatch() const noexcept { return mFlushedBatch; }
    [[nodiscard]] bool timelineStreaming() const noexcept { return mTimelineStreaming; }
    [[nodiscard]] bool dimensionEntryChunks() const noexcept { return mDimensionEntryChunks; }
    [[nodiscard]] bool windowEntered() const noexcept { return mWindowEntered; }
    [[nodiscard]] bool tickInterrupted() const noexcept { return mTickInterrupted; }
    [[nodiscard]] bool tickResuming() const noexcept { return mTickResuming; }
    [[nodiscard]] bool hasReleasedPackets() const noexcept { return !mReleased.empty(); }

    void setFlushedBatch(bool value) noexcept { mFlushedBatch = value; }
    void setTimelineStreaming(bool value) noexcept { mTimelineStreaming = value; }
    void setDimensionEntryChunks(bool value) noexcept { mDimensionEntryChunks = value; }
    void setWindowEntered(bool value) noexcept { mWindowEntered = value; }

    void resetSeekWindow() noexcept {
        mWindowEntered = false;
        mTickResuming  = false;
    }

    void reopenSeekWindow() noexcept { mWindowEntered = false; }

    [[nodiscard]] bool consumeTickResuming() noexcept { return std::exchange(mTickResuming, false); }

    // Returns false when the deferral is closed. Skipped packets are recorded but do not update the maps.
    bool defer(bool isDeferralOpen, int index, RecordedChunk const& chunk, bool skipped);

    // Streaming batches rewrite the maps without holding the packet itself.
    void trackStreaming(RecordedChunk const& chunk, bool skipped);

    [[nodiscard]] bool holdsColumn(ChunkColumnKey column) const;
    [[nodiscard]] bool holdsSubChunk(ChunkColumnKey column, int subChunk) const;
    [[nodiscard]] bool isLevelChunkSuperseded(ChunkColumnKey column, uint64_t sequence) const;

    // Holds a block update only while its column or subchunk is still queued behind newer chunk data.
    bool holdBlockPacket(uint16_t id, std::string payload, ChunkColumnKey column, int subChunk);

    // An entity landing in an unloaded held column waits until the batch is injected.
    void interruptForChunk(uint16_t id, std::string payload, bool recordedLocalPlayer, bool pendingInjection);

    [[nodiscard]] std::vector<ReleasedPacket> takeReleased();

    // Drops packets strictly older than a later packet for the same place, then releases surviving block updates.
    [[nodiscard]] FlushResult flush(FlushOptions options);

    // A finished streaming batch applies its held block updates and forgets the columns it was rewriting.
    void finishStreamingBatch();

    // Clears every seek map and flag except dimensionEntryChunks, which belongs to the dimension transition.
    void clear() noexcept;

private:
    using ColumnMap   = std::unordered_map<ChunkColumnKey, uint64_t, ChunkColumnKeyHash>;
    using SubChunkMap = std::unordered_map<ChunkColumnKey, std::unordered_map<int, uint64_t>, ChunkColumnKeyHash>;

    void noteChunk(RecordedChunk const& chunk, uint64_t sequence);
    void releaseSurvivingHeldBlocks();

    [[nodiscard]] bool levelChunkAfter(ChunkColumnKey column, uint64_t sequence) const;
    [[nodiscard]] bool blockLevelChunkAfter(ChunkColumnKey column, uint64_t sequence) const;
    [[nodiscard]] bool subChunkAfter(ChunkColumnKey column, int subChunk, uint64_t sequence) const;

    bool mChunksDeferred{false};
    bool mFlushedBatch{false};
    bool mTimelineStreaming{false};
    bool mDimensionEntryChunks{false};
    bool mWindowEntered{false};
    bool mTickInterrupted{false};
    bool mTickResuming{false};

    uint64_t mSequence{0};

    std::vector<DeferredLevelChunk> mDeferredLevelChunks;
    std::vector<DeferredSubChunk>   mDeferredSubChunks;
    std::vector<HeldBlockPacket>    mHeldBlocks;
    std::vector<ReleasedPacket>     mReleased;

    ColumnMap   mLatestLevel;
    ColumnMap   mLatestBlockLevel;
    SubChunkMap mLatestSub;
};

} // namespace playback::core::replay
