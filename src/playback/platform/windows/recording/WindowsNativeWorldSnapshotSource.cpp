#include "WindowsNativeWorldSnapshotSource.h"

#include "WindowsChunkMutationBarrier.h"
#include "WindowsNativeSnapshotState.h"
#include "WindowsNativeTerrainCapture.h"
#include "WindowsSnapshotEntitySerializer.h"

#include "playback/core/protocol/PacketIds.h"
#include "playback/platform/windows/game/Services.h"
#include "playback/platform/windows/game/compat/ClientLevelCompat.h"
#include "playback/platform/windows/game/compat/DimensionCompat.h"

#include "ll/api/thread/ThreadPoolExecutor.h"
#include "mc/client/game/ClientInstance.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/deps/core/utility/BinaryStream.h"
#include "mc/entity/components/DimensionStateComponent.h"
#include "mc/entity/components/LoadingStateComponent.h"
#include "mc/network/MinecraftPacketIds.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/Packet.h"
#include "mc/network/packet/ItemData.h"
#include "mc/network/packet/ItemRegistryPacket.h"
#include "mc/network/packet/LevelChunkPacket.h"
#include "mc/network/packet/SubChunkPacket.h"
#include "mc/util/VarIntDataOutput.h"
#include "mc/world/item/SaveContextFactory.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/SubChunkPos.h"
#include "mc/world/level/block/BedrockBlockNames.h"
#include "mc/world/level/block/Block.h"
#include "mc/world/level/chunk/ChunkSource.h"
#include "mc/world/level/chunk/LevelChunk.h"
#include "mc/world/level/chunk/SubChunk.h"
#include "mc/world/level/dimension/Dimension.h"
#include "mc/world/level/storage/LevelData.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <exception>
#include <latch>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace playback::platform::windows::recording {

namespace {

using Status                                 = ports::RecordingSnapshotStatus;
constexpr int  MaxSlices                     = 100;
constexpr auto ChunkRotationBarrierTimeout   = std::chrono::milliseconds{8000};
constexpr auto InitialSnapshotBarrierTimeout = std::chrono::milliseconds{2000};
// The longest the snapshot of a new dimension waits for the game's loading screen to go.
constexpr auto DimensionLoadingTimeout = std::chrono::seconds{30};

// Client thread time one rotation slice may block a tick for.
constexpr uint64_t RotationSliceBudgetNs = 8'000'000;

// One worker per core; the calling thread takes the last share.
size_t workerPoolThreads() { return std::max(1u, std::thread::hardware_concurrency()) - 1; }

uint64_t steadyNowNs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count()
    );
}

uint64_t mixFingerprint(uint64_t hash, uint64_t value) {
    return hash ^ (value + 0x9e3779b97f4a7c15ull + (hash << 6) + (hash >> 2));
}

uint64_t packDirtyTicks(DirtyTicksCounter const& counter) {
    return static_cast<uint32_t>(counter.totalTime) | (uint64_t{static_cast<uint32_t>(counter.lastChange)} << 32);
}

// Engine state that moves when a subchunk's blocks change or its block storage is replaced.
uint64_t fingerprintSubChunks(LevelChunk const& chunk) {
    auto const& subChunks = *chunk.mSubChunks;
    uint64_t    hash      = subChunks.size();
    for (auto const& subChunk : subChunks) {
        auto const& blocks = subChunk.mBlocksReadPtr;
        hash               = mixFingerprint(hash, packDirtyTicks(*subChunk.mDirtyTicksCounter));
        hash               = mixFingerprint(hash, static_cast<uint64_t>(subChunk.mSubChunkState));
        hash               = mixFingerprint(hash, reinterpret_cast<uintptr_t>(blocks[0]));
        hash               = mixFingerprint(hash, reinterpret_cast<uintptr_t>(blocks[1]));
        hash               = mixFingerprint(hash, subChunk.mHash);
        hash               = mixFingerprint(hash, static_cast<uint64_t>(subChunk.mHashDirty));
        hash               = mixFingerprint(hash, static_cast<uint64_t>(static_cast<uint8_t>(subChunk.mAbsoluteIndex)));
    }
    return hash;
}

uint64_t fingerprintChunk(LevelChunk const& chunk) {
    uint64_t hash = 0;
    for (auto const& counter : chunk.mFullChunkDirtyTicksCounters) {
        hash = mixFingerprint(hash, packDirtyTicks(counter.get()));
    }
    return hash;
}

std::string
snapshotFailure(ChunkPos const& pos, std::optional<int> subChunkY, std::string_view stage, std::string_view reason) {
    std::ostringstream stream;
    stream << "Chunk snapshot failed at column (" << pos.x << ", " << pos.z << ')';
    if (subChunkY) stream << ", subchunk Y " << *subChunkY;
    stream << " during " << stage << ": " << reason;
    return stream.str();
}

struct SnapshotColumn {
    ChunkPos                    pos;
    std::shared_ptr<LevelChunk> chunk;
    // A copy, so a background job never reads the live cache.
    std::optional<SnapshotColumnCacheEntry> cached;
    bool                                    packetDirty{};
};
struct SnapshotColumnResult {
    std::shared_ptr<LevelChunkPacket> levelChunk;
    std::shared_ptr<SubChunkPacket>   subChunk;
    std::string                       persistentChunk;
    // Read before serializing, so a change that lands during serialization shows up as a mismatch.
    uint64_t    subChunkFingerprint{};
    uint64_t    chunkFingerprint{};
    std::string error;
    bool        done{};
};

} // namespace

struct WindowsNativeWorldSnapshotSource::SnapshotColumnsJob {
    LocalPlayer*                      player{};
    ports::LivePose                   view{};
    ports::RecordingCameraSample      camera{};
    DimensionType                     dimension{};
    int                               minHeight{};
    int                               maxHeight{};
    std::string                       dimensionName;
    Block const*                      air{};
    std::vector<SnapshotColumn>       columns;
    std::vector<SnapshotColumnResult> results;
    // Dirty marks this capture consumed; they go back to the pending set unless the snapshot commits.
    std::unordered_set<ChunkPos> dirtyTaken;
    bool                         finalPass{};
    bool                         initial{};
    std::atomic<size_t>          next{0};
    std::atomic<uint64_t>        sliceDeadlineNs{0}; // 0 means no deadline
    // Sliced jobs only: pool threads that join the client thread in each slice.
    size_t                       sliceHelpers{};
    int                          slices{};
    uint64_t                     sliceMaxNs{};
    std::unordered_set<ChunkPos> backgroundDirty;

    std::unordered_map<ChunkPos, SnapshotColumnCacheEntry> makeCache() const {
        std::unordered_map<ChunkPos, SnapshotColumnCacheEntry> cache;
        cache.reserve(columns.size());
        for (size_t i = 0; i < columns.size(); ++i) {
            auto const& result = results[i];
            if (!result.done || !result.error.empty()) continue;
            cache.emplace(
                columns[i].pos,
                SnapshotColumnCacheEntry{
                    columns[i].chunk,
                    result.subChunkFingerprint,
                    result.chunkFingerprint,
                    result.levelChunk,
                    result.subChunk,
                    result.persistentChunk
                }
            );
        }
        return cache;
    }
};

WindowsNativeWorldSnapshotSource::WindowsNativeWorldSnapshotSource(
    WindowsNativeSnapshotState&      snapshotState,
    ports::INativeViewSampler const& viewSampler
)
: mSnapshotState(snapshotState),
  mViewSampler(viewSampler) {}

WindowsNativeWorldSnapshotSource::~WindowsNativeWorldSnapshotSource() { releaseWorkerPool(); }

void WindowsNativeWorldSnapshotSource::resetSession() {
    discardRotationSnapshot();
    mSnapshotFailure.clear();
    mLongestSnapshotStall = {};
    mSnapshotState.invalidateSnapshotCache();
    mSnapshotState.markDimensionEnteredNow();
}

void WindowsNativeWorldSnapshotSource::onRecordingStarted(ports::RecordingSessionIdentity const&) { resetSession(); }
void WindowsNativeWorldSnapshotSource::onRecordingStopped() { resetSession(); }
void WindowsNativeWorldSnapshotSource::onRecordingAborted() { resetSession(); }

std::optional<core::format::SerializedPacket> WindowsNativeWorldSnapshotSource::synthesizeItemRegistryPacket() const {
    try {
        auto serialize = [](Level& level) -> std::optional<core::format::SerializedPacket> {
            auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::ItemRegistryPacket);
            if (!packet || packet->getId() != MinecraftPacketIds::ItemRegistryPacket) return std::nullopt;
            *static_cast<ItemRegistryPacket&>(*packet).mItems = ItemData::fromItemRegistry(level.getItemRegistry());
            BinaryStream stream;
            packet->write(stream);
            return core::format::SerializedPacket{
                core::protocol::PacketIds::ItemRegistryPacket,
                std::move(stream.mBuffer)
            };
        };
        if (auto level = game::clientLevel()) return serialize(*level);
        auto client = game::clientInstance();
        if (auto* player = client ? client->getLocalPlayer() : nullptr) return serialize(player->getLevel());
    } catch (...) {
        return std::nullopt;
    }
    return std::nullopt;
}

bool WindowsNativeWorldSnapshotSource::isInWorldForThumbnail() const noexcept {
    auto clientInstance = playback::game::clientInstance();
    return clientInstance && clientInstance->isInWorldAndNotShowingAnyMenuScreens();
}

std::string WindowsNativeWorldSnapshotSource::currentWorldName() const {
    if (auto level = playback::game::clientLevel()) {
        return level->getLevelData().mLevelName;
    }
    return {};
}

void WindowsNativeWorldSnapshotSource::releaseWorkerPool() { mWorkerPool.reset(); }

void WindowsNativeWorldSnapshotSource::runParallel(size_t helpers, std::function<void()> const& work) {
    helpers = std::min(helpers, workerPoolThreads());
    if (helpers > 0 && !mWorkerPool) {
        mWorkerPool = std::make_unique<ll::thread::ThreadPoolExecutor>("playback_worker", workerPoolThreads());
    }
    // Shared so a task can still touch the latch after the waiter has returned.
    auto const done = std::make_shared<std::latch>(static_cast<std::ptrdiff_t>(helpers));
    for (size_t submitted = 0; submitted < helpers; ++submitted) {
        try {
            mWorkerPool->execute([&work, done] {
                struct CountDown {
                    std::latch& latch;
                    ~CountDown() { latch.count_down(); }
                } countDown{*done};
                work();
            });
        } catch (...) {
            done->count_down(static_cast<std::ptrdiff_t>(helpers - submitted));
            break;
        }
    }
    try {
        work();
    } catch (...) {
        done->wait();
        throw;
    }
    done->wait();
}

Status WindowsNativeWorldSnapshotSource::prepareSnapshotColumns(
    SnapshotColumnsJob&       job,
    SnapshotColumnsJob const* background
) {
    auto const barrierTimeout = job.initial ? InitialSnapshotBarrierTimeout : ChunkRotationBarrierTimeout;
    auto       clientInstance = playback::game::clientInstance();
    auto*      localPlayer    = clientInstance ? clientInstance->getLocalPlayer() : nullptr;
    if (!localPlayer) {
        mSnapshotFailure = "The local player is not ready for a chunk snapshot";
        return Status::NotReady;
    }

    auto const dimension = localPlayer->getDimensionId();
    auto&      columns   = job.columns;
    Dimension* capturedDimension{};

    // The barrier only has to cover the storage walk; holding shared_ptrs keeps the columns alive for serialization.
    {
        auto mutationGuard = ChunkMutationBarrier::capture(barrierTimeout);
        if (!mutationGuard) {
            mSnapshotFailure = "Unable to acquire the chunk mutation barrier";
            return Status::NotReady;
        }

        auto* guardedPlayer = clientInstance->getLocalPlayer();
        if (guardedPlayer != localPlayer || !guardedPlayer || guardedPlayer->getDimensionId() != dimension) {
            mSnapshotFailure = "The player or dimension changed while acquiring the chunk mutation barrier";
            return Status::NotReady;
        }

        capturedDimension = &guardedPlayer->getDimension();
        if (!capturedDimension->mChunkSource) return Status::NotReady;
        job.dirtyTaken = mSnapshotState.takeDirtyColumns();

        auto const& storage = capturedDimension->mChunkSource->getStorage();
        columns.reserve(storage.size());
        for (auto const& [pos, weakChunk] : storage) {
            auto chunk = weakChunk.lock();
            if (!chunk || chunk->mIsEmptyClientChunk
                || chunk->mLoadState->load(std::memory_order_acquire) != ChunkState::Loaded) {
                continue;
            }
            columns.push_back(SnapshotColumn{pos, std::move(chunk)});
        }
    }

    // A dimension change arrives before its columns load; retry instead of storing a snapshot with no terrain.
    if (columns.empty()) {
        mSnapshotFailure = "No loaded columns are available for a chunk snapshot yet";
        return Status::NotReady;
    }

    auto& dimensionObject = *capturedDimension;

    auto const& position = localPlayer->getPosition();
    auto const& rotation = localPlayer->getRotation();
    auto const  view     = ports::LivePose{
             .x     = position.x,
             .y     = position.y,
             .z     = position.z,
             .yaw   = rotation.y,
             .pitch = rotation.x,
             .valid = true
    };
    auto const camera = mViewSampler.captureCameraSample(nullptr).value_or(ports::RecordingCameraSample{});
    auto const center = SubChunkPos{
        static_cast<int>(std::floor(view.x / 16.0f)),
        static_cast<int>(std::floor(view.y / 16.0f)),
        static_cast<int>(std::floor(view.z / 16.0f))
    };

    std::sort(columns.begin(), columns.end(), [&center](auto const& left, auto const& right) {
        auto leftX         = left.pos.x - center.x;
        auto leftZ         = left.pos.z - center.z;
        auto rightX        = right.pos.x - center.x;
        auto rightZ        = right.pos.z - center.z;
        auto leftDistance  = leftX * leftX + leftZ * leftZ;
        auto rightDistance = rightX * rightX + rightZ * rightZ;
        if (leftDistance != rightDistance) return leftDistance < rightDistance;
        if (left.pos.x != right.pos.x) return left.pos.x < right.pos.x;
        return left.pos.z < right.pos.z;
    });

    auto air = Block::tryGetFromRegistry(BedrockBlockNames::Air());
    if (!air) {
        mSnapshotFailure = "Unable to resolve the engine air block for a chunk snapshot";
        return Status::Failed;
    }

    auto const dimensionMinHeight = static_cast<int>(dimensionObject.mHeightRange->mMin);
    auto const dimensionMaxHeight = static_cast<int>(dimensionObject.mHeightRange->mMax);
    auto const expectedSubChunks  = static_cast<size_t>(dimensionObject.getHeightInSubchunks());
    if (dimensionMinHeight % 16 != 0 || dimensionMaxHeight <= dimensionMinHeight
        || static_cast<size_t>((dimensionMaxHeight - dimensionMinHeight) / 16) != expectedSubChunks) {
        mSnapshotFailure = "The current dimension has an invalid subchunk height range";
        return Status::Failed;
    }

    job.player        = localPlayer;
    job.view          = view;
    job.camera        = camera;
    job.dimension     = dimension;
    job.minHeight     = dimensionMinHeight;
    job.maxHeight     = dimensionMaxHeight;
    job.dimensionName = *dimensionObject.mName;
    job.air           = &*air;
    // Only marks newer than the background pass force a second serialization.
    auto const reuse = [&](auto const& cache) {
        for (auto& column : columns) {
            auto const it = cache.find(column.pos);
            if (it == cache.end() || it->second.chunk != column.chunk) continue;
            column.cached      = it->second;
            column.packetDirty = job.dirtyTaken.contains(column.pos)
                              || (!background && mSnapshotState.carriedDirtyColumns().contains(column.pos));
        }
    };
    if (background) {
        if (background->dimension == dimension) reuse(background->makeCache());
    } else if (mSnapshotState.columnCacheDimension() == game::compat::dimensionIdValue(dimension)) {
        reuse(mSnapshotState.columnCache());
    }
    auto const threads =
        std::min(columns.size(), static_cast<size_t>(std::max(1u, std::thread::hardware_concurrency() / 2)));
    job.sliceHelpers = threads - 1;
    job.results.resize(columns.size());
    return Status::Ready;
}

void WindowsNativeWorldSnapshotSource::serializeSnapshotColumns(SnapshotColumnsJob& job) {
    auto const&  columns            = job.columns;
    size_t const numColumns         = columns.size();
    auto const   dimension          = job.dimension;
    auto const   dimensionMinHeight = job.minHeight;
    auto const*  air                = job.air;

    auto saveContext = SaveContextFactory::createNetworkSaveContext();
    if (!saveContext) {
        auto const ci = job.next.fetch_add(1, std::memory_order_relaxed);
        if (ci < numColumns) job.results[ci].error = "Unable to create a network SaveContext for block actors";
        return;
    }

    // Column cost varies a lot with terrain, so workers claim columns one at a time instead of fixed ranges.
    while (true) {
        auto const deadline = job.sliceDeadlineNs.load(std::memory_order_relaxed);
        if (deadline != 0 && steadyNowNs() >= deadline) return;
        size_t const ci = job.next.fetch_add(1, std::memory_order_relaxed);
        if (ci >= numColumns) return;

        auto&       result = job.results[ci];
        auto const& column = columns[ci];
        auto const& pos    = column.pos;
        auto&       chunk  = *column.chunk;

        if (chunk.mIsEmptyClientChunk || chunk.mLoadState->load(std::memory_order_acquire) != ChunkState::Loaded) {
            result.error = snapshotFailure(pos, std::nullopt, "starting column serialization", "chunk unloaded");
            continue;
        }

        auto const& subChunks = *chunk.mSubChunks;
        if (subChunks.empty()) {
            result.error = snapshotFailure(pos, std::nullopt, "validating slots", "no subchunk slots");
            continue;
        }

        {
            // Read before serializing, so a change that lands during serialization shows up next time.
            result.subChunkFingerprint = fingerprintSubChunks(chunk);
            result.chunkFingerprint    = fingerprintChunk(chunk);
            auto const* cached         = column.cached ? &*column.cached : nullptr;
            if (cached && !column.packetDirty && cached->subChunkFingerprint == result.subChunkFingerprint
                && cached->chunkFingerprint == result.chunkFingerprint) {
                result.levelChunk      = cached->levelChunk;
                result.subChunk        = cached->subChunk;
                result.persistentChunk = cached->persistentChunk;
                result.done            = true;
                continue;
            }

            std::string stage = "creating LevelChunkPacket";
            try {
                auto levelBase = MinecraftPackets::createPacket(MinecraftPacketIds::FullChunkData);
                if (!levelBase || levelBase->getId() != MinecraftPacketIds::FullChunkData) {
                    result.error =
                        snapshotFailure(pos, std::nullopt, stage, "native packet factory returned wrong type");
                    continue;
                }
                auto level = std::static_pointer_cast<LevelChunkPacket>(std::move(levelBase));

                level->mPos            = pos;
                level->mDimensionId    = dimension;
                level->mCacheEnabled   = false;
                level->mSubChunksCount = 0;
                [](auto& pkt) {
                    if constexpr (requires { pkt.mClientNeedsToRequestSubchunks; }) {
                        pkt.mClientNeedsToRequestSubchunks = true;
                    }
                }(*level);
                level->mClientRequestSubChunkLimit = -1;
                level->mCacheMetadata->clear();

                stage = "serializing biome and border data";
                BinaryStream     levelPayload;
                VarIntDataOutput levelOutput(levelPayload);
                chunk.serializeBiomes(levelOutput);
                if (!chunk.serializeBorderBlocks(levelOutput)) levelOutput.writeByte(0);
                level->mSerializedChunk = std::move(levelPayload.mBuffer);

                stage             = "creating SubChunkPacket";
                auto subChunkBase = MinecraftPackets::createPacket(MinecraftPacketIds::SubChunkPacket);
                if (!subChunkBase || subChunkBase->getId() != MinecraftPacketIds::SubChunkPacket) {
                    result.error =
                        snapshotFailure(pos, std::nullopt, stage, "native packet factory returned wrong type");
                    continue;
                }
                auto      subChunkPacket   = std::static_pointer_cast<SubChunkPacket>(std::move(subChunkBase));
                int const minimumSubChunkY = dimensionMinHeight / 16;

                subChunkPacket->mCacheEnabled  = false;
                subChunkPacket->mDimensionType = dimension;
                subChunkPacket->mCenterPos     = SubChunkPos{pos.x, minimumSubChunkY, pos.z};
                subChunkPacket->mSubChunkData->clear();
                subChunkPacket->mSubChunkData->reserve(subChunks.size());

                for (size_t index = 0; index < subChunks.size(); ++index) {
                    auto const& subChunk        = subChunks[index];
                    int const   actualAbsoluteY = static_cast<int>(static_cast<schar>(subChunk.mAbsoluteIndex));
                    stage                       = "validating subchunk slot";

                    if (subChunk.isPlaceHolderSubChunk()) continue;
                    if (subChunk.mSubChunkState != SubChunk::SubChunkState::Normal
                        && subChunk.mSubChunkState != SubChunk::SubChunkState::RequestFinished
                        && subChunk.mSubChunkState != SubChunk::SubChunkState::ProcessedSubChunk) {
                        continue;
                    }

                    int const relativeY = actualAbsoluteY - minimumSubChunkY;
                    if (relativeY < std::numeric_limits<schar>::min()
                        || relativeY > std::numeric_limits<schar>::max()) {
                        result.error =
                            snapshotFailure(pos, actualAbsoluteY, stage, "subchunk offset is outside the packet range");
                        break;
                    }

                    BinaryStream   serializedSubChunk;
                    constexpr bool optionalBlobId =
                        !std::is_integral_v<std::remove_cvref_t<decltype(SubChunkPacket::SubChunkPacketData::mBlobId)>>;
                    bool const allAir = !optionalBlobId && subChunk.isUniform(*air);

                    if (!allAir) {
                        stage = "serializing subchunk";
                        VarIntDataOutput subChunkOutput(serializedSubChunk);
                        subChunk.serialize(subChunkOutput, false);
                    }

                    stage = "serializing block actors";
                    {
                        VarIntDataOutput blockActorOutput(serializedSubChunk);
                        chunk.serializeBlockEntitiesForSubChunk(
                            blockActorOutput,
                            SubChunkPos{pos.x, actualAbsoluteY, pos.z},
                            *saveContext
                        );
                    }

                    SubChunkPacket::SubChunkPosOffset offset{};
                    offset.mX             = 0;
                    offset.mY             = static_cast<schar>(relativeY);
                    offset.mZ             = 0;
                    auto const resultFlag = allAir ? SubChunkPacket::SubChunkRequestResult::SuccessAllAir
                                                   : SubChunkPacket::SubChunkRequestResult::Success;
                    subChunkPacket->mSubChunkData->emplace_back(offset, resultFlag);
                    auto& data               = subChunkPacket->mSubChunkData->back();
                    data.mSerializedSubChunk = std::move(serializedSubChunk.mBuffer);
                    [](auto& d) {
                        if constexpr (!std::is_integral_v<std::remove_cvref_t<decltype(d.mBlobId)>>) {
                            d.mBlobId = std::nullopt;
                        } else {
                            d.mBlobId = 0;
                        }
                    }(data);

                    stage = "populating heightmaps";
                    chunk.populateHeightMapDataForSubChunkPacket(static_cast<short>(actualAbsoluteY), data);
                }

                if (!result.error.empty()) continue;
                stage                  = "encoding persistent chunk column";
                result.persistentChunk = WindowsNativeTerrainCapture::encodePersistentColumnFromPackets(
                    pos,
                    game::compat::dimensionIdValue(dimension),
                    minimumSubChunkY,
                    *level,
                    *subChunkPacket
                );
                result.levelChunk = std::move(level);
                if (!subChunkPacket->mSubChunkData->empty()) {
                    result.subChunk = std::move(subChunkPacket);
                }
            } catch (std::exception const& exception) {
                result.error = snapshotFailure(pos, std::nullopt, stage, exception.what());
                continue;
            } catch (...) {
                result.error = snapshotFailure(pos, std::nullopt, stage, "unknown engine serialization error");
                continue;
            }
        }
        result.done = true;
    }
}

void WindowsNativeWorldSnapshotSource::runSnapshotColumns(SnapshotColumnsJob& job) {
    // Pool threads stay alive: creating and exiting threads per snapshot stalled the client thread for seconds.
    runParallel(job.columns.empty() ? 0 : job.columns.size() - 1, [&job] { serializeSnapshotColumns(job); });
}

bool WindowsNativeWorldSnapshotSource::runRotationSlice() {
    auto&      job   = *mRotationJob;
    auto const start = steadyNowNs();
    job.sliceDeadlineNs.store(start + RotationSliceBudgetNs, std::memory_order_relaxed);
    // The client thread is blocked for the whole slice, so chunk applies and block actor lists stay put. Subchunk
    // insert workers can still swap block storage; the old storage is freed late enough for a read in progress, and
    // the fingerprints send that column through the final pass again.
    runParallel(job.sliceHelpers, [&job] { serializeSnapshotColumns(job); });
    auto const elapsed = steadyNowNs() - start;
    ++job.slices;
    job.sliceMaxNs = std::max(job.sliceMaxNs, elapsed);
    return job.next.load(std::memory_order_relaxed) >= job.columns.size();
}

Status WindowsNativeWorldSnapshotSource::launchRotationSnapshot(bool initial) {
    mSnapshotFailure.clear();
    auto job          = std::make_unique<SnapshotColumnsJob>();
    job->initial      = initial;
    auto const status = prepareSnapshotColumns(*job, nullptr);
    if (status == Status::Ready) mRotationJob = std::move(job);
    else mSnapshotState.restoreDirtyColumns(job->dirtyTaken);
    return status;
}

Status WindowsNativeWorldSnapshotSource::beginSnapshotFinalPass() {
    auto job          = std::make_unique<SnapshotColumnsJob>();
    job->initial      = mRotationJob->initial;
    job->finalPass    = true;
    auto const status = prepareSnapshotColumns(*job, mRotationJob.get());
    if (status != Status::Ready) {
        // Keep the background pass for a retry if the barrier or terrain isn't ready yet.
        mSnapshotState.restoreDirtyColumns(job->dirtyTaken);
        return status;
    }
    job->backgroundDirty = std::move(mRotationJob->dirtyTaken);
    job->sliceMaxNs      = mRotationJob->sliceMaxNs;
    mRotationJob         = std::move(job);
    return Status::Ready;
}

void WindowsNativeWorldSnapshotSource::discardRotationSnapshot() {
    if (!mRotationJob) return;
    mSnapshotState.restoreDirtyColumns(mRotationJob->dirtyTaken);
    mSnapshotState.restoreDirtyColumns(mRotationJob->backgroundDirty);
    mRotationJob.reset();
}

Status WindowsNativeWorldSnapshotSource::finishRotationSnapshot(
    ports::LocalPlayerRemapSpec const& remapSpec,
    ports::RecordingSnapshotBundle&    out
) {
    auto& job = *mRotationJob;
    if (job.next.load(std::memory_order_relaxed) < job.columns.size()) {
        job.sliceDeadlineNs.store(0, std::memory_order_relaxed);
        runSnapshotColumns(job);
    }
    for (size_t i = 0; i < job.results.size(); ++i) {
        auto& result = job.results[i];
        if (!result.error.empty()) {
            mSnapshotFailure = std::move(result.error);
            return Status::Failed;
        }
        if (!result.done) {
            mSnapshotFailure =
                snapshotFailure(job.columns[i].pos, std::nullopt, "serializing the column", "no worker finished it");
            return Status::Failed;
        }
    }

    auto  client      = game::clientInstance();
    auto* finalPlayer = client ? client->getLocalPlayer() : nullptr;
    if (!finalPlayer || finalPlayer != job.player || finalPlayer->getDimensionId() != job.dimension) {
        mSnapshotFailure = "The player or dimension changed while capturing the chunk snapshot";
        return Status::NotReady;
    }
    auto entities = captureWorldSnapshotEntities(*finalPlayer, remapSpec);
    if (!entities.ok) {
        mSnapshotFailure = std::move(entities.error);
        return Status::Failed;
    }
    if (!entities.localPlayerPayload || entities.localPlayerPayload->empty()) {
        mSnapshotFailure = "Recorded local player snapshot data is unavailable";
        return Status::Failed;
    }

    out.localPlayerPayload     = std::move(entities.localPlayerPayload);
    out.entityPackets          = std::move(entities.entityPackets);
    out.dimensionId            = game::compat::dimensionIdValue(job.dimension);
    auto&       context        = out.context;
    auto const& camera         = job.camera;
    auto const  finiteOrZero   = [](float value) { return std::isfinite(value) ? value : 0.0f; };
    context.dimensionId        = out.dimensionId;
    context.dimensionMinHeight = job.minHeight;
    context.dimensionMaxHeight = job.maxHeight;
    context.dimensionName      = job.dimensionName;
    context.x                  = job.view.x;
    context.y                  = job.view.y;
    context.z                  = job.view.z;
    context.yaw                = job.view.yaw;
    context.pitch              = job.view.pitch;
    context.cameraOffsetX      = finiteOrZero(camera.offsetX);
    context.cameraOffsetY      = finiteOrZero(camera.offsetY);
    context.cameraOffsetZ      = finiteOrZero(camera.offsetZ);
    context.fov                = finiteOrZero(camera.fov);
    context.hasView            = camera.hasView;
    context.viewX              = finiteOrZero(camera.viewX);
    context.viewY              = finiteOrZero(camera.viewY);
    context.viewZ              = finiteOrZero(camera.viewZ);
    context.viewYaw            = finiteOrZero(camera.viewYaw);
    context.viewPitch          = finiteOrZero(camera.viewPitch);

    auto append = [](auto& packets, auto const& packet) {
        if (!packet) return;
        BinaryStream stream;
        packet->write(stream);
        packets.push_back({static_cast<uint16_t>(packet->getId()), std::move(stream.mBuffer)});
    };
    auto cache = job.makeCache();
    out.levelChunkPackets.reserve(job.results.size());
    out.subChunkPackets.reserve(job.results.size());
    out.persistentChunks.reserve(job.results.size());
    // Results stay in distance order regardless of worker scheduling.
    for (auto& result : job.results) {
        append(out.levelChunkPackets, result.levelChunk);
        append(out.subChunkPackets, result.subChunk);
        if (!result.persistentChunk.empty()) out.persistentChunks.emplace_back(std::move(result.persistentChunk));
    }
    mSnapshotState.commitColumnCache(out.dimensionId, std::move(cache), std::move(job.dirtyTaken));
    mSnapshotState.mergeCarriedDirtyColumns(job.backgroundDirty);
    mLongestSnapshotStall = std::max(
        mLongestSnapshotStall,
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::nanoseconds(job.sliceMaxNs))
    );
    mRotationJob.reset();
    return Status::Ready;
}

Status WindowsNativeWorldSnapshotSource::stepInitialSnapshot(
    ports::NativeSnapshotRequest const& request,
    ports::RecordingSnapshotBundle&     out,
    std::string*                        error
) {
    if (!mRotationJob && request.pendingDimensionSnapshot && !request.finishNow && isDimensionLoading()) {
        return Status::NotReady;
    }
    return stepSnapshot(request, out, true, request.finishNow, error);
}

bool WindowsNativeWorldSnapshotSource::beginRotationSnapshot(ports::NativeSnapshotRequest const&, std::string* error) {
    discardRotationSnapshot();
    auto const status = launchRotationSnapshot(false);
    if (status == Status::Ready) return true;
    if (error) {
        if (status == Status::NotReady) error->clear();
        else *error = mSnapshotFailure.empty() ? "Unable to launch the replay chunk snapshot" : mSnapshotFailure;
    }
    return false;
}

Status WindowsNativeWorldSnapshotSource::stepRotationSnapshot(
    ports::NativeSnapshotRequest const& request,
    ports::RecordingSnapshotBundle&     out,
    bool                                finalPass,
    std::string*                        error
) {
    return stepSnapshot(request, out, false, finalPass, error);
}

Status WindowsNativeWorldSnapshotSource::stepSnapshot(
    ports::NativeSnapshotRequest const& request,
    ports::RecordingSnapshotBundle&     out,
    bool                                initial,
    bool                                finishNow,
    std::string*                        error
) {
    auto const fail = [&] {
        if (error) {
            *error = !mSnapshotFailure.empty() ? mSnapshotFailure
                   : initial                   ? "Unable to prepare the initial replay chunk snapshot"
                                               : "Unable to prepare the replay chunk snapshot";
        }
        discardRotationSnapshot();
        return Status::Failed;
    };
    if (!mRotationJob) {
        auto const status = launchRotationSnapshot(initial);
        if (status != Status::Ready) return status == Status::Failed ? fail() : status;
        if (!finishNow) return Status::Pending;
    }

    if (finishNow && !mRotationJob->finalPass
        && mRotationJob->next.load(std::memory_order_relaxed) < mRotationJob->columns.size()) {
        mRotationJob->sliceDeadlineNs.store(0, std::memory_order_relaxed);
        runSnapshotColumns(*mRotationJob);
    }
    bool const drained = finishNow || runRotationSlice();
    bool const capped  = mRotationJob->slices >= MaxSlices;
    if (!drained && !capped) return Status::Pending;
    if (!mRotationJob->finalPass) {
        auto const status = beginSnapshotFinalPass();
        if (status != Status::Ready) return status == Status::Failed ? fail() : status;
        // At the slice cap, close the snapshot in this tick even if the background pass was incomplete.
        if (!finishNow && !capped) return Status::Pending;
    }

    auto const                     start = std::chrono::steady_clock::now();
    ports::RecordingSnapshotBundle bundle;
    auto const                     status = finishRotationSnapshot(request.remapSpec, bundle);
    if (status == Status::Failed) return fail();
    if (status == Status::NotReady) {
        discardRotationSnapshot();
        return status;
    }
    bundle.configurationPackets = request.configurationPackets;
    out                         = std::move(bundle);
    mLongestSnapshotStall       = std::max(mLongestSnapshotStall, std::chrono::steady_clock::now() - start);
    return Status::Ready;
}

bool WindowsNativeWorldSnapshotSource::isDimensionLoading() const {
    if (std::chrono::steady_clock::now() - mSnapshotState.dimensionEnteredAt() > DimensionLoadingTimeout) return false;
    auto client = playback::game::clientInstance();
    if (!client) return false;
    if (client->isShowingLoadingScreen() || client->isShowingProgressScreen()
        || client->isShowingWorldProgressScreen()) {
        return true;
    }
    // The screen can come up a moment after the player is in the new dimension. Until then only the player's own
    // state tells that the dimension is still loading.
    auto* const player = client->getLocalPlayer();
    if (!player) return false;
    auto&      context   = player->getEntityContext();
    auto const dimension = context.tryGetComponent<DimensionStateComponent>();
    if (dimension && dimension->mDimensionState != DimensionStateComponent::DimensionState::Ready) return true;
    auto const loading = context.tryGetComponent<LoadingStateComponent>();
    if (loading && loading->mLoadingState != LoadingState::Done) return true;

    // Request-mode columns can report Loaded before the player's and surrounding subchunks arrive; wait briefly so
    // the first dimension snapshot does not capture hollow placeholder terrain.
    constexpr auto DimensionSubChunkReadyTimeout = std::chrono::seconds{5};
    if (std::chrono::steady_clock::now() - mSnapshotState.dimensionEnteredAt() <= DimensionSubChunkReadyTimeout) {
        auto& dim = player->getDimension();
        if (!dim.mChunkSource) return true;
        auto const pos   = player->getPosition();
        auto const cPos  = ChunkPos{static_cast<int>(std::floor(pos.x)) >> 4, static_cast<int>(std::floor(pos.z)) >> 4};
        auto       chunk = dim.mChunkSource->getExistingChunk(cPos);
        if (!chunk || chunk->mIsEmptyClientChunk
            || chunk->mLoadState->load(std::memory_order_acquire) != ChunkState::Loaded) {
            return true;
        }
        auto const isPendingSubChunkState = [](SubChunk::SubChunkState state) {
            return state == SubChunk::SubChunkState::NeedsRequest
                || state == SubChunk::SubChunkState::ReceivedResponseFromServer
                || state == SubChunk::SubChunkState::ProcessingSubChunk
                || state == SubChunk::SubChunkState::WaitingForCacheResponse;
        };
        auto const& subChunks = *chunk->mSubChunks;
        if (!subChunks.empty()) {
            int const   minSubY    = static_cast<int>(dim.mHeightRange->mMin) / 16;
            int const   playerSubY = static_cast<int>(std::floor(pos.y)) >> 4;
            int const   index      = std::clamp(playerSubY - minSubY, 0, static_cast<int>(subChunks.size()) - 1);
            auto const& sub        = subChunks[static_cast<size_t>(index)];
            if (sub.isPlaceHolderSubChunk() || isPendingSubChunkState(sub.mSubChunkState)) {
                return true;
            }
            for (auto const& ownSub : subChunks) {
                if (isPendingSubChunkState(ownSub.mSubChunkState)) return true;
            }
        }

        size_t loadedNear  = 0;
        size_t pendingNear = 0;
        for (auto const& [nearPos, weakNear] : dim.mChunkSource->getStorage()) {
            if (std::abs(nearPos.x - cPos.x) > 3 || std::abs(nearPos.z - cPos.z) > 3) continue;
            auto nearChunk = weakNear.lock();
            if (!nearChunk || nearChunk->mIsEmptyClientChunk
                || nearChunk->mLoadState->load(std::memory_order_acquire) != ChunkState::Loaded) {
                continue;
            }
            ++loadedNear;
            for (auto const& sub : *nearChunk->mSubChunks) {
                if (isPendingSubChunkState(sub.mSubChunkState)) {
                    ++pendingNear;
                    break;
                }
            }
        }
        if (loadedNear < 9 || pendingNear > 0) return true;
    }
    return false;
}

} // namespace playback::platform::windows::recording
