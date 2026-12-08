#pragma once

#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/format/PlaybackMeta.h"
#include "playback/ports/ZipArchive.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace playback::core::format {

struct PlaybackArchiveWriteOptions {
    std::string displayName;
    std::string gameVersion;
    uint32_t    protocolVersion{0};
    int         storageVersion{0};
    int         ticksPerChunk{6000};
};

class PlaybackArchiveWriter {
public:
    PlaybackArchiveWriter()                                        = default;
    ~PlaybackArchiveWriter()                                       = default;
    PlaybackArchiveWriter(PlaybackArchiveWriter const&)            = default;
    PlaybackArchiveWriter& operator=(PlaybackArchiveWriter const&) = default;
    PlaybackArchiveWriter(PlaybackArchiveWriter&&)                 = default;
    PlaybackArchiveWriter& operator=(PlaybackArchiveWriter&&)      = default;

    void begin(PlaybackArchiveWriteOptions options, PlaybackSnapshotContext const& initialContext);

    void recordPacket(uint16_t packetId, std::string payload);
    void recordSnapshotPacket(uint16_t packetId, std::string payload);
    void recordCreateLocalPlayer(std::string addPlayerPayload);
    void updateSnapshotLocalPlayerPayload(std::string addPlayerPayload);
    void recordMoveEntities(std::span<EntityMoveSample const> samples);
    void updatePlayerPose(
        float x,
        float y,
        float z,
        float yaw,
        float pitch,
        float fov,
        float camOffsetX = 0.0f,
        float camOffsetY = 0.0f,
        float camOffsetZ = 0.0f
    );
    void recordTick();
    void setThumbnailPng(std::vector<uint8_t> pngBytes);

    [[nodiscard]] bool
    finishAndSave(ports::IZipArchive& zip, std::filesystem::path const& outputPath, std::string* error = nullptr);

    [[nodiscard]] bool        isActive() const noexcept { return mActive; }
    [[nodiscard]] int         totalTicks() const noexcept { return mTotalTicks; }
    [[nodiscard]] std::size_t recordedPacketCount() const noexcept { return mRecordedPacketCount; }
    [[nodiscard]] std::size_t levelChunkCacheCount() const noexcept { return mLevelChunkCacheCount; }
    [[nodiscard]] std::size_t subChunkCacheCount() const noexcept { return mSubChunkCacheCount; }

private:
    struct FinalizedChunk {
        std::string bytes;
        int         duration{0};
    };

    struct EmittedCameraState {
        float offsetX{0.0f};
        float offsetY{0.0f};
        float offsetZ{0.0f};
        float fov{70.0f};
        float viewX{0.0f};
        float viewY{0.0f};
        float viewZ{0.0f};
        float viewYaw{0.0f};
        float viewPitch{0.0f};
        bool  operator==(EmittedCameraState const&) const = default;
    };

    void    ensureChunkStarted();
    void    finalizeCurrentChunk();
    int32_t deduplicateChunkPayload(uint16_t packetId, std::string payload);
    void    trackActiveLevelChunk(int32_t cacheIndex);
    void    trackActiveSubChunk(int32_t cacheIndex);
    void    trackSnapshotGamePacket(uint16_t packetId, std::string payload);

    bool                                               mActive{false};
    bool                                               mHasOpenChunk{false};
    bool                                               mHasEmittedCameraInChunk{false};
    PlaybackArchiveWriteOptions                        mOptions{};
    PlaybackSnapshotContext                            mLatestContext{};
    EmittedCameraState                                 mLastEmittedCamera{};
    PlaybackChunkWriter                                mChunkWriter;
    std::vector<SerializedPacket>                      mConfigPackets;
    std::unordered_map<uint16_t, size_t>               mConfigPacketIndices;
    std::vector<SerializedPacket>                      mSnapshotGamePackets;
    std::string                                        mLocalPlayerPayload;
    std::vector<std::string>                           mChunkCache;
    std::vector<uint16_t>                              mChunkCachePacketIds;
    std::unordered_map<uint64_t, std::vector<int32_t>> mChunkHashToIndices;
    std::size_t                                        mLevelChunkCacheCount{0};
    std::size_t                                        mSubChunkCacheCount{0};
    std::vector<int32_t>                               mActiveLevelChunkIndices;
    std::unordered_set<int32_t>                        mActiveLevelChunkSet;
    std::vector<int32_t>                               mActiveSubChunkIndices;
    std::unordered_set<int32_t>                        mActiveSubChunkSet;
    std::vector<FinalizedChunk>                        mFinalizedChunks;
    std::vector<uint8_t>                               mThumbnailPng;
    int                                                mCurrentChunkTicks{0};
    int                                                mTotalTicks{0};
    std::size_t                                        mRecordedPacketCount{0};
};

} // namespace playback::core::format
