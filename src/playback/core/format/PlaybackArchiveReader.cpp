#include "playback/core/format/PlaybackArchiveReader.h"

#include "playback/core/format/ChunkCacheCodec.h"
#include "playback/core/format/PlaybackArchiveLimits.h"
#include "playback/core/protocol/PacketIds.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace playback::core::format {

namespace {

void setReaderError(std::string* error, std::string message) {
    if (error != nullptr) {
        *error = std::move(message);
    }
}

class ArchiveSinkBase : public IPlaybackActionSink {
public:
    using ResolverFn = bool (*)(void* ctx, int32_t cacheIndex, std::string& outPayload, std::string* error);

    ArchiveSinkBase(
        std::vector<ReplayPacketEvent>& packets,
        bool                            isSnapshot,
        void*                           resolverCtx,
        ResolverFn                      resolveLevelChunk,
        ResolverFn                      resolveSubChunk
    )
    : mPackets(packets),
      mIsSnapshot(isSnapshot),
      mResolverCtx(resolverCtx),
      mResolveLevelChunk(resolveLevelChunk),
      mResolveSubChunk(resolveSubChunk) {}

    void onConfigurationPacket(uint16_t packetId, std::string_view payload) override {
        mPackets.push_back(
            ReplayPacketEvent{
                .packetId        = packetId,
                .payload         = std::string(payload),
                .isSnapshot      = mIsSnapshot,
                .isLocalPlayer   = false,
                .isConfiguration = true,
            }
        );
    }

    void onGamePacket(uint16_t packetId, std::string_view payload) override {
        mPackets.push_back(
            ReplayPacketEvent{
                .packetId        = packetId,
                .payload         = std::string(payload),
                .isSnapshot      = mIsSnapshot,
                .isLocalPlayer   = false,
                .isConfiguration = false,
            }
        );
    }

    void onCreateLocalPlayer(std::string_view rawAddPlayerPayload) override {
        mPackets.push_back(
            ReplayPacketEvent{
                .packetId        = protocol::PacketIds::AddPlayer,
                .payload         = std::string(rawAddPlayerPayload),
                .isSnapshot      = mIsSnapshot,
                .isLocalPlayer   = true,
                .isConfiguration = false,
            }
        );
    }

    void onLevelChunkCached(int32_t cacheIndex) override {
        std::string payload;
        if (!resolveLevelChunk(cacheIndex, payload)) {
            return;
        }
        mPackets.push_back(
            ReplayPacketEvent{
                .packetId        = protocol::PacketIds::FullChunkData,
                .payload         = std::move(payload),
                .isSnapshot      = mIsSnapshot,
                .isLocalPlayer   = false,
                .isConfiguration = false,
            }
        );
    }

    void onSubChunkCached(int32_t cacheIndex) override {
        std::string payload;
        if (!resolveSubChunk(cacheIndex, payload)) {
            return;
        }
        mPackets.push_back(
            ReplayPacketEvent{
                .packetId        = protocol::PacketIds::SubChunkPacket,
                .payload         = std::move(payload),
                .isSnapshot      = mIsSnapshot,
                .isLocalPlayer   = false,
                .isConfiguration = false,
            }
        );
    }

    [[nodiscard]] bool               failed() const noexcept { return mFailed; }
    [[nodiscard]] std::string const& error() const noexcept { return mError; }

protected:
    bool resolveLevelChunk(int32_t cacheIndex, std::string& outPayload) {
        if (!mResolveLevelChunk(mResolverCtx, cacheIndex, outPayload, &mError)) {
            mFailed = true;
            return false;
        }
        return true;
    }

private:
    std::vector<ReplayPacketEvent>& mPackets;
    bool                            mIsSnapshot{false};
    void*                           mResolverCtx{nullptr};
    ResolverFn                      mResolveLevelChunk{nullptr};
    ResolverFn                      mResolveSubChunk{nullptr};
    bool                            mFailed{false};
    std::string                     mError;

    bool resolveSubChunk(int32_t cacheIndex, std::string& outPayload) {
        if (!mResolveSubChunk(mResolverCtx, cacheIndex, outPayload, &mError)) {
            mFailed = true;
            return false;
        }
        return true;
    }
};

class SnapshotSink final : public ArchiveSinkBase {
public:
    SnapshotSink(
        ReplaySnapshotBatch& outSnapshot,
        void*                resolverCtx,
        ResolverFn           resolveLevelChunk,
        ResolverFn           resolveSubChunk
    )
    : ArchiveSinkBase(outSnapshot.packets, true, resolverCtx, resolveLevelChunk, resolveSubChunk),
      mOutSnapshot(outSnapshot) {}

    void onSnapshotContext(PlaybackSnapshotContext const& context) override { mOutSnapshot.context = context; }

    void onModChannelDict(std::span<ModChannelDictEntry const> entries) override {
        mOutSnapshot.modChannelDict.insert(mOutSnapshot.modChannelDict.end(), entries.begin(), entries.end());
    }

    void onModStateBaseline(std::span<ModDataEntry const> entries) override {
        mOutSnapshot.modStateBaselines.insert(mOutSnapshot.modStateBaselines.end(), entries.begin(), entries.end());
    }

    void onPersistentChunkCached(int32_t cacheIndex) override {
        std::string payload;
        if (!resolveLevelChunk(cacheIndex, payload)) {
            return;
        }
        mOutSnapshot.persistentChunks.push_back(std::move(payload));
    }

    void onPersistentChunk(std::string_view payload) override { mOutSnapshot.persistentChunks.emplace_back(payload); }

    void onPersistentBlockUpdate(PersistentBlockUpdateEntry const& entry) override {
        mOutSnapshot.persistentBlockUpdates.push_back(entry);
        mOutSnapshot.persistentBlockUpdateBatches.push_back(
            PersistentBlockUpdates{.dimensionId = 0, .entries = {entry}}
        );
    }

    void onPersistentBlockUpdates(PersistentBlockUpdates const& batch) override {
        mOutSnapshot.persistentBlockUpdateBatches.push_back(batch);
        mOutSnapshot.persistentBlockUpdates
            .insert(mOutSnapshot.persistentBlockUpdates.end(), batch.entries.begin(), batch.entries.end());
    }

    void onPersistentItemUpdate(PersistentItemUpdateEntry const& entry) override {
        mOutSnapshot.persistentItemUpdates.push_back(entry);
    }

private:
    ReplaySnapshotBatch& mOutSnapshot;
};

class TimelineSink final : public ArchiveSinkBase {
public:
    TimelineSink(ReplayTickBatch& outBatch, void* resolverCtx, ResolverFn resolveLevelChunk, ResolverFn resolveSubChunk)
    : ArchiveSinkBase(outBatch.packets, false, resolverCtx, resolveLevelChunk, resolveSubChunk),
      mOutBatch(outBatch) {}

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

    void onLocalViewSamples(std::span<LocalViewSample const> samples) override {
        mOutBatch.localViewSamples.insert(mOutBatch.localViewSamples.end(), samples.begin(), samples.end());
    }

    void onMemorySound(MemorySoundRecord const& record) override { mOutBatch.memorySounds.push_back(record); }

    void onModChannelDict(std::span<ModChannelDictEntry const> entries) override {
        mOutBatch.modChannelDict.insert(mOutBatch.modChannelDict.end(), entries.begin(), entries.end());
    }

    void onModStateBaseline(std::span<ModDataEntry const> entries) override {
        mOutBatch.modStateBaselines.insert(mOutBatch.modStateBaselines.end(), entries.begin(), entries.end());
    }

    void onModData(ModDataEntry const& entry) override { mOutBatch.modData.push_back(entry); }

    void onPersistentChunkCached(int32_t cacheIndex) override {
        std::string payload;
        if (!resolveLevelChunk(cacheIndex, payload)) {
            return;
        }
        mOutBatch.persistentChunks.push_back(std::move(payload));
    }

    void onPersistentChunk(std::string_view payload) override { mOutBatch.persistentChunks.emplace_back(payload); }

    void onPersistentBlockUpdate(PersistentBlockUpdateEntry const& entry) override {
        mOutBatch.persistentBlockUpdates.push_back(entry);
        mOutBatch.persistentBlockUpdateBatches.push_back(PersistentBlockUpdates{.dimensionId = 0, .entries = {entry}});
    }

    void onPersistentBlockUpdates(PersistentBlockUpdates const& batch) override {
        mOutBatch.persistentBlockUpdateBatches.push_back(batch);
        mOutBatch.persistentBlockUpdates
            .insert(mOutBatch.persistentBlockUpdates.end(), batch.entries.begin(), batch.entries.end());
    }

    void onPersistentItemUpdate(PersistentItemUpdateEntry const& entry) override {
        mOutBatch.persistentItemUpdates.push_back(entry);
    }

private:
    ReplayTickBatch& mOutBatch;
};

class DimensionTransitionSink final : public IPlaybackActionSink {
public:
    void onGamePacket(uint16_t packetId, std::string_view /*payload*/) override {
        if (packetId == protocol::PacketIds::ChangeDimension) {
            mSawTransitionInTick = true;
        }
    }

    [[nodiscard]] bool takeSawTransition() noexcept { return std::exchange(mSawTransitionInTick, false); }

private:
    bool mSawTransitionInTick{false};
};

} // namespace

bool PlaybackArchiveReader::open(ports::IZipArchive& zip, std::filesystem::path const& filePath, std::string* error) {
    close();

    std::string readError;
    auto const  metaBytes = zip.readEntry(filePath, "metadata.json", kMaxArchiveMetaBytes, &readError);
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
    std::int64_t                 runningTick = 0;
    if (!parsedMeta.chunks.empty()) {
        for (auto const& [chunkName, chunkMeta] : parsedMeta.chunks) {
            int const startTick = static_cast<int>(runningTick);
            if (!tryAddCheckedDurationMs(runningTick, chunkMeta.duration)) {
                setReaderError(error, "PlaybackArchiveReader: invalid cumulative chunk duration");
                return false;
            }
            chunks.push_back(
                ChunkDescriptor{
                    .name              = chunkName,
                    .startTick         = startTick,
                    .duration          = chunkMeta.duration,
                    .forcePlaySnapshot = chunkMeta.forcePlaySnapshot,
                }
            );
        }
    } else {
        for (int idx = 0;; ++idx) {
            std::string probeName = "chunk_" + std::to_string(idx) + ".bin";
            if (!zip.hasEntry(filePath, probeName)) {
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
    mSnapshotContexts.assign(mChunks.size(), PlaybackSnapshotContext{});
    mTotalTicks = mMeta.totalTicks > 0 ? mMeta.totalTicks : static_cast<int>(runningTick);

    if (!openChunk(0, error)) {
        close();
        return false;
    }

    PlaybackSnapshotContext initialCtx{};
    if (mChunkReader.readSnapshotContextOnly(initialCtx)) {
        mInitialContext = std::move(initialCtx);
        if (!mSnapshotContexts.empty()) {
            mSnapshotContexts[0] = mInitialContext;
        }
    }

    for (std::size_t idx = 1; idx < mChunks.size(); ++idx) {
        std::string readError;
        auto const  chunkBytes = zip.readEntry(filePath, mChunks[idx].name, kMaxArchiveChunkOrCacheBytes, &readError);
        if (!chunkBytes) {
            continue;
        }
        PlaybackChunkReader chunkReader;
        chunkReader.setUnknownFramePolicy(mUnknownFramePolicy);
        if (!chunkReader.open(*chunkBytes, nullptr)) {
            continue;
        }
        PlaybackSnapshotContext ctx{};
        if (chunkReader.readSnapshotContextOnly(ctx)) {
            mSnapshotContexts[idx] = std::move(ctx);
        }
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
    mSnapshotContexts.clear();
    mCurrentChunkIndex    = -1;
    mCurrentTick          = 0;
    mTotalTicks           = 0;
    mChunkReader          = PlaybackChunkReader{};
    mDroppedUnknownFrames = 0;
    mLevelChunkCache      = {};
    mSubChunkCache        = {};
}

bool PlaybackArchiveReader::loadChunkSnapshot(int chunkIndex, ReplaySnapshotBatch& outSnapshot, std::string* error) {
    outSnapshot = ReplaySnapshotBatch{};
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

    SnapshotSink sink(outSnapshot, this, resolveLevel, resolveSub);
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

bool PlaybackArchiveReader::loadChunkSnapshot(
    int                             chunkIndex,
    std::vector<ReplayPacketEvent>& outPackets,
    PlaybackSnapshotContext*        outCtx,
    std::string*                    error
) {
    outPackets.clear();
    ReplaySnapshotBatch snapshot;
    if (!loadChunkSnapshot(chunkIndex, snapshot, error)) {
        return false;
    }
    outPackets = std::move(snapshot.packets);
    if (outCtx != nullptr) {
        *outCtx = std::move(snapshot.context);
    }
    return true;
}

void PlaybackArchiveReader::setUnknownFramePolicy(UnknownFramePolicy policy) noexcept {
    mUnknownFramePolicy = policy;
    mChunkReader.setUnknownFramePolicy(policy);
}

uint32_t PlaybackArchiveReader::takeDroppedUnknownFrames() noexcept {
    mDroppedUnknownFrames += mChunkReader.takeDroppedUnknownFrames();
    return std::exchange(mDroppedUnknownFrames, 0);
}

bool PlaybackArchiveReader::hasPendingChunkBoundary() const noexcept {
    return mIsOpen && mCurrentChunkIndex >= 0 && !mChunkReader.hasRemainingActions()
        && mCurrentChunkIndex + 1 < chunkCount();
}

bool PlaybackArchiveReader::readersExhausted() const noexcept {
    if (!mIsOpen || mChunks.empty()) {
        return false;
    }
    if (mCurrentChunkIndex < 0 || mCurrentChunkIndex >= static_cast<int>(mChunks.size())) {
        return true;
    }
    return mCurrentChunkIndex + 1 >= static_cast<int>(mChunks.size()) && !mChunkReader.hasRemainingActions();
}

std::optional<int> PlaybackArchiveReader::nextForcedSnapshotChunk() const noexcept {
    if (!mIsOpen || mChunkReader.hasRemainingActions() || mCurrentChunkIndex < 0) {
        return std::nullopt;
    }
    int const nextIndex = mCurrentChunkIndex + 1;
    if (nextIndex >= static_cast<int>(mChunks.size())) {
        return std::nullopt;
    }
    if (!mChunks[static_cast<std::size_t>(nextIndex)].forcePlaySnapshot) {
        return std::nullopt;
    }
    return nextIndex;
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

    auto isBatchEmpty = [&outBatch]() noexcept {
        return outBatch.packets.empty() && !outBatch.localCamera.has_value() && outBatch.entityMoves.empty()
            && outBatch.localViewSamples.empty() && outBatch.memorySounds.empty() && outBatch.modChannelDict.empty()
            && outBatch.modStateBaselines.empty() && outBatch.modData.empty() && outBatch.persistentChunks.empty()
            && outBatch.persistentBlockUpdates.empty() && outBatch.persistentBlockUpdateBatches.empty()
            && outBatch.persistentItemUpdates.empty();
    };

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
            break;
        }

        if (mCurrentChunkIndex + 1 < static_cast<int>(mChunks.size())) {
            int const  nextIndex          = mCurrentChunkIndex + 1;
            bool const nextForcesSnapshot = mChunks[static_cast<std::size_t>(nextIndex)].forcePlaySnapshot;
            if (!isBatchEmpty() && (nextForcesSnapshot || !outBatch.modData.empty())) {
                break;
            }
            if (!openChunk(nextIndex, error)) {
                return false;
            }
            auto dict                    = mChunkReader.readSnapshotModChannelDict();
            outBatch.resetModChannelDict = true;
            outBatch.modChannelDict      = std::move(dict);
            continue;
        }

        if (isBatchEmpty()) {
            reachedEnd = true;
            return true;
        }

        break;
    }

    // Actual timeline data can outlast the duration declared in metadata.
    int64_t const nextTick = static_cast<int64_t>(mCurrentTick) + 1;
    if (nextTick > std::numeric_limits<int>::max()) {
        outBatch = ReplayTickBatch{};
        setReaderError(error, "PlaybackArchiveReader: timeline tick overflow");
        return false;
    }
    outBatch.tickIndex = mCurrentTick;
    mCurrentTick       = static_cast<int>(nextTick);
    return true;
}

std::vector<int> PlaybackArchiveReader::scanDimensionTransitionTicks(std::string* error) {
    std::vector<int> transitions;
    if (!mIsOpen || mZip == nullptr) {
        setReaderError(error, "PlaybackArchiveReader: archive is not open");
        return transitions;
    }

    int64_t const maxTick          = static_cast<int64_t>(std::max(0, mTotalTicks));
    auto          recordTransition = [&](int64_t tick) {
        if (tick >= 0 && (mTotalTicks <= 0 || tick <= maxTick) && tick <= std::numeric_limits<int>::max()) {
            transitions.push_back(static_cast<int>(tick));
        }
    };

    bool    hasPrevCtx      = false;
    int32_t prevDimensionId = 0;

    if (mSnapshotContexts.size() != mChunks.size()) {
        mSnapshotContexts.assign(mChunks.size(), PlaybackSnapshotContext{});
    }

    for (std::size_t idx = 0; idx < mChunks.size(); ++idx) {
        ChunkDescriptor const& chunk = mChunks[idx];
        std::string            readError;
        auto const chunkBytes = mZip->readEntry(mFilePath, chunk.name, kMaxArchiveChunkOrCacheBytes, &readError);
        if (!chunkBytes) {
            setReaderError(
                error,
                readError.empty() ? "PlaybackArchiveReader: failed to read " + chunk.name : std::move(readError)
            );
            return {};
        }

        PlaybackChunkReader chunkReader;
        chunkReader.setUnknownFramePolicy(mUnknownFramePolicy);
        if (!chunkReader.open(*chunkBytes, error)) {
            return {};
        }

        PlaybackSnapshotContext ctx{};
        bool const              hasCtx = chunkReader.readSnapshotContextOnly(ctx);
        if (hasCtx && idx < mSnapshotContexts.size()) {
            mSnapshotContexts[idx] = ctx;
        }
        if (idx > 0 && (chunk.forcePlaySnapshot || (hasPrevCtx && hasCtx && prevDimensionId != ctx.dimensionId))) {
            recordTransition(chunk.startTick - 1);
        }
        if (hasCtx) {
            prevDimensionId = ctx.dimensionId;
            hasPrevCtx      = true;
        }

        chunkReader.rewindTimeline();
        DimensionTransitionSink sink;
        int64_t                 tick = chunk.startTick;
        while (true) {
            bool        reachedEnd = false;
            std::string chunkErr;
            if (!chunkReader.readUntilNextTick(sink, reachedEnd, &chunkErr)) {
                mDroppedUnknownFrames += chunkReader.takeDroppedUnknownFrames();
                setReaderError(error, std::move(chunkErr));
                return {};
            }
            if (sink.takeSawTransition()) {
                recordTransition(tick);
            }
            if (reachedEnd) {
                break;
            }
            if (++tick > std::numeric_limits<int>::max()) {
                mDroppedUnknownFrames += chunkReader.takeDroppedUnknownFrames();
                setReaderError(error, "PlaybackArchiveReader: timeline tick overflow");
                return {};
            }
        }
        mDroppedUnknownFrames += chunkReader.takeDroppedUnknownFrames();
    }

    std::sort(transitions.begin(), transitions.end());
    transitions.erase(std::unique(transitions.begin(), transitions.end()), transitions.end());
    return transitions;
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
    auto const         chunkBytes = mZip->readEntry(mFilePath, chunkName, kMaxArchiveChunkOrCacheBytes, &readError);
    if (!chunkBytes) {
        setReaderError(
            error,
            readError.empty() ? "PlaybackArchiveReader: failed to read " + chunkName : std::move(readError)
        );
        return false;
    }

    mDroppedUnknownFrames += mChunkReader.takeDroppedUnknownFrames();
    mChunkReader.setUnknownFramePolicy(mUnknownFramePolicy);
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

    // Even an empty split shard owns its index space. Only absent sub-chunk caches are unified.
    if (fallbackDir != nullptr && fallback != nullptr && primary.nextSliceIndex == 0) {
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

    std::string entryName = std::string(directoryName) + "/" + std::to_string(state.nextSliceIndex) + ".bin";
    auto        result    = mZip->readEntryDetailed(mFilePath, entryName, kMaxArchiveChunkOrCacheBytes);
    bool const  legacy    = result.status == ports::ZipEntryReadStatus::NotFound && state.nextSliceIndex == 0;
    if (legacy) {
        entryName = entryName == "sub_chunk_caches/0.bin" ? "sub_chunk_cache" : "level_chunk_cache";
        result    = mZip->readEntryDetailed(mFilePath, entryName, kMaxArchiveChunkOrCacheBytes);
    }
    if (result.status != ports::ZipEntryReadStatus::Ok) {
        outNotFound = result.status == ports::ZipEntryReadStatus::NotFound;
        setReaderError(
            error,
            result.error.empty() ? "PlaybackArchiveReader: failed to read " + entryName : std::move(result.error)
        );
        return false;
    }

    std::vector<std::string> decoded;
    auto const               bytesSpan =
        std::span<uint8_t const>(reinterpret_cast<uint8_t const*>(result.data.data()), result.data.size());
    if (!decodeChunkCache(bytesSpan, decoded)) {
        setReaderError(error, "PlaybackArchiveReader: failed to decode " + entryName);
        return false;
    }

    state.entries.reserve(state.entries.size() + decoded.size());
    for (auto& entry : decoded) {
        state.entries.push_back(std::move(entry));
    }
    state.exhausted = legacy;
    ++state.nextSliceIndex;
    return true;
}

} // namespace playback::core::format
