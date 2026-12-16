#pragma once

#include "playback/core/format/ChunkCacheCodec.h"
#include "playback/core/format/ModDataCodec.h"
#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/format/PlaybackChunkCodec.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace playback::core::format {

inline constexpr int32_t kAsyncChunkCacheSliceSize  = 10000;
inline constexpr int32_t kPersistentChunkCacheKeyId = -11;

class AsyncArchiveWriter {
public:
    using WriteTask = std::function<void(PlaybackChunkWriter&)>;

    struct MemorySoundEvent {
        uint64_t    contentHash{};
        std::string soundName;
        bool        is3D{};
        float       minDistance{};
        float       maxDistance{};
        float       volume{};
        float       pitch{};
        bool        useLegacyMaxDistance{};
        bool        isTTS{};
        std::string blob;
    };

    explicit AsyncArchiveWriter(
        std::filesystem::path stagingDirOverride = {},
        size_t                maxShardRawBytes   = kMaxCacheShardRawBytes
    );
    ~AsyncArchiveWriter();

    AsyncArchiveWriter(AsyncArchiveWriter const&)            = delete;
    AsyncArchiveWriter& operator=(AsyncArchiveWriter const&) = delete;
    AsyncArchiveWriter(AsyncArchiveWriter&&)                 = delete;
    AsyncArchiveWriter& operator=(AsyncArchiveWriter&&)      = delete;

    bool                  submit(WriteTask task);
    std::filesystem::path finish();
    // Only explicit cancellation discards staging, including after a failed finish().
    void                  cancel();

    [[nodiscard]] bool                         isRunning() const { return mRunning.load(); }
    [[nodiscard]] std::filesystem::path const& recordPath() const { return mRecordPath; }
    [[nodiscard]] bool                         hasError() const;
    [[nodiscard]] std::optional<std::string>   error() const;

    bool writeConfigurationPackets(std::vector<SerializedPacket> packets);
    bool writeGamePackets(std::vector<SerializedPacket> packets);
    bool writeMemorySounds(std::vector<MemorySoundEvent> sounds);
    bool writeModData(std::vector<ModChannelDictEntry> dictEntries, std::vector<ModDataEntry> records);
    bool writePersistentChunks(std::vector<std::string> persistentChunks);
    bool writePersistentBlockUpdates(PersistentBlockUpdates updates);
    bool writePersistentItemUpdates(PersistentItemUpdates updates);
    bool writeReplayChunk(std::string chunkName, std::string metadataJson);

private:
    struct CachedChunkKey {
        int32_t  cacheKeyId{0};
        uint32_t payloadSize{0};
        uint64_t high64{0};
        int32_t  index{-1};
    };

    struct ChunkHasher;

    void    workerLoop();
    void    stopWorker(bool drainQueue);
    void    recordError(std::string errorMessage);
    int32_t cacheChunkPayload(int32_t cacheKeyId, std::string_view payload);
    void    flushCurrentChunkCacheFile();
    void    writeChunkCacheFile(PlaybackBuffer const& chunkCacheOutput, int32_t sliceIndex);

    PlaybackChunkWriter mWriter;

    std::filesystem::path mRecordPath;

    std::deque<WriteTask>      mQueue;
    mutable std::mutex         mQueueMutex;
    std::condition_variable    mCondition;
    std::thread                mWorkerThread;
    std::atomic<bool>          mRunning{false};
    std::atomic<bool>          mFinished{false};
    bool                       mCancelled{false};
    std::optional<std::string> mError;

    std::unique_ptr<ChunkHasher>                              mChunkHasher;
    std::unordered_map<uint64_t, std::vector<CachedChunkKey>> mCachedChunkKeys;
    PlaybackBuffer                                            mChunkCacheOutput;

    int32_t      mTotalWrittenChunkPackets{0};
    size_t const mMaxShardRawBytes;
    int32_t      mCurrentShardEntries{0};
    int32_t      mWrittenChunkCacheFiles{0};

    std::unordered_set<uint64_t> mSavedMemorySounds;
};

} // namespace playback::core::format
