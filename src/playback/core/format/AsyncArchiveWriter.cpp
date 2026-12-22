#include "playback/core/format/AsyncArchiveWriter.h"

#include "playback/core/format/ActionRegistry.h"
#include "playback/core/format/PlaybackArchiveLimits.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/utils/PathUtils.h"

#include <snappy.h>
#include <uuid.h>
#include <xxhash.h>

#include <algorithm>
#include <format>
#include <fstream>
#include <ios>
#include <limits>
#include <random>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace playback::core::format {

namespace {

std::filesystem::path createRecordPath() {
    static std::random_device randomDevice;
    static std::mt19937       generator(randomDevice());
    static std::mutex         rngMutex;

    std::lock_guard<std::mutex> lock(rngMutex);
    auto const                  id = uuids::uuid_random_generator(generator)();
    return utils::PathUtils::createTemp(uuids::to_string(id));
}

} // namespace

struct AsyncArchiveWriter::ChunkHasher {
    XXH3_state_t* state{nullptr};

    ChunkHasher() : state(XXH3_createState()) {
        if (state == nullptr) {
            throw std::runtime_error("Failed to allocate XXH3 state");
        }
    }

    ~ChunkHasher() {
        if (state != nullptr) {
            XXH3_freeState(state);
        }
    }

    ChunkHasher(ChunkHasher const&)            = delete;
    ChunkHasher& operator=(ChunkHasher const&) = delete;

    [[nodiscard]] XXH128_hash_t hash(int32_t cacheKeyId, std::string_view payload) const {
        if (XXH3_128bits_reset(state) != XXH_OK) {
            throw std::runtime_error("Failed to reset XXH3 state");
        }
        uint32_t const keyRaw      = static_cast<uint32_t>(cacheKeyId);
        uint8_t const  keyBytes[4] = {
            static_cast<uint8_t>(keyRaw & 0xFFu),
            static_cast<uint8_t>((keyRaw >> 8) & 0xFFu),
            static_cast<uint8_t>((keyRaw >> 16) & 0xFFu),
            static_cast<uint8_t>((keyRaw >> 24) & 0xFFu),
        };
        if (XXH3_128bits_update(state, keyBytes, sizeof(keyBytes)) != XXH_OK) {
            throw std::runtime_error("Failed to hash chunk cache key");
        }
        if (!payload.empty() && XXH3_128bits_update(state, payload.data(), payload.size()) != XXH_OK) {
            throw std::runtime_error("Failed to hash chunk cache payload");
        }
        return XXH3_128bits_digest(state);
    }
};

AsyncArchiveWriter::AsyncArchiveWriter(std::filesystem::path stagingDirOverride, size_t maxShardRawBytes)
: mMaxShardRawBytes(std::min(maxShardRawBytes, kMaxCacheShardRawBytes)) {
    try {
        if (stagingDirOverride.empty()) {
            mRecordPath = createRecordPath();
        } else {
            std::error_code ec;
            std::filesystem::create_directories(stagingDirOverride, ec);
            if (ec) {
                throw std::runtime_error(
                    "Failed to create staging directory " + stagingDirOverride.string() + ": " + ec.message()
                );
            }
            mRecordPath = std::move(stagingDirOverride);
        }

        mChunkHasher = std::make_unique<ChunkHasher>();
        mWriter.writeHeader();

        mRunning      = true;
        mFinished     = false;
        mWorkerThread = std::thread(&AsyncArchiveWriter::workerLoop, this);
    } catch (std::exception const& exception) {
        recordError("Failed to initialize async archive writer: " + std::string(exception.what()));
        mFinished = true;
    } catch (...) {
        recordError("Failed to initialize async archive writer: unknown error");
        mFinished = true;
    }
}

AsyncArchiveWriter::~AsyncArchiveWriter() { stopWorker(false); }

void AsyncArchiveWriter::workerLoop() {
    try {
        while (true) {
            WriteTask task;

            {
                std::unique_lock<std::mutex> lock(mQueueMutex);
                mCondition.wait(lock, [this] { return !mQueue.empty() || !mRunning.load(); });

                if (!mRunning.load() && mQueue.empty()) {
                    break;
                }

                if (!mQueue.empty()) {
                    task = std::move(mQueue.front());
                    mQueue.pop_front();
                }
            }

            if (task) {
                task(mWriter);
            }
        }
    } catch (std::exception const& exception) {
        recordError("Async archive worker failed: " + std::string(exception.what()));
    } catch (...) {
        recordError("Async archive worker failed: unknown error");
    }

    // A failed task can leave complete entries in the current shard. Preserve the first error.
    try {
        bool shouldFlush = false;
        {
            std::lock_guard<std::mutex> lock(mQueueMutex);
            shouldFlush = !mCancelled;
        }
        if (shouldFlush) {
            flushCurrentChunkCacheFile();
        }
    } catch (std::exception const& exception) {
        recordError("Failed to flush chunk cache: " + std::string(exception.what()));
    } catch (...) {
        recordError("Failed to flush chunk cache: unknown error");
    }

    mFinished = true;
}

void AsyncArchiveWriter::recordError(std::string errorMessage) {
    {
        std::lock_guard<std::mutex> lock(mQueueMutex);
        if (!mError.has_value()) {
            mError = std::move(errorMessage);
        }
        mRunning = false;
        mQueue.clear();
    }
    mCondition.notify_all();
}

bool AsyncArchiveWriter::submit(WriteTask task) {
    if (!task) {
        return false;
    }

    std::string errorMessage;
    try {
        std::lock_guard<std::mutex> lock(mQueueMutex);
        if (!mRunning.load() || mCancelled || mError.has_value()) {
            return false;
        }
        mQueue.push_back(std::move(task));
    } catch (std::exception const& exception) {
        errorMessage = "Failed to queue archive write: " + std::string(exception.what());
    } catch (...) {
        errorMessage = "Failed to queue archive write: unknown error";
    }
    if (!errorMessage.empty()) {
        recordError(std::move(errorMessage));
        return false;
    }
    mCondition.notify_one();
    return true;
}

void AsyncArchiveWriter::stopWorker(bool drainQueue) {
    {
        std::lock_guard<std::mutex> lock(mQueueMutex);
        mRunning = false;
        if (!drainQueue) {
            mCancelled = true;
            mQueue.clear();
        }
    }
    mCondition.notify_all();

    if (mWorkerThread.joinable()) {
        mWorkerThread.join();
    }
}

std::filesystem::path AsyncArchiveWriter::finish() {
    stopWorker(true);
    std::lock_guard<std::mutex> lock(mQueueMutex);
    if (mCancelled || mError.has_value() || mRecordPath.empty()) {
        return {};
    }
    return mRecordPath;
}

void AsyncArchiveWriter::cancel() {
    std::filesystem::path recordPath;
    {
        std::lock_guard<std::mutex> lock(mQueueMutex);
        if (mFinished.load() && !mCancelled && !mError.has_value() && !mRunning.load()) {
            return;
        }

        recordPath = mRecordPath;
    }
    stopWorker(false);

    if (!recordPath.empty()) {
        std::error_code ec;
        std::filesystem::remove_all(recordPath, ec);
        if (ec) {
            std::lock_guard<std::mutex> lock(mQueueMutex);
            if (!mError.has_value()) {
                mError = "Failed to remove cancelled archive data " + recordPath.string() + ": " + ec.message();
            }
        } else {
            std::lock_guard<std::mutex> lock(mQueueMutex);
            mRecordPath.clear();
        }
    }
    mFinished = true;
}

bool AsyncArchiveWriter::hasError() const {
    std::lock_guard<std::mutex> lock(mQueueMutex);
    return mError.has_value();
}

std::optional<std::string> AsyncArchiveWriter::error() const {
    std::lock_guard<std::mutex> lock(mQueueMutex);
    return mError;
}

int32_t AsyncArchiveWriter::cacheChunkPayload(int32_t cacheKeyId, std::string_view payload) {
    if (mMaxShardRawBytes < sizeof(uint32_t) || payload.size() > mMaxShardRawBytes - sizeof(uint32_t)) {
        throw std::runtime_error("Chunk cache entry exceeds shard byte limit");
    }

    uint32_t const      payloadSize = static_cast<uint32_t>(payload.size());
    XXH128_hash_t const digest      = mChunkHasher->hash(cacheKeyId, payload);

    std::vector<CachedChunkKey>& bucket = mCachedChunkKeys[digest.low64];
    for (CachedChunkKey const& existing : bucket) {
        if (existing.cacheKeyId == cacheKeyId && existing.payloadSize == payloadSize
            && existing.high64 == digest.high64) {
            return existing.index;
        }
    }

    size_t const entryBytes = sizeof(uint32_t) + payload.size();
    if (mCurrentShardEntries == kAsyncChunkCacheSliceSize
        || mChunkCacheOutput.getWritePointer() > mMaxShardRawBytes - entryBytes) {
        flushCurrentChunkCacheFile();
    }
    if (mTotalWrittenChunkPackets == std::numeric_limits<int32_t>::max()) {
        throw std::runtime_error("Chunk cache index limit exceeded");
    }
    auto const previousSize = mChunkCacheOutput.mBuffer.size();
    try {
        mChunkCacheOutput.writeUnsignedInt(payloadSize);
        mChunkCacheOutput.write(payload.data(), payload.size());
    } catch (...) {
        // Never flush a partial length-prefixed entry during error cleanup.
        mChunkCacheOutput.mBuffer.resize(previousSize);
        mChunkCacheOutput.mView = mChunkCacheOutput.mBuffer;
        throw;
    }
    int32_t const index = mTotalWrittenChunkPackets++;
    ++mCurrentShardEntries;

    bucket.push_back(
        CachedChunkKey{
            .cacheKeyId  = cacheKeyId,
            .payloadSize = payloadSize,
            .high64      = digest.high64,
            .index       = index,
        }
    );

    return index;
}

void AsyncArchiveWriter::flushCurrentChunkCacheFile() {
    if (mCurrentShardEntries == 0) {
        return;
    }

    writeChunkCacheFile(mChunkCacheOutput, mWrittenChunkCacheFiles);
    mChunkCacheOutput.clear();
    mCurrentShardEntries = 0;
}

void AsyncArchiveWriter::writeChunkCacheFile(PlaybackBuffer const& chunkCacheOutput, int32_t sliceIndex) {
    std::error_code ec;
    auto const      levelChunkCachePath = mRecordPath / "level_chunk_caches";
    std::filesystem::create_directories(levelChunkCachePath, ec);
    if (ec) {
        throw std::runtime_error(
            "Failed to create chunk cache directory " + levelChunkCachePath.string() + ": " + ec.message()
        );
    }

    std::string_view const rawView = chunkCacheOutput.view();
    std::string            compressed;
    snappy::Compress(rawView.data(), rawView.size(), &compressed);
    if (compressed.size() > kMaxArchiveChunkOrCacheBytes) {
        throw std::runtime_error("Compressed chunk cache exceeds archive reader file limit");
    }

    auto const    cacheFilePath = levelChunkCachePath / (std::to_string(sliceIndex) + ".bin");
    std::ofstream file(cacheFilePath, std::ios::binary | std::ios::trunc);
    if (!file.is_open()) {
        throw std::runtime_error("Failed to open chunk cache file " + cacheFilePath.string());
    }

    file.write(compressed.data(), static_cast<std::streamsize>(compressed.size()));
    file.flush();
    if (!file) {
        file.close();
        std::filesystem::remove(cacheFilePath, ec);
        throw std::runtime_error("Failed to write chunk cache file " + cacheFilePath.string());
    }

    file.close();
    if (file.fail()) {
        std::filesystem::remove(cacheFilePath, ec);
        throw std::runtime_error("Failed to close chunk cache file " + cacheFilePath.string());
    }

    ++mWrittenChunkCacheFiles;
}

bool AsyncArchiveWriter::writeConfigurationPackets(std::vector<SerializedPacket> packets) {
    try {
        auto sharedPackets = std::make_shared<std::vector<SerializedPacket>>(std::move(packets));

        return submit([packets = std::move(sharedPackets)](PlaybackChunkWriter& writer) {
            for (SerializedPacket const& packet : *packets) {
                writer.writeConfigurationPacket(packet);
            }
        });
    } catch (std::exception const& exception) {
        recordError("Failed to prepare configuration packets for writing: " + std::string(exception.what()));
    } catch (...) {
        recordError("Failed to prepare configuration packets for writing: unknown error");
    }
    return false;
}

bool AsyncArchiveWriter::writeGamePackets(std::vector<SerializedPacket> packets) {
    try {
        auto sharedPackets = std::make_shared<std::vector<SerializedPacket>>(std::move(packets));

        return submit([packets = std::move(sharedPackets), this](PlaybackChunkWriter& writer) {
            for (SerializedPacket const& packet : *packets) {
                // An empty payload is what remains of a packet whose native object was gone. Skipping it writes no
                // action and takes no chunk-cache index, so the packets after it keep their indices.
                if (packet.payload.empty()) {
                    continue;
                }
                if (packet.packetId == protocol::PacketIds::FullChunkData) {
                    int32_t const index = cacheChunkPayload(static_cast<int32_t>(packet.packetId), packet.payload);
                    writer.writeLevelChunkCached(index);
                } else if (packet.packetId == protocol::PacketIds::SubChunkPacket) {
                    int32_t const index = cacheChunkPayload(static_cast<int32_t>(packet.packetId), packet.payload);
                    writer.writeSubChunkCached(index);
                } else {
                    writer.writeGamePacket(packet);
                }
            }
        });
    } catch (std::exception const& exception) {
        recordError("Failed to prepare game packets for writing: " + std::string(exception.what()));
    } catch (...) {
        recordError("Failed to prepare game packets for writing: unknown error");
    }
    return false;
}

bool AsyncArchiveWriter::writeMemorySounds(std::vector<MemorySoundEvent> sounds) {
    try {
        auto sharedSounds = std::make_shared<std::vector<MemorySoundEvent>>(std::move(sounds));

        return submit([sounds = std::move(sharedSounds), this](PlaybackChunkWriter& writer) {
            for (MemorySoundEvent const& sound : *sounds) {
                if (!sound.blob.empty() && mSavedMemorySounds.insert(sound.contentHash).second) {
                    std::error_code ec;
                    auto const      soundsPath = mRecordPath / "sounds";
                    std::filesystem::create_directories(soundsPath, ec);
                    if (ec) {
                        throw std::runtime_error(
                            "Failed to create memory sounds directory " + soundsPath.string() + ": " + ec.message()
                        );
                    }

                    auto const    soundFile = soundsPath / std::format("{:016x}.bin", sound.contentHash);
                    std::ofstream file(soundFile, std::ios::binary | std::ios::trunc);
                    if (!file.is_open()) {
                        throw std::runtime_error("Failed to open memory sound file " + soundFile.string());
                    }
                    file.write(sound.blob.data(), static_cast<std::streamsize>(sound.blob.size()));
                    file.flush();
                    if (!file) {
                        file.close();
                        std::filesystem::remove(soundFile, ec);
                        throw std::runtime_error("Failed to write memory sound file " + soundFile.string());
                    }
                    file.close();
                    if (file.fail()) {
                        std::filesystem::remove(soundFile, ec);
                        throw std::runtime_error("Failed to close memory sound file " + soundFile.string());
                    }
                }

                writer.startAction(core::action::ActionNames::MemorySound);
                PlaybackBuffer& stream = writer.stream();
                stream.writeUnsignedInt64(sound.contentHash);
                stream.writeString(sound.soundName);
                stream.writeBool(sound.is3D);
                stream.writeFloat(sound.minDistance);
                stream.writeFloat(sound.maxDistance);
                stream.writeFloat(sound.volume);
                stream.writeFloat(sound.pitch);
                stream.writeBool(sound.useLegacyMaxDistance);
                stream.writeBool(sound.isTTS);
                writer.finishAction(core::action::ActionNames::MemorySound);
            }
        });
    } catch (std::exception const& exception) {
        recordError("Failed to prepare memory sounds for writing: " + std::string(exception.what()));
    } catch (...) {
        recordError("Failed to prepare memory sounds for writing: unknown error");
    }
    return false;
}

bool AsyncArchiveWriter::writeModData(std::vector<ModChannelDictEntry> dictEntries, std::vector<ModDataEntry> records) {
    if (dictEntries.empty() && records.empty()) {
        return true;
    }

    try {
        auto sharedDict    = std::make_shared<std::vector<ModChannelDictEntry>>(std::move(dictEntries));
        auto sharedRecords = std::make_shared<std::vector<ModDataEntry>>(std::move(records));

        return submit([dict = std::move(sharedDict), records = std::move(sharedRecords)](PlaybackChunkWriter& writer) {
            if (!dict->empty()) {
                writer.startAction(core::action::ActionNames::ModChannelDict);
                writeModChannelDict(writer.stream(), *dict);
                writer.finishAction(core::action::ActionNames::ModChannelDict);
            }
            for (ModDataEntry const& entry : *records) {
                writer.startAction(core::action::ActionNames::ModData);
                playback::core::format::writeModData(writer.stream(), entry);
                writer.finishAction(core::action::ActionNames::ModData);
            }
        });
    } catch (std::exception const& exception) {
        recordError("Failed to prepare mod data for writing: " + std::string(exception.what()));
    } catch (...) {
        recordError("Failed to prepare mod data for writing: unknown error");
    }
    return false;
}

bool AsyncArchiveWriter::writePersistentChunks(std::vector<std::string> persistentChunks) {
    if (persistentChunks.empty()) {
        return true;
    }

    try {
        auto sharedChunks = std::make_shared<std::vector<std::string>>(std::move(persistentChunks));

        return submit([chunks = std::move(sharedChunks), this](PlaybackChunkWriter& writer) {
            for (std::string const& payload : *chunks) {
                int32_t const index = cacheChunkPayload(kPersistentChunkCacheKeyId, payload);
                writer.startAction(core::action::ActionNames::PersistentChunkCached);
                writer.stream().writeVarInt(index);
                writer.finishAction(core::action::ActionNames::PersistentChunkCached);
            }
        });
    } catch (std::exception const& exception) {
        recordError("Failed to prepare persistent chunks for writing: " + std::string(exception.what()));
    } catch (...) {
        recordError("Failed to prepare persistent chunks for writing: unknown error");
    }
    return false;
}

bool AsyncArchiveWriter::writePersistentBlockUpdates(PersistentBlockUpdates updates) {
    try {
        auto sharedUpdates = std::make_shared<PersistentBlockUpdates>(std::move(updates));

        return submit([updates = std::move(sharedUpdates)](PlaybackChunkWriter& writer) {
            writer.startAction(core::action::ActionNames::PersistentBlockUpdate);
            core::format::writePersistentBlockUpdates(writer.stream(), *updates);
            writer.finishAction(core::action::ActionNames::PersistentBlockUpdate);
        });
    } catch (std::exception const& exception) {
        recordError("Failed to prepare persistent block updates for writing: " + std::string(exception.what()));
    } catch (...) {
        recordError("Failed to prepare persistent block updates for writing: unknown error");
    }
    return false;
}

bool AsyncArchiveWriter::writePersistentItemUpdates(PersistentItemUpdates updates) {
    try {
        auto sharedUpdates = std::make_shared<PersistentItemUpdates>(std::move(updates));

        return submit([updates = std::move(sharedUpdates)](PlaybackChunkWriter& writer) {
            writer.startAction(core::action::ActionNames::PersistentItemUpdate);
            core::format::writePersistentItemUpdates(writer.stream(), *updates);
            writer.finishAction(core::action::ActionNames::PersistentItemUpdate);
        });
    } catch (std::exception const& exception) {
        recordError("Failed to prepare persistent item updates for writing: " + std::string(exception.what()));
    } catch (...) {
        recordError("Failed to prepare persistent item updates for writing: unknown error");
    }
    return false;
}

bool AsyncArchiveWriter::writeReplayChunk(std::string chunkName, std::string metadataJson) {
    try {
        return submit([chunkName    = std::move(chunkName),
                       metadataJson = std::move(metadataJson),
                       this](PlaybackChunkWriter& writer) {
            std::string const chunkData = writer.popBuffer();
            if (metadataJson.empty() || metadataJson.size() > kMaxArchiveMetaBytes) {
                throw std::runtime_error("Invalid replay metadata size");
            }
            if (chunkData.empty() || chunkData.size() > kMaxArchiveChunkOrCacheBytes) {
                throw std::runtime_error("Invalid replay chunk size: " + chunkName);
            }

            // Level, sub-chunk and persistent terrain references share one cache index space.
            // Seal the shard before either the chunk or its metadata becomes visible on disk.
            flushCurrentChunkCacheFile();
            std::filesystem::path const chunkFile = mRecordPath / chunkName;

            std::ofstream chunk(chunkFile, std::ios::binary | std::ios::trunc);
            if (!chunk) {
                throw std::runtime_error("Failed to open chunk file " + chunkFile.string());
            }
            chunk.write(chunkData.data(), static_cast<std::streamsize>(chunkData.size()));
            chunk.flush();
            if (!chunk) {
                throw std::runtime_error("Failed to write chunk data to " + chunkFile.string());
            }
            chunk.close();
            if (chunk.fail()) {
                throw std::runtime_error("Failed to close chunk file " + chunkFile.string());
            }

            auto const metaFile = mRecordPath / "metadata.json";
            auto const tempFile = mRecordPath / "metadata.json.tmp";
            auto const backup   = mRecordPath / "metadata.json.old.tmp";
            try {
                std::ofstream meta(tempFile, std::ios::binary | std::ios::trunc);
                if (!meta) throw std::runtime_error("Failed to open temporary metadata file");
                meta.write(metadataJson.data(), static_cast<std::streamsize>(metadataJson.size()));
                meta.flush();
                meta.close();
                if (!meta) throw std::runtime_error("Failed to write or close temporary metadata file");

                // Keep both recovery paths intact until the new primary is safely published.
                bool const rotate = std::filesystem::exists(metaFile);
                if (rotate) std::filesystem::copy_file(metaFile, backup, std::filesystem::copy_options::overwrite_existing);
                std::filesystem::rename(tempFile, metaFile);
                if (rotate) std::filesystem::rename(backup, mRecordPath / "metadata.json.old");
            } catch (...) {
                std::error_code ignored;
                std::filesystem::remove(tempFile, ignored);
                std::filesystem::remove(backup, ignored);
                throw;
            }
        });
    } catch (std::exception const& exception) {
        recordError("Failed to queue replay chunk: " + std::string(exception.what()));
    } catch (...) {
        recordError("Failed to queue replay chunk: unknown error");
    }
    return false;
}

} // namespace playback::core::format
