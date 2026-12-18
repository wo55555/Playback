#include "testing/playback_archive_writer.h"

#include "playback/core/format/ChunkCacheCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/PacketLifecycle.h"
#include "playback/platform/io/LibzipArchive.h"
#include "testing/fakes/fake_zip_archive.h"

#include <uuid.h>
#include <xxhash.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <random>
#include <string>
#include <utility>
#include <vector>

namespace playback::core::format {

namespace {

constexpr int         kDefaultTicksPerChunk          = 6000;
constexpr std::size_t kMaxSnapshotPlayerPacketsPerId = 128u;

void setWriterError(std::string* error, std::string message) {
    if (error != nullptr) {
        *error = std::move(message);
    }
}

std::string generateReplayUuid() {
    std::random_device rd;
    std::mt19937       generator(rd());
    auto const         id = uuids::uuid_random_generator(generator)();
    return uuids::to_string(id);
}

bool appendCompressedCacheSlices(
    std::vector<std::string> const&    cache,
    char const*                        directoryName,
    std::vector<ports::ZipWriteEntry>& entries,
    std::string*                       error
) {
    for (std::size_t offset = 0, sliceIndex = 0; offset < cache.size(); offset += kChunkCacheSize, ++sliceIndex) {
        std::size_t const        end = std::min(offset + kChunkCacheSize, cache.size());
        std::vector<std::string> slice(
            cache.begin() + static_cast<std::ptrdiff_t>(offset),
            cache.begin() + static_cast<std::ptrdiff_t>(end)
        );
        std::string compressed;
        if (!encodeChunkCache(slice, compressed)) {
            setWriterError(
                error,
                std::string("PlaybackArchiveWriter: failed to compress ") + directoryName + "/"
                    + std::to_string(sliceIndex) + ".bin"
            );
            return false;
        }
        ports::ZipWriteEntry entry;
        entry.name = std::string(directoryName) + "/" + std::to_string(sliceIndex) + ".bin";
        entry.data.assign(
            reinterpret_cast<uint8_t const*>(compressed.data()),
            reinterpret_cast<uint8_t const*>(compressed.data() + compressed.size())
        );
        entries.push_back(std::move(entry));
    }
    return true;
}

std::vector<uint8_t> toByteVector(std::string_view text) {
    return std::vector<uint8_t>(
        reinterpret_cast<uint8_t const*>(text.data()),
        reinterpret_cast<uint8_t const*>(text.data() + text.size())
    );
}

} // namespace

void PlaybackArchiveWriter::begin(PlaybackArchiveWriteOptions options, PlaybackSnapshotContext const& initialContext) {
    mOptions = std::move(options);
    if (mOptions.ticksPerChunk <= 0) {
        mOptions.ticksPerChunk = kDefaultTicksPerChunk;
    }

    mLatestContext           = initialContext;
    mLastEmittedCamera       = {};
    mActive                  = true;
    mHasOpenChunk            = false;
    mHasEmittedCameraInChunk = false;
    mConfigPackets.clear();
    mConfigPacketIndices.clear();
    mSnapshotGamePackets.clear();
    mLocalPlayerPayload.clear();
    mChunkCache.clear();
    mChunkCachePacketIds.clear();
    mChunkHashToIndices.clear();
    mLevelChunkCacheCount = 0;
    mSubChunkCacheCount   = 0;
    mActiveLevelChunkIndices.clear();
    mActiveLevelChunkSet.clear();
    mActiveSubChunkIndices.clear();
    mActiveSubChunkSet.clear();
    mFinalizedChunks.clear();
    mThumbnailPng.clear();
    mCurrentChunkTicks   = 0;
    mTotalTicks          = 0;
    mRecordedPacketCount = 0;
}

void PlaybackArchiveWriter::recordPacket(uint16_t packetId, std::string payload) {
    if (!mActive) {
        return;
    }

    auto const semantics = packet::describePacketLifecycle(packetId);
    if (semantics.lifecycle == packet::PacketLifecycle::Ignore) {
        return;
    }

    ++mRecordedPacketCount;

    if (semantics.isConfiguration()) {
        if (semantics.startsConfigurationEpoch) {
            mConfigPackets.clear();
            mConfigPacketIndices.clear();
        }
        if (semantics.supersedes) {
            uint16_t const supersededId = *semantics.supersedes;
            std::erase_if(mConfigPackets, [supersededId](SerializedPacket const& entry) {
                return entry.packetId == supersededId;
            });
            mConfigPacketIndices.clear();
            for (std::size_t idx = 0; idx < mConfigPackets.size(); ++idx) {
                mConfigPacketIndices.insert_or_assign(mConfigPackets[idx].packetId, idx);
            }
        }

        if (auto const existing = mConfigPacketIndices.find(packetId); existing != mConfigPacketIndices.end()) {
            auto& cached = mConfigPackets[existing->second];
            if (cached.payload != payload) {
                if (semantics.keepsSequence()) {
                    mConfigPacketIndices.insert_or_assign(packetId, mConfigPackets.size());
                    mConfigPackets.push_back(SerializedPacket{packetId, payload});
                } else {
                    cached.payload = payload;
                }
            }
        } else {
            mConfigPacketIndices.emplace(packetId, mConfigPackets.size());
            mConfigPackets.push_back(SerializedPacket{packetId, payload});
        }

        if (mHasOpenChunk && semantics.lifecycle != packet::PacketLifecycle::PreWorldHandshake) {
            mChunkWriter.writeGamePacket(packetId, payload);
        }
        return;
    }

    if (packetId == protocol::PacketIds::FullChunkData) {
        int32_t const cacheIndex = deduplicateChunkPayload(packetId, std::move(payload));
        trackActiveLevelChunk(cacheIndex);
        if (mHasOpenChunk) {
            mChunkWriter.writeLevelChunkCached(cacheIndex);
        }
        return;
    }

    if (packetId == protocol::PacketIds::SubChunkPacket) {
        int32_t const cacheIndex = deduplicateChunkPayload(packetId, std::move(payload));
        trackActiveSubChunk(cacheIndex);
        if (mHasOpenChunk) {
            mChunkWriter.writeSubChunkCached(cacheIndex);
        }
        return;
    }

    ensureChunkStarted();
    mChunkWriter.writeGamePacket(packetId, payload);
    if (packetId == protocol::PacketIds::SetTime || packetId == protocol::PacketIds::PlayerList
        || packetId == protocol::PacketIds::PlayerSkin) {
        trackSnapshotGamePacket(packetId, std::move(payload));
    }
}

void PlaybackArchiveWriter::recordSnapshotPacket(uint16_t packetId, std::string payload) {
    if (!mActive) {
        return;
    }

    auto const semantics = packet::describePacketLifecycle(packetId);
    if (semantics.lifecycle == packet::PacketLifecycle::Ignore) {
        return;
    }

    if (semantics.isConfiguration() || packetId == protocol::PacketIds::FullChunkData
        || packetId == protocol::PacketIds::SubChunkPacket) {
        recordPacket(packetId, std::move(payload));
        return;
    }

    ++mRecordedPacketCount;
    bool const isLiveSnapshotState = packetId == protocol::PacketIds::SetTime
                                  || packetId == protocol::PacketIds::PlayerList
                                  || packetId == protocol::PacketIds::PlayerSkin;
    if (!mHasOpenChunk) {
        if (isLiveSnapshotState) {
            trackSnapshotGamePacket(packetId, std::move(payload));
        } else {
            mSnapshotGamePackets.push_back(SerializedPacket{packetId, std::move(payload)});
        }
        return;
    }

    mChunkWriter.writeGamePacket(packetId, payload);
    if (isLiveSnapshotState) {
        trackSnapshotGamePacket(packetId, std::move(payload));
    }
}

void PlaybackArchiveWriter::recordCreateLocalPlayer(std::string addPlayerPayload) {
    if (!mActive) {
        return;
    }
    mLocalPlayerPayload = std::move(addPlayerPayload);
    if (mHasOpenChunk && !mLocalPlayerPayload.empty()) {
        mChunkWriter.writeCreateLocalPlayer(mLocalPlayerPayload);
    }
}

void PlaybackArchiveWriter::updateSnapshotLocalPlayerPayload(std::string addPlayerPayload) {
    if (!mActive || addPlayerPayload.empty()) {
        return;
    }
    mLocalPlayerPayload = std::move(addPlayerPayload);
}

void PlaybackArchiveWriter::recordMoveEntities(std::span<EntityMoveSample const> samples) {
    if (!mActive || samples.empty()) {
        return;
    }
    ensureChunkStarted();
    mChunkWriter.writeMoveEntities(samples);
}

void PlaybackArchiveWriter::updatePlayerPose(
    float x,
    float y,
    float z,
    float yaw,
    float pitch,
    float fov,
    float camOffsetX,
    float camOffsetY,
    float camOffsetZ
) {
    if (!mActive) {
        return;
    }

    mLatestContext.x             = x;
    mLatestContext.y             = y;
    mLatestContext.z             = z;
    mLatestContext.yaw           = yaw;
    mLatestContext.pitch         = pitch;
    mLatestContext.fov           = fov;
    mLatestContext.cameraOffsetX = camOffsetX;
    mLatestContext.cameraOffsetY = camOffsetY;
    mLatestContext.cameraOffsetZ = camOffsetZ;

    EmittedCameraState const nextState{
        .offsetX   = camOffsetX,
        .offsetY   = camOffsetY,
        .offsetZ   = camOffsetZ,
        .fov       = fov,
        .viewX     = x,
        .viewY     = y,
        .viewZ     = z,
        .viewYaw   = yaw,
        .viewPitch = pitch,
    };
    if (mHasOpenChunk && (!mHasEmittedCameraInChunk || mLastEmittedCamera != nextState)) {
        mChunkWriter.writeLocalCameraOffset(camOffsetX, camOffsetY, camOffsetZ, fov, true, x, y, z, yaw, pitch);
        mLastEmittedCamera       = nextState;
        mHasEmittedCameraInChunk = true;
    }
}

void PlaybackArchiveWriter::recordTick() {
    if (!mActive) {
        return;
    }
    ensureChunkStarted();
    mChunkWriter.writeNextTick();
    ++mTotalTicks;
    ++mCurrentChunkTicks;
    if (mCurrentChunkTicks >= mOptions.ticksPerChunk) {
        finalizeCurrentChunk();
    }
}

void PlaybackArchiveWriter::setThumbnailPng(std::vector<uint8_t> pngBytes) { mThumbnailPng = std::move(pngBytes); }

bool PlaybackArchiveWriter::finishAndSave(
    ports::IZipArchive&          zip,
    std::filesystem::path const& outputPath,
    std::string*                 error
) {
    if (!mActive) {
        setWriterError(error, "PlaybackArchiveWriter: finishAndSave() called when writer is not active");
        return false;
    }

    if (mHasOpenChunk || mFinalizedChunks.empty()) {
        ensureChunkStarted();
        finalizeCurrentChunk();
    }

    std::vector<ports::ZipWriteEntry> entries;
    entries.reserve(mFinalizedChunks.size() + 4);

    PlaybackMeta meta;
    meta.schemaVersion   = PlaybackMeta::SchemaVersion;
    meta.replayUuid      = generateReplayUuid();
    meta.name            = mOptions.displayName.empty() ? "Unnamed" : mOptions.displayName;
    meta.worldName       = mOptions.displayName;
    meta.totalTicks      = mTotalTicks;
    meta.gameVersion     = mOptions.gameVersion;
    meta.protocolVersion = static_cast<int>(mOptions.protocolVersion);
    meta.storageVersion  = mOptions.storageVersion;

    for (std::size_t idx = 0; idx < mFinalizedChunks.size(); ++idx) {
        std::string chunkName = "chunk_" + std::to_string(idx) + ".bin";
        meta.chunks.insert_or_assign(chunkName, PlaybackChunkMeta{mFinalizedChunks[idx].duration, false});
        entries.push_back(ports::ZipWriteEntry{std::move(chunkName), toByteVector(mFinalizedChunks[idx].bytes)});
    }

    if (!appendCompressedCacheSlices(mChunkCache, "level_chunk_caches", entries, error)) {
        return false;
    }

    std::string const metaJson = meta.toJson();
    entries.push_back(ports::ZipWriteEntry{"metadata.json", toByteVector(metaJson)});
    if (!mThumbnailPng.empty()) {
        entries.push_back(ports::ZipWriteEntry{"icon.png", mThumbnailPng});
    }

    std::string writeError;
    bool        saved = false;
    if (auto* fake = dynamic_cast<testing::fakes::FakeZipArchive*>(&zip)) {
        saved = fake->writeArchive(outputPath, entries, writeError);
    } else if (auto* libzip = dynamic_cast<platform::io::LibzipArchive*>(&zip)) {
        saved = libzip->writeArchive(outputPath, entries, writeError);
    } else {
        writeError = "PlaybackArchiveWriter: unsupported ZIP backend";
    }
    if (!saved) {
        setWriterError(
            error,
            writeError.empty() ? "PlaybackArchiveWriter: failed to write ZIP archive" : std::move(writeError)
        );
        return false;
    }

    mActive = false;
    return true;
}

void PlaybackArchiveWriter::ensureChunkStarted() {
    if (mHasOpenChunk) {
        return;
    }

    mChunkWriter.writeHeader();
    mChunkWriter.startSnapshot();
    mChunkWriter.writeSnapshotContext(mLatestContext);
    for (auto const& configPacket : mConfigPackets) {
        mChunkWriter.writeConfigurationPacket(configPacket);
    }
    for (int32_t const cacheIndex : mActiveLevelChunkIndices) {
        mChunkWriter.writeLevelChunkCached(cacheIndex);
    }
    for (int32_t const cacheIndex : mActiveSubChunkIndices) {
        mChunkWriter.writeSubChunkCached(cacheIndex);
    }
    for (auto const& snapshotPacket : mSnapshotGamePackets) {
        mChunkWriter.writeGamePacket(snapshotPacket.packetId, snapshotPacket.payload);
    }
    if (!mLocalPlayerPayload.empty()) {
        mChunkWriter.writeCreateLocalPlayer(mLocalPlayerPayload);
    }
    mChunkWriter.endSnapshot();

    mHasOpenChunk            = true;
    mHasEmittedCameraInChunk = false;
    mCurrentChunkTicks       = 0;
}

void PlaybackArchiveWriter::finalizeCurrentChunk() {
    if (!mHasOpenChunk) {
        return;
    }
    std::string bytes = mChunkWriter.popBuffer();
    mFinalizedChunks.push_back(FinalizedChunk{std::move(bytes), mCurrentChunkTicks});
    mHasOpenChunk            = false;
    mHasEmittedCameraInChunk = false;
    mCurrentChunkTicks       = 0;
}

int32_t PlaybackArchiveWriter::deduplicateChunkPayload(uint16_t packetId, std::string payload) {
    uint64_t const hash = XXH3_64bits_withSeed(payload.data(), payload.size(), static_cast<XXH64_hash_t>(packetId));
    if (auto const it = mChunkHashToIndices.find(hash); it != mChunkHashToIndices.end()) {
        for (int32_t const existingIndex : it->second) {
            auto const idx = static_cast<std::size_t>(existingIndex);
            if (idx < mChunkCache.size() && mChunkCachePacketIds[idx] == packetId && mChunkCache[idx] == payload) {
                return existingIndex;
            }
        }
    }

    int32_t const newIndex = static_cast<int32_t>(mChunkCache.size());
    mChunkCache.push_back(std::move(payload));
    mChunkCachePacketIds.push_back(packetId);
    mChunkHashToIndices[hash].push_back(newIndex);
    if (packetId == protocol::PacketIds::FullChunkData) {
        ++mLevelChunkCacheCount;
    } else if (packetId == protocol::PacketIds::SubChunkPacket) {
        ++mSubChunkCacheCount;
    }
    return newIndex;
}

void PlaybackArchiveWriter::trackActiveLevelChunk(int32_t cacheIndex) {
    if (mActiveLevelChunkSet.insert(cacheIndex).second) {
        mActiveLevelChunkIndices.push_back(cacheIndex);
    }
}

void PlaybackArchiveWriter::trackActiveSubChunk(int32_t cacheIndex) {
    if (mActiveSubChunkSet.insert(cacheIndex).second) {
        mActiveSubChunkIndices.push_back(cacheIndex);
    }
}

void PlaybackArchiveWriter::trackSnapshotGamePacket(uint16_t packetId, std::string payload) {
    if (packetId == protocol::PacketIds::SetTime) {
        for (auto& existing : mSnapshotGamePackets) {
            if (existing.packetId == protocol::PacketIds::SetTime) {
                existing.payload = std::move(payload);
                return;
            }
        }
        mSnapshotGamePackets.push_back(SerializedPacket{packetId, std::move(payload)});
        return;
    }

    if (packetId == protocol::PacketIds::PlayerList || packetId == protocol::PacketIds::PlayerSkin) {
        std::size_t count = 0;
        for (auto const& existing : mSnapshotGamePackets) {
            if (existing.packetId == packetId) {
                ++count;
            }
        }
        while (count >= kMaxSnapshotPlayerPacketsPerId) {
            auto const it = std::find_if(
                mSnapshotGamePackets.begin(),
                mSnapshotGamePackets.end(),
                [packetId](SerializedPacket const& entry) { return entry.packetId == packetId; }
            );
            if (it == mSnapshotGamePackets.end()) {
                break;
            }
            mSnapshotGamePackets.erase(it);
            --count;
        }
        mSnapshotGamePackets.push_back(SerializedPacket{packetId, std::move(payload)});
        return;
    }

    mSnapshotGamePackets.push_back(SerializedPacket{packetId, std::move(payload)});
}

} // namespace playback::core::format
