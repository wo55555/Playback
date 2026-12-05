#pragma once

#include "playback/integration/ModDataCodec.h"

#include "mc/deps/core/utility/BinaryStream.h"

#include <atomic>
#include <concepts>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

class Packet;

namespace playback::action {
struct Action;
}
namespace playback::replay {
class ReplaySession;
}

namespace playback::io {
using playback::action::Action;
using playback::replay::ReplaySession;
class CachedChunkPacket;

static constexpr int32_t MAGIC_NUMBER     = 0x4C4C5042; // "LLPB" refer levilamina playback
static constexpr int32_t CHUNK_CACHE_SIZE = 10000;

struct PlaybackSerializedGamePacket {
    int32_t     mPacketId;
    std::string mPayload;
};

struct PlaybackSnapshotContext {
    static constexpr int32_t FormatVersion = 1;

    int32_t dimensionId{};
    int32_t dimensionMinHeight{};
    int32_t dimensionMaxHeight{};
    float   x{};
    float   y{};
    float   z{};
    float   yaw{};
    float   pitch{};
    // Camera position minus entity position, and the rendered FOV in degrees, at the snapshot tick.
    float cameraOffsetX{};
    float cameraOffsetY{};
    float cameraOffsetZ{};
    float fov{};
    // Absolute game camera pose, only present while the vanilla camera is detached from the entity (sleeping).
    bool  hasView{};
    float viewX{};
    float viewY{};
    float viewZ{};
    float viewYaw{};
    float viewPitch{};
    // Custom dimensions have ids outside VanillaDimensions, so the name is the only way to resolve them.
    std::string dimensionName;

    bool operator==(PlaybackSnapshotContext const&) const = default;
};

class PlaybackBuffer : public BinaryStream {
public:
    using BinaryStream::BinaryStream;

    [[nodiscard]] uint64_t getWritePointer() const { return mBuffer.size(); }

    void writeAt(uint64_t pos, void const* data, size_t size) {
        if (pos + size > mBuffer.size()) {
            mBuffer.resize(pos + size);
        }
        std::memcpy(mBuffer.data() + pos, data, size);
    }

    template <std::integral T>
    void writeAt(uint64_t pos, T value) {
        writeAt(pos, &value, sizeof(T));
    }

    void clear() {
        mBuffer.clear();
        mReadPointer = 0;
    }

    void resetFromSlice(char const* ptr, size_t size) {
        if (size == 0) {
            mBuffer.clear();
        } else {
            mBuffer.assign(ptr, size);
        }
        mView          = mBuffer;
        mReadPointer   = 0;
        mHasOverflowed = false;
    }
};

void writeSnapshotContext(PlaybackBuffer& buffer, PlaybackSnapshotContext const& context);

[[nodiscard]] PlaybackSnapshotContext readSnapshotContext(PlaybackBuffer& buffer);

class ReplayWriter {
private:
    enum State { STATE_EMPTY, STATE_WRITING_SNAPSHOT, STATE_WRITING_DATA };

    State mState = STATE_EMPTY;

    int32_t mSnapshotSizePos = -1;
    int32_t mActionSizePos   = -1;

    Action* mWritingAction = nullptr;

    std::unordered_map<std::string, int32_t> mActionNameToId;

public:
    ReplayWriter()  = default;
    ~ReplayWriter() = default;

    PlaybackBuffer mStream;

public:
    void writeHeader();

    void startSnapshot();

    void endSnapshot();

    void startAndFinishAction(Action& action);

    void startAction(Action& action);

    void finishAction(Action& action);

    std::string popBuffer();
};

class ReplayReader {
private:
    std::string    mBuffer;
    PlaybackBuffer mStream{mBuffer};
    PlaybackBuffer mActionBuffer;
    bool           mActionBufferInUse = false;
    uint32_t       mSnapshotSize      = 0;
    uint64_t       mSnapshotOffset    = 0;
    uint64_t       mActionsOffset     = 0;

    std::string mLastActionName;

    std::unordered_map<int32_t, Action*> mActionMap;

    void dispatchAction(Action& action, ReplaySession& session, uint32_t dataSize);

public:
    explicit ReplayReader(std::string_view data);
    ~ReplayReader() = default;

    ReplayReader(ReplayReader const&)            = delete;
    ReplayReader& operator=(ReplayReader const&) = delete;

    void resetToStart() { mStream.mReadPointer = mActionsOffset; };

    [[nodiscard]] bool hasRemainingActions() const noexcept { return mStream.mReadPointer < mStream.getWritePointer(); }

    [[nodiscard]] PlaybackSnapshotContext readSnapshotContext();

    [[nodiscard]] std::vector<PlaybackSerializedGamePacket>
    readConfigurationPackets(std::optional<int32_t> filterPacketId = std::nullopt);

    [[nodiscard]] std::vector<integration::ModChannelDictEntry> readSnapshotModChannelDict();

    [[nodiscard]] std::vector<int> readDimensionTransitionTickOffsets();

    void handleSnapshot(ReplaySession& replaySession);

    bool handleNextAction(ReplaySession& replaySession);
};

class AsyncReplaySaver {
public:
    using WriteTask  = std::function<void(ReplayWriter&)>;
    using GamePacket = std::variant<std::shared_ptr<Packet>, PlaybackSerializedGamePacket>;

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

private:
    ReplayWriter mReplayWriter;

    std::filesystem::path mRecordPath;

    std::deque<WriteTask>      mQueue;
    mutable std::mutex         mQueueMutex;
    std::condition_variable    mCondition;
    std::thread                mWorkerThread;
    std::atomic<bool>          mRunning{false};
    std::atomic<bool>          mFinished{false};
    bool                       mCancelled = false;
    std::optional<std::string> mError;

    std::unordered_map<uint64_t, std::vector<CachedChunkPacket>> mCachedChunkPackets;
    std::unordered_set<uint64_t>                                 mSavedMemorySounds;
    PlaybackBuffer                                               mChunkCacheOutput;

    int mTotalWrittenChunkPackets = 0;
    int mCurrentChunkCacheIndex   = -1;
    int mWrittenChunkCacheFiles   = 0;

private:
    void workerLoop();

    void recordError(std::string error);

    void flushCurrentChunkCacheFile();

public:
    AsyncReplaySaver();
    ~AsyncReplaySaver();

    AsyncReplaySaver(AsyncReplaySaver const&)            = delete;
    AsyncReplaySaver& operator=(AsyncReplaySaver const&) = delete;

    bool submit(WriteTask task);

    std::filesystem::path finish();

    void cancel();

    [[nodiscard]] bool isRunning() const { return mRunning; }

    // Fixed after construction, so other threads may read it while the saver runs.
    [[nodiscard]] std::filesystem::path const& getRecordPath() const { return mRecordPath; }

    [[nodiscard]] bool hasError() const;

    [[nodiscard]] std::optional<std::string> getError() const;

    bool writeConfigurationPackets(std::vector<PlaybackSerializedGamePacket> packets);

    bool writeGamePackets(std::vector<GamePacket> packets);

    bool writeMemorySounds(std::vector<MemorySoundEvent> sounds);

    bool writeModData(
        std::vector<integration::ModChannelDictEntry> dictEntries,
        std::vector<integration::ModDataEntry>        records
    );

    void writeChunkCacheFile(PlaybackBuffer const& chunkCacheOutput, int index);

    bool writeReplayChunk(std::string chunkName, std::string metadata);
};

} // namespace playback::io
