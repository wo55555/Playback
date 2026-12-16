#pragma once

#include "playback/ports/NativeRecordingPorts.h"

#include "mc/world/level/ChunkPos.h"

#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

class Block;
class Dimension;
class LevelChunk;
class LevelChunkPacket;
class SaveContext;
class SubChunkPacket;

namespace playback::platform::windows::recording {

class WindowsNativeTerrainCapture final : public ports::INativeTerrainCapture {
public:
    // The runner must join all workers before returning to the engine thread.
    using ParallelRunner = std::function<void(std::size_t helpers, std::function<void()> const& work)>;

    explicit WindowsNativeTerrainCapture(ParallelRunner parallelRunner = {});
    void setParallelRunner(ParallelRunner parallelRunner);

    [[nodiscard]] static std::string encodePersistentColumnFromPackets(
        ChunkPos const&         pos,
        int32_t                 dimensionId,
        int                     minimumSubChunkY,
        LevelChunkPacket const& levelPacket,
        SubChunkPacket const&   subChunkPacket
    );

    [[nodiscard]] ports::TerrainCaptureResult handleBlobDependentTerrainPacket(
        uint16_t               packetId,
        std::string_view       payload,
        std::optional<int32_t> stagedDimensionId
    ) override;
    void drainReconstructedTerrain(
        std::vector<core::format::SerializedPacket>& packets,
        std::vector<std::string>&                    persistentChunks
    ) override;
    void beginDimensionTransitionStaging(int32_t targetDimensionId) override;
    void abortDimensionTransitionStaging() override;
    void commitDimensionTransition(int32_t confirmedDimensionId) override;
    void clear() override;

    void trackPendingPortableChunk(int32_t dimensionId, ChunkPos const& pos);
    void erasePendingPortableChunk(int32_t dimensionId, ChunkPos const& pos);
    void recordCompletedChunk(ChunkPos const& pos, Dimension const& dimension);
    void onDimensionChanged(int32_t oldDimensionId);

private:
    struct DeferredCompletedChunk {
        ChunkPos                    pos;
        int32_t                     dimensionId;
        int                         minimumSubChunkY;
        std::shared_ptr<LevelChunk> chunk;
    };

    static bool serializeDeferredCompletedChunk(
        DeferredCompletedChunk const& job,
        Block const&                  air,
        SaveContext const&            saveContext,
        std::string&                  levelChunkPayload,
        std::string&                  subChunkPayload,
        std::string&                  persistentChunkPayload
    );
    void clearStagingLocked();

    std::mutex                                                mMutex;
    ParallelRunner                                            mParallelRunner;
    std::unordered_map<int32_t, std::unordered_set<ChunkPos>> mPendingPortableChunks;
    std::vector<DeferredCompletedChunk>                       mDeferredCompletedChunks;
    std::vector<std::string>                                  mCommittedPersistentChunks;
    std::optional<int32_t>                                    mStagedDimensionId;
    std::vector<DeferredCompletedChunk>                       mStagedDeferredChunks;
    std::vector<std::string>                                  mStagedPersistentChunks;
};

} // namespace playback::platform::windows::recording
