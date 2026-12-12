#pragma once

#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/format/PlaybackMeta.h"
#include "playback/ports/ZipArchive.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace playback::core::format {

struct ReplayPacketEvent {
    uint16_t    packetId{0};
    std::string payload;
    bool        isSnapshot{false};
    bool        isLocalPlayer{false};
    bool        isConfiguration{false};
};

struct ReplayLocalCameraSample {
    float offsetX{};
    float offsetY{};
    float offsetZ{};
    float fov{70.0f};
    bool  hasView{false};
    float viewX{};
    float viewY{};
    float viewZ{};
    float viewYaw{};
    float viewPitch{};
};

struct ReplayTickBatch {
    int                                     tickIndex{0};
    std::vector<ReplayPacketEvent>          packets;
    std::optional<ReplayLocalCameraSample>  localCamera;
    std::vector<EntityMoveSample>           entityMoves;
    std::vector<LocalViewSample>            localViewSamples;
    std::vector<MemorySoundRecord>          memorySounds;
    std::vector<ModChannelDictEntry>        modChannelDict;
    std::vector<ModDataEntry>               modStateBaselines;
    std::vector<ModDataEntry>               modData;
    std::vector<std::string>                persistentChunks;
    std::vector<PersistentBlockUpdateEntry> persistentBlockUpdates;
    std::vector<PersistentBlockUpdates>     persistentBlockUpdateBatches;
    std::vector<PersistentItemUpdateEntry>  persistentItemUpdates;
    bool                                    resetModChannelDict{false};
};

struct ReplaySnapshotBatch {
    PlaybackSnapshotContext                 context{};
    std::vector<ReplayPacketEvent>          packets;
    std::vector<ModChannelDictEntry>        modChannelDict;
    std::vector<ModDataEntry>               modStateBaselines;
    std::vector<std::string>                persistentChunks;
    std::vector<PersistentBlockUpdateEntry> persistentBlockUpdates;
    std::vector<PersistentBlockUpdates>     persistentBlockUpdateBatches;
    std::vector<PersistentItemUpdateEntry>  persistentItemUpdates;
};

class PlaybackArchiveReader {
public:
    PlaybackArchiveReader()  = default;
    ~PlaybackArchiveReader() = default;

    [[nodiscard]] bool
         open(ports::IZipArchive& zip, std::filesystem::path const& filePath, std::string* error = nullptr);
    void close();

    [[nodiscard]] bool                           isOpen() const noexcept { return mIsOpen; }
    [[nodiscard]] ports::IZipArchive const*      zipArchive() const noexcept { return mZip; }
    [[nodiscard]] std::filesystem::path const&   filePath() const noexcept { return mFilePath; }
    [[nodiscard]] PlaybackMeta const&            meta() const noexcept { return mMeta; }
    [[nodiscard]] PlaybackSnapshotContext const& initialContext() const noexcept { return mInitialContext; }
    [[nodiscard]] int                            totalTicks() const noexcept { return mTotalTicks; }
    [[nodiscard]] int                            currentTick() const noexcept { return mCurrentTick; }
    [[nodiscard]] int  chunkCount() const noexcept { return static_cast<int>(mChunks.size()); }
    [[nodiscard]] int  currentChunkIndex() const noexcept { return mCurrentChunkIndex; }
    [[nodiscard]] bool hasPendingChunkBoundary() const noexcept;
    [[nodiscard]] std::vector<PlaybackSnapshotContext> const& snapshotContexts() const noexcept {
        return mSnapshotContexts;
    }

    void                   setUnknownFramePolicy(UnknownFramePolicy policy) noexcept;
    [[nodiscard]] uint32_t takeDroppedUnknownFrames() noexcept;

    [[nodiscard]] bool
    loadChunkSnapshot(int chunkIndex, ReplaySnapshotBatch& outSnapshot, std::string* error = nullptr);

    [[nodiscard]] bool loadChunkSnapshot(
        int                             chunkIndex,
        std::vector<ReplayPacketEvent>& outPackets,
        PlaybackSnapshotContext*        outCtx = nullptr,
        std::string*                    error  = nullptr
    );

    [[nodiscard]] bool readNextTick(ReplayTickBatch& outBatch, bool& reachedEnd, std::string* error = nullptr);

    // True when the open chunk's timeline is consumed and no later chunk remains. Mirrors the PC session's
    // reader index past the last reader.
    [[nodiscard]] bool readersExhausted() const noexcept;

    [[nodiscard]] std::optional<int> nextForcedSnapshotChunk() const noexcept;

    [[nodiscard]] std::vector<int> scanDimensionTransitionTicks(std::string* error = nullptr);

    [[nodiscard]] bool seekToTick(
        int                             targetTick,
        std::vector<ReplayPacketEvent>& outSnapshotAndCatchupPackets,
        PlaybackSnapshotContext*        outCtx = nullptr,
        std::string*                    error  = nullptr
    );

private:
    struct ChunkDescriptor {
        std::string name;
        int         startTick{0};
        int         duration{0};
        bool        forcePlaySnapshot{false};
    };

    struct CacheDirectoryState {
        std::vector<std::string> entries;
        int                      nextSliceIndex{0};
        bool                     exhausted{false};
    };

    [[nodiscard]] bool openChunk(int chunkIndex, std::string* error);
    [[nodiscard]] bool resolveCacheEntry(
        char const*          primaryDir,
        char const*          fallbackDir,
        CacheDirectoryState& primary,
        CacheDirectoryState* fallback,
        int32_t              cacheIndex,
        std::string&         outPayload,
        std::string*         error
    );
    [[nodiscard]] bool
    loadNextCacheSlice(char const* directoryName, CacheDirectoryState& state, bool& outNotFound, std::string* error);

    bool                         mIsOpen{false};
    ports::IZipArchive const*    mZip{nullptr};
    std::filesystem::path        mFilePath;
    PlaybackMeta                 mMeta{};
    PlaybackSnapshotContext      mInitialContext{};
    std::vector<ChunkDescriptor>         mChunks;
    std::vector<PlaybackSnapshotContext> mSnapshotContexts;
    int                                  mCurrentChunkIndex{-1};
    int                                  mCurrentTick{0};
    int                                  mTotalTicks{0};
    PlaybackChunkReader                  mChunkReader;
    UnknownFramePolicy                   mUnknownFramePolicy{UnknownFramePolicy::DropAndCount};
    uint32_t                             mDroppedUnknownFrames{0};
    CacheDirectoryState                  mLevelChunkCache;
    CacheDirectoryState                  mSubChunkCache;
};

} // namespace playback::core::format
