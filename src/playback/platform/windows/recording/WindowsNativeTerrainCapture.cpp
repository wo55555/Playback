#include "WindowsNativeTerrainCapture.h"

#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/platform/windows/game/compat/DimensionCompat.h"

#include "mc/deps/core/utility/BinaryStream.h"
#include "mc/network/MinecraftPacketIds.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/Packet.h"
#include "mc/network/packet/LevelChunkPacket.h"
#include "mc/network/packet/SubChunkPacket.h"
#include "mc/util/VarIntDataOutput.h"
#include "mc/world/item/SaveContextFactory.h"
#include "mc/world/level/SubChunkPos.h"
#include "mc/world/level/block/BedrockBlockNames.h"
#include "mc/world/level/block/Block.h"
#include "mc/world/level/chunk/ChunkSource.h"
#include "mc/world/level/chunk/LevelChunk.h"
#include "mc/world/level/chunk/SubChunk.h"
#include "mc/world/level/dimension/Dimension.h"

#include <atomic>
#include <iterator>
#include <limits>
#include <type_traits>
#include <utility>

namespace playback::platform::windows::recording {

namespace PacketIds = core::protocol::PacketIds;

WindowsNativeTerrainCapture::WindowsNativeTerrainCapture(ParallelRunner parallelRunner)
: mParallelRunner(std::move(parallelRunner)) {}

void WindowsNativeTerrainCapture::setParallelRunner(ParallelRunner parallelRunner) {
    std::scoped_lock lock(mMutex);
    mParallelRunner = std::move(parallelRunner);
}

ports::TerrainCaptureResult WindowsNativeTerrainCapture::handleBlobDependentTerrainPacket(
    uint16_t               packetId,
    std::string_view       payload,
    std::optional<int32_t> stagedDimensionId
) {
    using ports::TerrainCaptureDisposition;
    if (packetId == PacketIds::FullChunkData) {
        if (auto header = ports::packetCodec().parseLevelChunkHeader(payload)) {
            auto const dimensionId = std::optional<int32_t>{header->dimension}.value_or(stagedDimensionId.value_or(0));
            trackPendingPortableChunk(dimensionId, ChunkPos{header->chunkX, header->chunkZ});
            return {TerrainCaptureDisposition::DeferredForReconstruction, {}, {}};
        }
    } else if (packetId == PacketIds::SubChunkPacket) {
        ports::DecodedSubChunkPacket decoded;
        if (ports::packetCodec().parseSubChunkPacket(payload, decoded) && !decoded.entries.empty()) {
            std::scoped_lock lock(mMutex);
            auto&            columns = mPendingPortableChunks[decoded.dimension];
            for (auto const& entry : decoded.entries) columns.emplace(ChunkPos{entry.coord.x, entry.coord.z});
            return {TerrainCaptureDisposition::DeferredForReconstruction, {}, {}};
        }
    }
    return {TerrainCaptureDisposition::Failed, {}, {}};
}

void WindowsNativeTerrainCapture::trackPendingPortableChunk(int32_t dimensionId, ChunkPos const& pos) {
    std::scoped_lock lock(mMutex);
    mPendingPortableChunks[dimensionId].emplace(pos);
}

void WindowsNativeTerrainCapture::erasePendingPortableChunk(int32_t dimensionId, ChunkPos const& pos) {
    std::scoped_lock lock(mMutex);
    auto const       it = mPendingPortableChunks.find(dimensionId);
    if (it == mPendingPortableChunks.end()) return;
    it->second.erase(pos);
    if (it->second.empty()) mPendingPortableChunks.erase(it);
}

void WindowsNativeTerrainCapture::onDimensionChanged(int32_t oldDimensionId) {
    std::scoped_lock lock(mMutex);
    mPendingPortableChunks.erase(oldDimensionId);
}

void WindowsNativeTerrainCapture::recordCompletedChunk(ChunkPos const& pos, Dimension const& dimension) {
    auto const dimensionId = game::compat::dimensionIdValue(dimension.getDimensionId());
    {
        std::scoped_lock lock(mMutex);
        auto const       it = mPendingPortableChunks.find(dimensionId);
        if (it == mPendingPortableChunks.end() || !it->second.contains(pos)) return;
    }

    if (!dimension.mChunkSource) return;
    auto chunk = dimension.mChunkSource->getExistingChunk(pos);
    if (!chunk || chunk->mIsEmptyClientChunk
        || chunk->mLoadState->load(std::memory_order_acquire) != ChunkState::Loaded) {
        return;
    }
    auto const minHeight = static_cast<int>(dimension.mHeightRange->mMin);
    auto const maxHeight = static_cast<int>(dimension.mHeightRange->mMax);
    if (minHeight % 16 != 0 || maxHeight <= minHeight
        || static_cast<size_t>((maxHeight - minHeight) / 16) != static_cast<size_t>(dimension.getHeightInSubchunks())
        || chunk->mSubChunks->empty()) {
        return;
    }

    // Recheck after calling the engine without the capture lock.
    std::scoped_lock lock(mMutex);
    auto const       it = mPendingPortableChunks.find(dimensionId);
    if (it == mPendingPortableChunks.end() || !it->second.contains(pos)) return;
    auto& queue = mStagedDimensionId == dimensionId ? mStagedDeferredChunks : mDeferredCompletedChunks;
    queue.push_back({pos, dimensionId, minHeight / 16, std::move(chunk)});
    it->second.erase(pos);
    if (it->second.empty()) mPendingPortableChunks.erase(it);
}

std::string WindowsNativeTerrainCapture::encodePersistentColumnFromPackets(
    ChunkPos const&         pos,
    int32_t                 dimensionId,
    int                     minimumSubChunkY,
    LevelChunkPacket const& levelPacket,
    SubChunkPacket const&   subChunkPacket
) {
    core::format::PersistentChunkColumn persistentCol;
    persistentCol.chunkX           = pos.x;
    persistentCol.chunkZ           = pos.z;
    persistentCol.dimensionId      = dimensionId;
    persistentCol.minimumSubChunkY = minimumSubChunkY;
    persistentCol.biomesAndBorders = *levelPacket.mSerializedChunk;

    auto const& subChunkData = *subChunkPacket.mSubChunkData;
    persistentCol.subChunks.reserve(subChunkData.size());
    for (auto const& data : subChunkData) {
        core::format::PersistentSubChunkData persistentSub;
        auto const&                          offset = *data.mSubChunkPosOffset;
        persistentSub.offsetX                       = static_cast<int8_t>(offset.mX);
        persistentSub.offsetY                       = static_cast<int8_t>(offset.mY);
        persistentSub.offsetZ                       = static_cast<int8_t>(offset.mZ);
        persistentSub.allAir = static_cast<SubChunkPacket::SubChunkRequestResult const&>(data.mResult)
                            == SubChunkPacket::SubChunkRequestResult::SuccessAllAir;

        [&](auto const& serializedSub) {
            if constexpr (requires { serializedSub.has_value(); }) {
                if (serializedSub.has_value()) persistentSub.serializedSubChunk = *serializedSub;
            } else {
                persistentSub.serializedSubChunk = serializedSub;
            }
        }(*data.mSerializedSubChunk);

        auto const& hm      = *data.mHeightMapData;
        auto const  rawType = static_cast<int>(hm.mHeightMapType);
        persistentSub.heightMapType =
            (rawType >= 0 && rawType <= 3) ? static_cast<int8_t>(rawType) : static_cast<int8_t>(0);
        if (persistentSub.heightMapType == 1) {
            [&](auto const& hmValue) {
                if constexpr (requires { hmValue.has_value(); }) {
                    if (hmValue.has_value()) {
                        persistentSub.heightMapBytes.assign(reinterpret_cast<char const*>(hmValue->data()), 256);
                    } else {
                        persistentSub.heightMapType = 0;
                    }
                } else {
                    persistentSub.heightMapBytes.assign(reinterpret_cast<char const*>(hmValue.data()), 256);
                }
            }(*hm.mSubchunkHeightMap);
        }
        persistentCol.subChunks.push_back(std::move(persistentSub));
    }
    return core::format::encodePersistentChunkColumn(persistentCol);
}

bool WindowsNativeTerrainCapture::serializeDeferredCompletedChunk(
    DeferredCompletedChunk const& job,
    Block const&                  air,
    SaveContext const&            saveContext,
    std::string&                  levelChunkPayload,
    std::string&                  subChunkPayload,
    std::string&                  persistentChunkPayload
) {
    auto const& pos   = job.pos;
    auto const& chunk = *job.chunk;
    if (chunk.mIsEmptyClientChunk || chunk.mLoadState->load(std::memory_order_acquire) != ChunkState::Loaded) {
        return false;
    }

    auto levelBase = MinecraftPackets::createPacket(MinecraftPacketIds::FullChunkData);
    auto subBase   = MinecraftPackets::createPacket(MinecraftPacketIds::SubChunkPacket);
    if (!levelBase || !subBase || levelBase->getId() != MinecraftPacketIds::FullChunkData
        || subBase->getId() != MinecraftPacketIds::SubChunkPacket) {
        return false;
    }

    auto const dimension  = game::compat::makeDimensionType(job.dimensionId);
    auto&      level      = static_cast<LevelChunkPacket&>(*levelBase);
    level.mPos            = pos;
    level.mDimensionId    = dimension;
    level.mCacheEnabled   = false;
    level.mSubChunksCount = 0;
    [](auto& pkt) {
        if constexpr (requires { pkt.mClientNeedsToRequestSubchunks; }) {
            pkt.mClientNeedsToRequestSubchunks = true;
        }
        if constexpr (requires { pkt.mClientRequestSubChunkLimit; }) {
            pkt.mClientRequestSubChunkLimit = -1;
        }
    }(level);
    level.mCacheMetadata->clear();

    BinaryStream     levelPayload;
    VarIntDataOutput levelOutput(levelPayload);
    chunk.serializeBiomes(levelOutput);
    if (!chunk.serializeBorderBlocks(levelOutput)) levelOutput.writeByte(0);
    level.mSerializedChunk = std::move(levelPayload.mBuffer);

    auto const& subChunks         = *chunk.mSubChunks;
    auto&       subChunkPacket    = static_cast<SubChunkPacket&>(*subBase);
    subChunkPacket.mCacheEnabled  = false;
    subChunkPacket.mDimensionType = dimension;
    subChunkPacket.mCenterPos     = SubChunkPos{pos.x, job.minimumSubChunkY, pos.z};
    subChunkPacket.mSubChunkData->clear();
    subChunkPacket.mSubChunkData->reserve(subChunks.size());

    for (auto const& subChunk : subChunks) {
        if (subChunk.isPlaceHolderSubChunk()) continue;
        if (subChunk.mSubChunkState != SubChunk::SubChunkState::Normal
            && subChunk.mSubChunkState != SubChunk::SubChunkState::RequestFinished
            && subChunk.mSubChunkState != SubChunk::SubChunkState::ProcessedSubChunk) {
            continue;
        }

        int const actualAbsoluteY = static_cast<int>(static_cast<schar>(subChunk.mAbsoluteIndex));
        int const relativeY       = actualAbsoluteY - job.minimumSubChunkY;
        if (relativeY < std::numeric_limits<schar>::min() || relativeY > std::numeric_limits<schar>::max()) continue;

        BinaryStream   serializedSubChunk;
        constexpr bool optionalBlobId =
            !std::is_integral_v<std::remove_cvref_t<decltype(SubChunkPacket::SubChunkPacketData::mBlobId)>>;
        bool const allAir = !optionalBlobId && subChunk.isUniform(air);
        if (!allAir) {
            VarIntDataOutput subChunkOutput(serializedSubChunk);
            subChunk.serialize(subChunkOutput, false);
        }
        VarIntDataOutput blockActorOutput(serializedSubChunk);
        chunk.serializeBlockEntitiesForSubChunk(
            blockActorOutput,
            SubChunkPos{pos.x, actualAbsoluteY, pos.z},
            saveContext
        );

        SubChunkPacket::SubChunkPosOffset offset{};
        offset.mY         = static_cast<schar>(relativeY);
        auto const result = allAir ? SubChunkPacket::SubChunkRequestResult::SuccessAllAir
                                   : SubChunkPacket::SubChunkRequestResult::Success;
        subChunkPacket.mSubChunkData->emplace_back(offset, result);
        auto& data               = subChunkPacket.mSubChunkData->back();
        data.mSerializedSubChunk = std::move(serializedSubChunk.mBuffer);
        [](auto& d) {
            if constexpr (!std::is_integral_v<std::remove_cvref_t<decltype(d.mBlobId)>>) {
                d.mBlobId = std::nullopt;
            } else {
                d.mBlobId = 0;
            }
        }(data);
        chunk.populateHeightMapDataForSubChunkPacket(static_cast<short>(actualAbsoluteY), data);
    }

    persistentChunkPayload =
        encodePersistentColumnFromPackets(pos, job.dimensionId, job.minimumSubChunkY, level, subChunkPacket);
    BinaryStream levelStream;
    level.write(levelStream);
    levelChunkPayload = std::move(levelStream.mBuffer);

    subChunkPayload.clear();
    if (!subChunkPacket.mSubChunkData->empty()) {
        BinaryStream subChunkStream;
        subChunkPacket.write(subChunkStream);
        subChunkPayload = std::move(subChunkStream.mBuffer);
    }
    return true;
}

void WindowsNativeTerrainCapture::drainReconstructedTerrain(
    std::vector<core::format::SerializedPacket>& packets,
    std::vector<std::string>&                    persistentChunks
) {
    std::vector<DeferredCompletedChunk> deferred;
    ParallelRunner                      runner;
    {
        std::scoped_lock lock(mMutex);
        for (auto& chunk : mCommittedPersistentChunks) persistentChunks.push_back(std::move(chunk));
        mCommittedPersistentChunks.clear();
        if (mDeferredCompletedChunks.empty()) return;
        runner = mParallelRunner;
        deferred.swap(mDeferredCompletedChunks);
    }

    auto air = Block::tryGetFromRegistry(BedrockBlockNames::Air());
    if (!air) return;
    struct Result {
        std::string levelChunk;
        std::string subChunk;
        std::string persistentChunk;
        bool        ok{};
    };
    std::vector<Result> results(deferred.size());
    std::atomic<size_t> nextJob{0};
    auto                work = [&deferred, &results, &nextJob, air]() {
        auto saveContext = SaveContextFactory::createNetworkSaveContext();
        if (!saveContext) return;
        for (size_t index = nextJob.fetch_add(1, std::memory_order_relaxed); index < deferred.size();
             index        = nextJob.fetch_add(1, std::memory_order_relaxed)) {
            auto& result = results[index];
            try {
                result.ok = serializeDeferredCompletedChunk(
                    deferred[index],
                    *air,
                    *saveContext,
                    result.levelChunk,
                    result.subChunk,
                    result.persistentChunk
                );
            } catch (...) {
                // A failed column must not publish partial packets or stop the remaining jobs.
                result.ok = false;
            }
        }
    };
    if (runner) runner(deferred.size() - 1, work);
    else work();

    auto append = [&packets](uint16_t id, std::string&& payload) {
        for (auto const& packet : packets) {
            if (packet.packetId == id && packet.payload == payload) return;
        }
        packets.push_back({id, std::move(payload)});
    };
    for (size_t i = 0; i < results.size(); ++i) {
        auto& result = results[i];
        if (!result.ok) continue;
        append(PacketIds::FullChunkData, std::move(result.levelChunk));
        if (!result.subChunk.empty()) append(PacketIds::SubChunkPacket, std::move(result.subChunk));
        if (!result.persistentChunk.empty()) {
            std::scoped_lock lock(mMutex);
            auto& queue = mStagedDimensionId == deferred[i].dimensionId ? mStagedPersistentChunks : persistentChunks;
            queue.push_back(std::move(result.persistentChunk));
        }
    }
}

void WindowsNativeTerrainCapture::clearStagingLocked() {
    mStagedDeferredChunks.clear();
    mStagedPersistentChunks.clear();
    mStagedDimensionId.reset();
}

void WindowsNativeTerrainCapture::beginDimensionTransitionStaging(int32_t targetDimensionId) {
    std::scoped_lock lock(mMutex);
    if (mStagedDimensionId != targetDimensionId) clearStagingLocked();
    mStagedDimensionId = targetDimensionId;
}

void WindowsNativeTerrainCapture::abortDimensionTransitionStaging() {
    std::scoped_lock lock(mMutex);
    clearStagingLocked();
}

void WindowsNativeTerrainCapture::commitDimensionTransition(int32_t confirmedDimensionId) {
    std::scoped_lock lock(mMutex);
    if (mStagedDimensionId == confirmedDimensionId) {
        mDeferredCompletedChunks.insert(
            mDeferredCompletedChunks.begin(),
            std::make_move_iterator(mStagedDeferredChunks.begin()),
            std::make_move_iterator(mStagedDeferredChunks.end())
        );
        for (auto& chunk : mStagedPersistentChunks) mCommittedPersistentChunks.push_back(std::move(chunk));
    }
    clearStagingLocked();
}

void WindowsNativeTerrainCapture::clear() {
    std::scoped_lock lock(mMutex);
    mPendingPortableChunks.clear();
    mDeferredCompletedChunks.clear();
    mCommittedPersistentChunks.clear();
    clearStagingLocked();
}

} // namespace playback::platform::windows::recording
