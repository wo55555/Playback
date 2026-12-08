#include "playback/core/format/PlaybackArchiveReader.h"

#include "playback/core/format/ChunkCacheCodec.h"
#include "playback/core/protocol/PacketIds.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace playback::core::format {

namespace {

constexpr std::size_t kMaxMetadataBytes  = 4u * 1024u * 1024u;
constexpr std::size_t kMaxChunkBytes     = 256u * 1024u * 1024u;
constexpr std::size_t kMaxCacheFileBytes = 256u * 1024u * 1024u;

void setReaderError(std::string* error, std::string message) {
    if (error != nullptr) {
        *error = std::move(message);
    }
}

class SnapshotSink final : public IPlaybackActionSink {
public:
    using ResolverFn = bool (*)(void* ctx, int32_t cacheIndex, std::string& outPayload, std::string* error);

    SnapshotSink(
        std::vector<ReplayPacketEvent>& outPackets,
        PlaybackSnapshotContext*        outCtx,
        void*                           resolverCtx,
        ResolverFn                      resolveLevelChunk,
        ResolverFn                      resolveSubChunk
    )
    : mOutPackets(outPackets),
      mOutCtx(outCtx),
      mResolverCtx(resolverCtx),
      mResolveLevelChunk(resolveLevelChunk),
      mResolveSubChunk(resolveSubChunk) {}

    void onSnapshotContext(PlaybackSnapshotContext const& context) override {
        if (mOutCtx != nullptr) {
            *mOutCtx = context;
        }
    }

    void onConfigurationPacket(uint16_t packetId, std::string_view payload) override {
        mOutPackets.push_back(
            ReplayPacketEvent{
                .packetId      = packetId,
                .payload       = std::string(payload),
                .isSnapshot    = true,
                .isLocalPlayer = false,
            }
        );
    }

    void onLevelChunkCached(int32_t cacheIndex) override {
        std::string payload;
        if (!mResolveLevelChunk(mResolverCtx, cacheIndex, payload, &mError)) {
            mFailed = true;
            return;
        }
        mOutPackets.push_back(
            ReplayPacketEvent{
                .packetId      = protocol::PacketIds::FullChunkData,
                .payload       = std::move(payload),
                .isSnapshot    = true,
                .isLocalPlayer = false,
            }
        );
    }

    void onSubChunkCached(int32_t cacheIndex) override {
        std::string payload;
        if (!mResolveSubChunk(mResolverCtx, cacheIndex, payload, &mError)) {
            mFailed = true;
            return;
        }
        mOutPackets.push_back(
            ReplayPacketEvent{
                .packetId      = protocol::PacketIds::SubChunkPacket,
                .payload       = std::move(payload),
                .isSnapshot    = true,
                .isLocalPlayer = false,
            }
        );
    }

    void onCreateLocalPlayer(std::string_view rawAddPlayerPayload) override {
        mOutPackets.push_back(
            ReplayPacketEvent{
                .packetId      = protocol::PacketIds::AddPlayer,
                .payload       = std::string(rawAddPlayerPayload),
                .isSnapshot    = true,
                .isLocalPlayer = true,
            }
        );
    }

    void onGamePacket(uint16_t packetId, std::string_view payload) override {
        mOutPackets.push_back(
            ReplayPacketEvent{
                .packetId      = packetId,
                .payload       = std::string(payload),
                .isSnapshot    = true,
                .isLocalPlayer = false,
            }
        );
    }

    [[nodiscard]] bool               failed() const noexcept { return mFailed; }
    [[nodiscard]] std::string const& error() const noexcept { return mError; }

private:
    std::vector<ReplayPacketEvent>& mOutPackets;
    PlaybackSnapshotContext*        mOutCtx;
    void*                           mResolverCtx;
    ResolverFn                      mResolveLevelChunk;
    ResolverFn                      mResolveSubChunk;
    bool                            mFailed{false};
    std::string                     mError;
};

class TimelineSink final : public IPlaybackActionSink {
public:
    using ResolverFn = bool (*)(void* ctx, int32_t cacheIndex, std::string& outPayload, std::string* error);

    TimelineSink(ReplayTickBatch& outBatch, void* resolverCtx, ResolverFn resolveLevelChunk, ResolverFn resolveSubChunk)
    : mOutBatch(outBatch),
      mResolverCtx(resolverCtx),
      mResolveLevelChunk(resolveLevelChunk),
      mResolveSubChunk(resolveSubChunk) {}

    void onConfigurationPacket(uint16_t packetId, std::string_view payload) override {
        mOutBatch.packets.push_back(
            ReplayPacketEvent{
                .packetId      = packetId,
                .payload       = std::string(payload),
                .isSnapshot    = false,
                .isLocalPlayer = false,
            }
        );
    }

    void onGamePacket(uint16_t packetId, std::string_view payload) override {
        mOutBatch.packets.push_back(
            ReplayPacketEvent{
                .packetId      = packetId,
                .payload       = std::string(payload),
                .isSnapshot    = false,
                .isLocalPlayer = false,
            }
        );
    }

    void onCreateLocalPlayer(std::string_view rawAddPlayerPayload) override {
        mOutBatch.packets.push_back(
            ReplayPacketEvent{
                .packetId      = protocol::PacketIds::AddPlayer,
                .payload       = std::string(rawAddPlayerPayload),
                .isSnapshot    = false,
                .isLocalPlayer = true,
            }
        );
    }

    void onLevelChunkCached(int32_t cacheIndex) override {
        std::string payload;
        if (!mResolveLevelChunk(mResolverCtx, cacheIndex, payload, &mError)) {
            mFailed = true;
            return;
        }
        mOutBatch.packets.push_back(
            ReplayPacketEvent{
                .packetId      = protocol::PacketIds::FullChunkData,
                .payload       = std::move(payload),
                .isSnapshot    = false,
                .isLocalPlayer = false,
            }
        );
    }

    void onSubChunkCached(int32_t cacheIndex) override {
        std::string payload;
        if (!mResolveSubChunk(mResolverCtx, cacheIndex, payload, &mError)) {
            mFailed = true;
            return;
        }
        mOutBatch.packets.push_back(
            ReplayPacketEvent{
                .packetId      = protocol::PacketIds::SubChunkPacket,
                .payload       = std::move(payload),
                .isSnapshot    = false,
                .isLocalPlayer = false,
            }
        );
    }

    void onLocalCameraPose(
        float offsetX,
        float offsetY,
        float offsetZ,
        float fov,
        bool  hasView,
        float viewX,
        float viewY,
        float viewZ,
        float viewYaw,
        float viewPitch
    ) override {
        mOutBatch.localCamera = ReplayLocalCameraSample{
            .offsetX   = offsetX,
            .offsetY   = offsetY,
            .offsetZ   = offsetZ,
            .fov       = fov,
            .hasView   = hasView,
            .viewX     = viewX,
            .viewY     = viewY,
            .viewZ     = viewZ,
            .viewYaw   = viewYaw,
            .viewPitch = viewPitch,
        };
    }

    void onMoveEntities(std::span<EntityMoveSample const> samples) override {
        mOutBatch.entityMoves.insert(mOutBatch.entityMoves.end(), samples.begin(), samples.end());
    }

    [[nodiscard]] bool               failed() const noexcept { return mFailed; }
    [[nodiscard]] std::string const& error() const noexcept { return mError; }

private:
    ReplayTickBatch& mOutBatch;
    void*            mResolverCtx;
    ResolverFn       mResolveLevelChunk;
    ResolverFn       mResolveSubChunk;
    bool             mFailed{false};
    std::string      mError;
};

} // namespace

bool PlaybackArchiveReader::open(ports::IZipArchive& zip, std::filesystem::path const& filePath, std::string* error) {
    close();

    std::string readError;
    auto const  metaBytes = zip.readEntry(filePath, "metadata.json", kMaxMetadataBytes, &readError);
    if (!metaBytes) {
        setReaderError(
            error,
            readError.empty() ? "PlaybackArchiveReader: failed to read metadata.json" : std::move(readError)
        );
        return false;
    }

    PlaybackMeta parsedMeta;
    try {
        parsedMeta = PlaybackMeta::fromJson(*metaBytes);
    } catch (std::exception const& ex) {
        setReaderError(error, std::string("PlaybackArchiveReader: invalid metadata.json: ") + ex.what());
        return false;
    } catch (...) {
        setReaderError(error, "PlaybackArchiveReader: invalid metadata.json");
        return false;
    }

    std::vector<ChunkDescriptor> chunks;
    int                          runningTick = 0;
    if (!parsedMeta.chunks.empty()) {
        for (auto const& [chunkName, chunkMeta] : parsedMeta.chunks) {
            int const duration = std::max(0, chunkMeta.duration);
            chunks.push_back(
                ChunkDescriptor{
                    .name              = chunkName,
                    .startTick         = runningTick,
                    .duration          = duration,
                    .forcePlaySnapshot = chunkMeta.forcePlaySnapshot,
                }
            );
            runningTick += duration;
        }
    } else {
        for (int idx = 0;; ++idx) {
            std::string probeName = "chunk_" + std::to_string(idx) + ".bin";
            auto const  probe     = zip.readEntry(filePath, probeName, 16, nullptr);
            if (!probe) {
                break;
            }
            chunks.push_back(
                ChunkDescriptor{
                    .name              = std::move(probeName),
                    .startTick         = 0,
                    .duration          = 0,
                    .forcePlaySnapshot = false,
                }
            );
        }
    }

    if (chunks.empty()) {
        setReaderError(error, "PlaybackArchiveReader: archive contains no replay chunks");
        return false;
    }

    mZip        = &zip;
    mFilePath   = filePath;
    mMeta       = std::move(parsedMeta);
    mChunks     = std::move(chunks);
    mTotalTicks = mMeta.totalTicks > 0 ? mMeta.totalTicks : runningTick;

    if (!openChunk(0, error)) {
        close();
        return false;
    }

    PlaybackSnapshotContext initialCtx{};
    if (mChunkReader.readSnapshotContextOnly(initialCtx)) {
        mInitialContext = std::move(initialCtx);
    }

    mCurrentTick = 0;
    mIsOpen      = true;
    return true;
}

void PlaybackArchiveReader::close() {
    mIsOpen = false;
    mZip    = nullptr;
    mFilePath.clear();
    mMeta           = {};
    mInitialContext = {};
    mChunks.clear();
    mCurrentChunkIndex = -1;
    mCurrentTick       = 0;
    mTotalTicks        = 0;
    mChunkReader       = PlaybackChunkReader{};
    mLevelChunkCache   = {};
    mSubChunkCache     = {};
}

bool PlaybackArchiveReader::loadChunkSnapshot(
    int                             chunkIndex,
    std::vector<ReplayPacketEvent>& outPackets,
    PlaybackSnapshotContext*        outCtx,
    std::string*                    error
) {
    outPackets.clear();
    if (!mIsOpen) {
        setReaderError(error, "PlaybackArchiveReader: archive is not open");
        return false;
    }
    if (chunkIndex < 0 || chunkIndex >= static_cast<int>(mChunks.size())) {
        setReaderError(error, "PlaybackArchiveReader: chunk index out of range: " + std::to_string(chunkIndex));
        return false;
    }

    if (mCurrentChunkIndex != chunkIndex && !openChunk(chunkIndex, error)) {
        return false;
    }

    auto resolveLevel = [](void* ctx, int32_t cacheIndex, std::string& outPayload, std::string* err) -> bool {
        auto* self = static_cast<PlaybackArchiveReader*>(ctx);
        return self->resolveCacheEntry(
            "level_chunk_caches",
            nullptr,
            self->mLevelChunkCache,
            nullptr,
            cacheIndex,
            outPayload,
            err
        );
    };
    auto resolveSub = [](void* ctx, int32_t cacheIndex, std::string& outPayload, std::string* err) -> bool {
        auto* self = static_cast<PlaybackArchiveReader*>(ctx);
        return self->resolveCacheEntry(
            "sub_chunk_caches",
            "level_chunk_caches",
            self->mSubChunkCache,
            &self->mLevelChunkCache,
            cacheIndex,
            outPayload,
            err
        );
    };

    SnapshotSink sink(outPackets, outCtx, this, resolveLevel, resolveSub);
    if (!mChunkReader.readSnapshot(sink, error)) {
        return false;
    }
    if (sink.failed()) {
        setReaderError(error, sink.error());
        return false;
    }

    mChunkReader.rewindTimeline();
    mCurrentTick = mChunks[static_cast<std::size_t>(chunkIndex)].startTick;
    return true;
}

bool PlaybackArchiveReader::readNextTick(ReplayTickBatch& outBatch, bool& reachedEnd, std::string* error) {
    outBatch   = ReplayTickBatch{};
    reachedEnd = false;

    if (!mIsOpen) {
        setReaderError(error, "PlaybackArchiveReader: archive is not open");
        return false;
    }
    if (mCurrentChunkIndex < 0 || mCurrentChunkIndex >= static_cast<int>(mChunks.size())) {
        reachedEnd = true;
        return true;
    }

    auto resolveLevel = [](void* ctx, int32_t cacheIndex, std::string& outPayload, std::string* err) -> bool {
        auto* self = static_cast<PlaybackArchiveReader*>(ctx);
        return self->resolveCacheEntry(
            "level_chunk_caches",
            nullptr,
            self->mLevelChunkCache,
            nullptr,
            cacheIndex,
            outPayload,
            err
        );
    };
    auto resolveSub = [](void* ctx, int32_t cacheIndex, std::string& outPayload, std::string* err) -> bool {
        auto* self = static_cast<PlaybackArchiveReader*>(ctx);
        return self->resolveCacheEntry(
            "sub_chunk_caches",
            "level_chunk_caches",
            self->mSubChunkCache,
            &self->mLevelChunkCache,
            cacheIndex,
            outPayload,
            err
        );
    };

    TimelineSink sink(outBatch, this, resolveLevel, resolveSub);

    while (true) {
        bool chunkEnded = false;
        if (!mChunkReader.readUntilNextTick(sink, chunkEnded, error)) {
            return false;
        }
        if (sink.failed()) {
            setReaderError(error, sink.error());
            return false;
        }

        if (!chunkEnded) {
            outBatch.tickIndex = mCurrentTick++;
            return true;
        }

        if (mCurrentChunkIndex + 1 < static_cast<int>(mChunks.size())) {
            if (!openChunk(mCurrentChunkIndex + 1, error)) {
                return false;
            }
            continue;
        }

        if (outBatch.packets.empty() && !outBatch.localCamera.has_value() && outBatch.entityMoves.empty()) {
            reachedEnd = true;
            return true;
        }

        outBatch.tickIndex = mCurrentTick++;
        return true;
    }
}

bool PlaybackArchiveReader::seekToTick(
    int                             targetTick,
    std::vector<ReplayPacketEvent>& outSnapshotAndCatchupPackets,
    PlaybackSnapshotContext*        outCtx,
    std::string*                    error
) {
    outSnapshotAndCatchupPackets.clear();
    if (!mIsOpen) {
        setReaderError(error, "PlaybackArchiveReader: archive is not open");
        return false;
    }

    int clampedTick = std::max(0, targetTick);
    if (mTotalTicks > 0 && clampedTick > mTotalTicks) {
        clampedTick = mTotalTicks;
    }

    int targetChunk = 0;
    for (int idx = 0; idx < static_cast<int>(mChunks.size()); ++idx) {
        if (mChunks[static_cast<std::size_t>(idx)].startTick <= clampedTick) {
            targetChunk = idx;
        } else {
            break;
        }
    }

    if (!loadChunkSnapshot(targetChunk, outSnapshotAndCatchupPackets, outCtx, error)) {
        return false;
    }

    while (mCurrentTick < clampedTick) {
        ReplayTickBatch batch;
        bool            reachedEnd = false;
        if (!readNextTick(batch, reachedEnd, error)) {
            return false;
        }
        for (auto& pkt : batch.packets) {
            outSnapshotAndCatchupPackets.push_back(std::move(pkt));
        }
        if (outCtx != nullptr && batch.localCamera.has_value()) {
            outCtx->cameraOffsetX = batch.localCamera->offsetX;
            outCtx->cameraOffsetY = batch.localCamera->offsetY;
            outCtx->cameraOffsetZ = batch.localCamera->offsetZ;
            outCtx->fov           = batch.localCamera->fov;
            if (batch.localCamera->hasView) {
                outCtx->hasView   = true;
                outCtx->viewX     = batch.localCamera->viewX;
                outCtx->viewY     = batch.localCamera->viewY;
                outCtx->viewZ     = batch.localCamera->viewZ;
                outCtx->viewYaw   = batch.localCamera->viewYaw;
                outCtx->viewPitch = batch.localCamera->viewPitch;
            }
        }
        if (reachedEnd) {
            break;
        }
    }

    return true;
}

bool PlaybackArchiveReader::openChunk(int chunkIndex, std::string* error) {
    if (mZip == nullptr || chunkIndex < 0 || chunkIndex >= static_cast<int>(mChunks.size())) {
        setReaderError(error, "PlaybackArchiveReader: invalid chunk index");
        return false;
    }

    std::string const& chunkName = mChunks[static_cast<std::size_t>(chunkIndex)].name;
    std::string        readError;
    auto const         chunkBytes = mZip->readEntry(mFilePath, chunkName, kMaxChunkBytes, &readError);
    if (!chunkBytes) {
        setReaderError(
            error,
            readError.empty() ? "PlaybackArchiveReader: failed to read " + chunkName : std::move(readError)
        );
        return false;
    }

    if (!mChunkReader.open(*chunkBytes, error)) {
        return false;
    }
    mChunkReader.rewindTimeline();
    mCurrentChunkIndex = chunkIndex;
    return true;
}

bool PlaybackArchiveReader::resolveCacheEntry(
    char const*          primaryDir,
    char const*          fallbackDir,
    CacheDirectoryState& primary,
    CacheDirectoryState* fallback,
    int32_t              cacheIndex,
    std::string&         outPayload,
    std::string*         error
) {
    if (cacheIndex < 0) {
        setReaderError(error, "PlaybackArchiveReader: negative chunk cache index");
        return false;
    }

    std::size_t const targetIndex = static_cast<std::size_t>(cacheIndex);
    while (targetIndex >= primary.entries.size() && !primary.exhausted) {
        bool        notFound = false;
        std::string sliceError;
        if (!loadNextCacheSlice(primaryDir, primary, notFound, &sliceError)) {
            if (notFound) {
                primary.exhausted = true;
                break;
            }
            setReaderError(error, std::move(sliceError));
            return false;
        }
    }

    if (targetIndex < primary.entries.size()) {
        outPayload = primary.entries[targetIndex];
        return true;
    }

    if (fallbackDir != nullptr && fallback != nullptr && primary.entries.empty()) {
        return resolveCacheEntry(fallbackDir, nullptr, *fallback, nullptr, cacheIndex, outPayload, error);
    }

    setReaderError(
        error,
        std::string("PlaybackArchiveReader: cache index ") + std::to_string(cacheIndex) + " out of range in "
            + primaryDir
    );
    return false;
}

bool PlaybackArchiveReader::loadNextCacheSlice(
    char const*          directoryName,
    CacheDirectoryState& state,
    bool&                outNotFound,
    std::string*         error
) {
    outNotFound = false;
    if (mZip == nullptr) {
        setReaderError(error, "PlaybackArchiveReader: ZIP backend is unavailable");
        return false;
    }

    std::string const entryName = std::string(directoryName) + "/" + std::to_string(state.nextSliceIndex) + ".bin";
    std::string       readError;
    auto const        compressed = mZip->readEntry(mFilePath, entryName, kMaxCacheFileBytes, &readError);
    if (!compressed) {
        outNotFound = true;
        setReaderError(
            error,
            readError.empty() ? "PlaybackArchiveReader: missing cache entry " + entryName : std::move(readError)
        );
        return false;
    }

    std::vector<std::string> decoded;
    auto const               bytesSpan =
        std::span<uint8_t const>(reinterpret_cast<uint8_t const*>(compressed->data()), compressed->size());
    if (!decodeChunkCache(bytesSpan, decoded)) {
        setReaderError(error, "PlaybackArchiveReader: failed to decode " + entryName);
        return false;
    }

    state.entries.reserve(state.entries.size() + decoded.size());
    for (auto& entry : decoded) {
        state.entries.push_back(std::move(entry));
    }
    ++state.nextSliceIndex;
    return true;
}

} // namespace playback::core::format
