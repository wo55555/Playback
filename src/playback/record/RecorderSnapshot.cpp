#include "RecorderInternal.h"

#include "playback/core/protocol/PacketIds.h"
#include "playback/game/Services.h"
#include "playback/game/compat/ClientLevelCompat.h"
#include "playback/game/compat/DimensionCompat.h"
#include "playback/game/compat/EntityCompat.h"
#include "playback/ports/PacketCodec.h"
#include "playback/record/ChunkMutationBarrier.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/deps/core/utility/BinaryStream.h"
#include "mc/deps/core/utility/ReadOnlyBinaryStream.h"
#include "mc/deps/shared_types/legacy/LevelEvent.h"
#include "mc/entity/components/DimensionStateComponent.h"
#include "mc/entity/components/LoadingStateComponent.h"
#include "mc/entity/components/UserEntityIdentifierComponent.h"
#include "mc/network/MinecraftPacketIds.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/Packet.h"
#include "mc/network/packet/AddPlayerPacket.h"
#include "mc/network/packet/GameRulesChangedPacket.h"
#include "mc/network/packet/LevelChunkPacket.h"
#include "mc/network/packet/LevelEventPacket.h"
#include "mc/network/packet/MobEffectPacket.h"
#include "mc/network/packet/PlayerInputTick.h"
#include "mc/network/packet/PlayerListPacket.h"
#include "mc/network/packet/PlayerListPacketType.h"
#if __has_include("mc/network/packet/PlayerListPacketPayload.h")
#include "mc/network/packet/PlayerListPacketPayload.h"
#endif
#if __has_include("mc/network/packet/SetScorePacketPayload.h")
#include "mc/network/packet/ChangeEntityScore.h"
#include "mc/network/packet/ChangeFakePlayerScore.h"
#include "mc/network/packet/ChangePlayerScore.h"
#include "mc/network/packet/RemoveScore.h"
#include "mc/network/packet/SetScorePacketPayload.h"
#else
#include "mc/network/packet/ScorePacketInfo.h"
#endif
#include "mc/network/packet/SetActorLinkPacket.h"
#include "mc/network/packet/SetDisplayObjectivePacket.h"
#include "mc/network/packet/SetScorePacket.h"
#include "mc/network/packet/SetSpawnPositionPacket.h"
#include "mc/network/packet/SetTimePacket.h"
#include "mc/network/packet/SubChunkPacket.h"
#include "mc/util/VarIntDataOutput.h"
#include "mc/world/ContainerID.h"
#include "mc/world/actor/Actor.h"
#include "mc/world/actor/ActorLink.h"
#include "mc/world/actor/ActorLinkType.h"
#include "mc/world/actor/player/Inventory.h"
#include "mc/world/actor/player/Player.h"
#include "mc/world/actor/player/PlayerListEntry.h"
#include "mc/world/actor/player/SerializedSkinImpl.h"
#include "mc/world/actor/player/SerializedSkinRef.h"
#include "mc/world/effect/MobEffectInstance.h"
#include "mc/world/item/SaveContextFactory.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/Weather.h"
#include "mc/world/level/block/BedrockBlockNames.h"
#include "mc/world/level/block/Block.h"
#include "mc/world/level/chunk/ChunkSource.h"
#include "mc/world/level/chunk/LevelChunk.h"
#include "mc/world/level/chunk/SubChunk.h"
#include "mc/world/level/dimension/Dimension.h"
#include "mc/world/level/storage/GameRule.h"
#include "mc/world/level/storage/GameRules.h"
#include "mc/world/level/storage/LevelData.h"
#include "mc/world/scores/DisplayObjective.h"
#include "mc/world/scores/Objective.h"
#include "mc/world/scores/ObjectiveCriteria.h"
#include "mc/world/scores/Scoreboard.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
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
#include <variant>
#include <vector>

namespace playback::record {
using namespace playback::io;

namespace {

constexpr auto InitialSnapshotBarrierTimeout = std::chrono::milliseconds{2000};
// The longest the snapshot of a new dimension waits for the game's loading screen to go.
constexpr auto DimensionLoadingTimeout = std::chrono::seconds{30};

// Client thread time one rotation slice may block a tick for.
constexpr uint64_t RotationSliceBudgetNs = 8'000'000;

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

std::unique_ptr<AddPlayerPacket> createSnapshotAddPlayerPacket(Player& player) {
    std::unique_ptr<AddPlayerPacket> packet;
    if (auto nativePacket = player.tryCreateAddActorPacket();
        nativePacket && nativePacket->getId() == MinecraftPacketIds::AddPlayer) {
        packet.reset(static_cast<AddPlayerPacket*>(nativePacket.release()));
    } else {
        packet = std::make_unique<AddPlayerPacket>(player);
    }
    if (*packet->mUuid == mce::UUID{}) {
        if (auto const* userId = player.getEntityContext().tryGetComponent<UserEntityIdentifierComponent>().as_ptr()) {
            packet->mUuid        = *userId->mClientUUID;
            packet->mSenderSubId = userId->mClientSubId;
        }
    }
    return packet;
}

bool buildSnapshotBundle(
    ports::RecordingSnapshotBundle&                 out,
    PlaybackView const&                             view,
    PlaybackCameraSample const&                     camera,
    DimensionType                                   dimensionId,
    int32_t                                         minHeight,
    int32_t                                         maxHeight,
    std::string const&                              dimensionName,
    std::vector<PlaybackSerializedGamePacket>&      configurationPackets,
    std::optional<std::string>&                     localPlayerPayload,
    std::vector<std::string>&                       persistentChunks,
    std::vector<std::shared_ptr<LevelChunkPacket>>& levelChunks,
    std::vector<std::shared_ptr<SubChunkPacket>>&   subChunks,
    std::vector<PlaybackSerializedGamePacket>&      entityPackets,
    std::string*                                    error
) {
    if (!localPlayerPayload || localPlayerPayload->empty()) {
        if (error) *error = "Recorded local player snapshot data is unavailable";
        return false;
    }

    // NaN would never compare equal to its own copy when the replay re-reads the context.
    auto const    finiteOrZero = [](float value) { return std::isfinite(value) ? value : 0.0f; };
    int32_t const dimId        = game::compat::dimensionIdValue(dimensionId);

    out.dimensionId                = dimId;
    out.context                    = {};
    out.context.dimensionId        = dimId;
    out.context.dimensionMinHeight = minHeight;
    out.context.dimensionMaxHeight = maxHeight;
    out.context.x                  = view.x;
    out.context.y                  = view.y;
    out.context.z                  = view.z;
    out.context.yaw                = view.yaw;
    out.context.pitch              = view.pitch;
    out.context.cameraOffsetX      = finiteOrZero(camera.x);
    out.context.cameraOffsetY      = finiteOrZero(camera.y);
    out.context.cameraOffsetZ      = finiteOrZero(camera.z);
    out.context.fov                = finiteOrZero(camera.fov);
    out.context.hasView            = camera.hasView;
    out.context.viewX              = finiteOrZero(camera.viewX);
    out.context.viewY              = finiteOrZero(camera.viewY);
    out.context.viewZ              = finiteOrZero(camera.viewZ);
    out.context.viewYaw            = finiteOrZero(camera.viewYaw);
    out.context.viewPitch          = finiteOrZero(camera.viewPitch);
    out.context.dimensionName      = dimensionName;

    out.configurationPackets.clear();
    out.configurationPackets.reserve(configurationPackets.size());
    for (auto& packet : configurationPackets) {
        out.configurationPackets.push_back({static_cast<uint16_t>(packet.mPacketId), std::move(packet.mPayload)});
    }
    configurationPackets.clear();

    out.localPlayerPayload = std::move(localPlayerPayload);
    localPlayerPayload.reset();

    out.persistentChunks = std::move(persistentChunks);
    persistentChunks.clear();

    // A null column pointer is a packet whose native object is gone. It is dropped here, before anything is
    // serialized, so it never reaches the archive and never shifts the packets that follow it.
    auto appendOwnedPacket = [](std::vector<core::format::SerializedPacket>& dst, auto const& packet) {
        if (!packet) return;
        BinaryStream serialized;
        packet->write(serialized);
        dst.push_back({static_cast<uint16_t>(packet->getId()), std::move(serialized.mBuffer)});
    };
    out.levelChunkPackets.clear();
    out.levelChunkPackets.reserve(levelChunks.size());
    for (auto const& packet : levelChunks) {
        appendOwnedPacket(out.levelChunkPackets, packet);
    }
    out.subChunkPackets.clear();
    out.subChunkPackets.reserve(subChunks.size());
    for (auto const& packet : subChunks) {
        appendOwnedPacket(out.subChunkPackets, packet);
    }

    out.entityPackets.clear();
    out.entityPackets.reserve(entityPackets.size());
    for (auto& packet : entityPackets) {
        out.entityPackets.push_back({static_cast<uint16_t>(packet.mPacketId), std::move(packet.mPayload)});
    }
    entityPackets.clear();
    return true;
}

} // namespace

void Recorder::resetChunkSnapshot() {
    mSnapshotLevelChunks.clear();
    mSnapshotSubChunks.clear();
    mSnapshotPersistentChunks.clear();
    mSnapshotConfigurationPackets.clear();
    mSnapshotEntityPackets.clear();
    mSnapshotLocalPlayerPayload.reset();
    mSnapshotView.reset();
    mSnapshotCamera.reset();
    mSnapshotDimension.reset();
    mSnapshotFailure.clear();
}

Recorder::SnapshotCaptureResult Recorder::captureChunkSnapshot(
    std::chrono::steady_clock::duration& barrierWait,
    std::chrono::milliseconds            barrierTimeout
) {
    resetChunkSnapshot();

    SnapshotColumnsJob job;
    auto const         prepared = prepareSnapshotColumns(
        job,
        barrierWait,
        barrierTimeout,
        &mSnapshotColumnCache,
        mSnapshotColumnCacheDimension,
        &mSnapshotCarriedDirtyColumns
    );
    if (prepared != SnapshotCaptureResult::Success) {
        restoreSnapshotDirtyColumns(job);
        return prepared;
    }
    runSnapshotColumns(job);
    auto const finished = finishSnapshotColumns(job);
    if (finished != SnapshotCaptureResult::Success) restoreSnapshotDirtyColumns(job);
    return finished;
}

void Recorder::restoreSnapshotDirtyColumns(SnapshotColumnsJob& job) {
    if (job.dirtyTaken.empty()) return;
    std::scoped_lock lock(mSnapshotDirtyColumnsMutex);
    mSnapshotDirtyColumns.merge(job.dirtyTaken);
    job.dirtyTaken.clear();
}

Recorder::SnapshotCaptureResult Recorder::prepareSnapshotColumns(
    SnapshotColumnsJob&                                           job,
    std::chrono::steady_clock::duration&                          barrierWait,
    std::chrono::milliseconds                                     barrierTimeout,
    std::unordered_map<ChunkPos, SnapshotColumnCacheEntry> const* cache,
    std::optional<DimensionType>                                  cacheDimension,
    std::unordered_set<ChunkPos> const*                           carriedDirty
) {
    auto  clientInstance = playback::game::clientInstance();
    auto* localPlayer    = clientInstance ? clientInstance->getLocalPlayer() : nullptr;
    if (!localPlayer) {
        mSnapshotFailure = "The local player is not ready for a chunk snapshot";
        return SnapshotCaptureResult::NotReady;
    }

    auto const dimension = localPlayer->getDimensionId();
    auto&      columns   = job.columns;
    Dimension* capturedDimension{};

    // The barrier only has to cover the storage walk; holding shared_ptrs keeps the columns alive for serialization.
    {
        auto mutationGuard = ChunkMutationBarrier::capture(barrierTimeout);
        barrierWait        = mutationGuard.waited();
        if (!mutationGuard) {
            mSnapshotFailure = "Unable to acquire the chunk mutation barrier";
            return SnapshotCaptureResult::NotReady;
        }

        auto* guardedPlayer = clientInstance->getLocalPlayer();
        if (guardedPlayer != localPlayer || !guardedPlayer || guardedPlayer->getDimensionId() != dimension) {
            mSnapshotFailure = "The player or dimension changed while acquiring the chunk mutation barrier";
            return SnapshotCaptureResult::NotReady;
        }

        capturedDimension = &guardedPlayer->getDimension();
        {
            std::scoped_lock lock(mSnapshotDirtyColumnsMutex);
            job.dirtyTaken.swap(mSnapshotDirtyColumns);
        }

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
        return SnapshotCaptureResult::NotReady;
    }

    auto& dimensionObject = *capturedDimension;

    auto const& position = localPlayer->getPosition();
    auto const& rotation = localPlayer->getRotation();
    auto const  view     = PlaybackView{position.x, position.y, position.z, rotation.y, rotation.x};
    auto const  camera   = detail::captureLocalCameraSample(*localPlayer);
    auto const  center   = SubChunkPos{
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
        return SnapshotCaptureResult::Failed;
    }

    auto const dimensionMinHeight = static_cast<int>(dimensionObject.mHeightRange->mMin);
    auto const dimensionMaxHeight = static_cast<int>(dimensionObject.mHeightRange->mMax);
    auto const expectedSubChunks  = static_cast<size_t>(dimensionObject.getHeightInSubchunks());
    if (dimensionMinHeight % 16 != 0 || dimensionMaxHeight <= dimensionMinHeight
        || static_cast<size_t>((dimensionMaxHeight - dimensionMinHeight) / 16) != expectedSubChunks) {
        mSnapshotFailure = "The current dimension has an invalid subchunk height range";
        return SnapshotCaptureResult::Failed;
    }

    job.player        = localPlayer;
    job.view          = view;
    job.camera        = camera;
    job.dimension     = dimension;
    job.minHeight     = dimensionMinHeight;
    job.maxHeight     = dimensionMaxHeight;
    job.dimensionName = *dimensionObject.mName;
    job.air           = &*air;
    if (cache && cacheDimension == dimension) {
        for (auto& column : columns) {
            auto const cached = cache->find(column.pos);
            if (cached == cache->end() || cached->second.chunk.lock() != column.chunk) continue;
            column.cached = cached->second;
            column.packetDirty =
                job.dirtyTaken.contains(column.pos) || (carriedDirty && carriedDirty->contains(column.pos));
        }
    }
    job.results.resize(columns.size());
    return SnapshotCaptureResult::Success;
}

void Recorder::serializeSnapshotColumns(SnapshotColumnsJob& job) {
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
        // True when the worker should stop; a sliced job records the error and moves on.
        auto const fail = [&result, &job](std::string error) {
            result.error = std::move(error);
            return job.stopOnError;
        };

        if (chunk.mIsEmptyClientChunk || chunk.mLoadState->load(std::memory_order_acquire) != ChunkState::Loaded) {
            if (fail(snapshotFailure(pos, std::nullopt, "starting column serialization", "chunk unloaded"))) return;
            continue;
        }

        auto const& subChunks = *chunk.mSubChunks;
        if (subChunks.empty()) {
            if (fail(snapshotFailure(pos, std::nullopt, "validating slots", "no subchunk slots"))) return;
            continue;
        }

        {
            // Read before serializing, so a change that lands during serialization shows up next time.
            result.subChunkFingerprint = fingerprintSubChunks(chunk);
            result.chunkFingerprint    = fingerprintChunk(chunk);
            auto const* cached         = column.cached ? &*column.cached : nullptr;
            enum class Reason { Missing, Packet, SubChunks, Chunk, Reuse } reason = Reason::Reuse;
            if (!cached) {
                reason = Reason::Missing;
            } else if (column.packetDirty) {
                reason = Reason::Packet;
            } else if (cached->subChunkFingerprint != result.subChunkFingerprint) {
                reason = Reason::SubChunks;
            } else if (cached->chunkFingerprint != result.chunkFingerprint) {
                reason = Reason::Chunk;
            }
            if (reason == Reason::Reuse) {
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
                    if (fail(snapshotFailure(pos, std::nullopt, stage, "native packet factory returned wrong type"))) {
                        return;
                    }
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
                    if (fail(snapshotFailure(pos, std::nullopt, stage, "native packet factory returned wrong type"))) {
                        return;
                    }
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

                if (!result.error.empty()) {
                    if (job.stopOnError) return;
                    continue;
                }
                stage                  = "encoding persistent chunk column";
                result.persistentChunk = encodePersistentColumnFromPackets(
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
                if (fail(snapshotFailure(pos, std::nullopt, stage, exception.what()))) return;
                continue;
            } catch (...) {
                if (fail(snapshotFailure(pos, std::nullopt, stage, "unknown engine serialization error"))) return;
                continue;
            }
        }
        result.done = true;
    }
}

void Recorder::runSnapshotColumns(SnapshotColumnsJob& job) {
    // Pool threads stay alive: creating and exiting threads per snapshot stalled the client thread for seconds.
    runParallel(job.columns.empty() ? 0 : job.columns.size() - 1, [&job] { serializeSnapshotColumns(job); });
}

Recorder::SnapshotCaptureResult Recorder::launchRotationSnapshot(std::chrono::milliseconds barrierTimeout) {
    auto const                          start = std::chrono::steady_clock::now();
    auto                                job   = std::make_unique<SnapshotColumnsJob>();
    std::chrono::steady_clock::duration barrierWait{};
    job->stopOnError    = false;
    auto const prepared = prepareSnapshotColumns(
        *job,
        barrierWait,
        barrierTimeout,
        &mSnapshotColumnCache,
        mSnapshotColumnCacheDimension,
        &mSnapshotCarriedDirtyColumns
    );
    if (prepared != SnapshotCaptureResult::Success) {
        restoreSnapshotDirtyColumns(*job);
        return prepared;
    }

    // Half the cores, so the slices leave room for the engine's own workers.
    size_t const threads =
        std::min(job->columns.size(), static_cast<size_t>(std::max(1u, std::thread::hardware_concurrency() / 2)));
    job->sliceHelpers = threads == 0 ? 0 : threads - 1;
    job->launchCostNs = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()
    );
    job->barrierWait = barrierWait;
    mRotationJob     = std::move(job);
    return SnapshotCaptureResult::Success;
}

bool Recorder::runRotationSlice() {
    auto&      job   = *mRotationJob;
    auto const start = steadyNowNs();
    job.sliceDeadlineNs.store(start + RotationSliceBudgetNs, std::memory_order_relaxed);
    // The client thread is blocked for the whole slice, so chunk applies and block actor lists stay put. Subchunk
    // insert workers can still swap block storage; the old storage is freed late enough for a read in progress, and
    // the fingerprints send that column through the final pass again.
    runParallel(job.sliceHelpers, [&job] { serializeSnapshotColumns(job); });
    auto const elapsed = steadyNowNs() - start;
    ++job.slices;
    job.sliceTotalNs += elapsed;
    job.sliceMaxNs    = std::max(job.sliceMaxNs, elapsed);
    return job.next.load(std::memory_order_relaxed) >= job.columns.size();
}

Recorder::SnapshotCaptureResult Recorder::beginSnapshotFinalPass() {
    auto launched = std::move(mRotationJob);

    // Background results are the cache. A column is redone only when its fingerprint moved or a newer dirty mark
    // arrived during the slices. The launch dirty set is not forced through again: those bytes were just written,
    // and a mark that still has not landed stays carried for the next snapshot.
    std::unordered_map<ChunkPos, SnapshotColumnCacheEntry> interim;
    interim.reserve(launched->columns.size());
    for (size_t index = 0; index < launched->columns.size(); ++index) {
        auto const& result = launched->results[index];
        if (!result.done || !result.error.empty()) continue;
        auto const& column = launched->columns[index];
        interim.insert_or_assign(
            column.pos,
            SnapshotColumnCacheEntry{
                column.chunk,
                result.subChunkFingerprint,
                result.chunkFingerprint,
                result.levelChunk,
                result.subChunk,
                result.persistentChunk
            }
        );
    }

    auto job                    = std::make_unique<SnapshotColumnsJob>();
    job->finalPass              = true;
    job->initial                = launched->initial;
    job->stopOnError            = false;
    job->backgroundSlices       = launched->slices;
    job->backgroundSliceTotalNs = launched->sliceTotalNs;
    job->backgroundSliceMaxNs   = launched->sliceMaxNs;
    job->backgroundLaunchCostNs = launched->launchCostNs;
    job->backgroundColumns      = launched->columns.size();
    job->backgroundDirty        = std::move(launched->dirtyTaken);

    auto const timeout = job->initial ? InitialSnapshotBarrierTimeout : detail::ChunkRotationBarrierTimeout;
    auto const result = prepareSnapshotColumns(*job, job->barrierWait, timeout, &interim, launched->dimension, nullptr);
    if (result != SnapshotCaptureResult::Success) {
        restoreSnapshotDirtyColumns(*job);
        launched->dirtyTaken = std::move(job->backgroundDirty);
        mRotationJob         = std::move(launched);
        return result;
    }

    size_t const threads =
        std::min(job->columns.size(), static_cast<size_t>(std::max(1u, std::thread::hardware_concurrency() / 2)));
    job->sliceHelpers = threads == 0 ? 0 : threads - 1;
    mRotationJob      = std::move(job);
    return SnapshotCaptureResult::Success;
}

Recorder::SnapshotCaptureResult Recorder::finishRotationSnapshot(std::chrono::steady_clock::duration& barrierWait) {
    // The slice cap can expire before the background pass drains. One unbounded join then closes the chunk.
    if (!mRotationJob->finalPass) {
        auto const begun = beginSnapshotFinalPass();
        if (begun != SnapshotCaptureResult::Success) return begun;
    }

    auto& job = *mRotationJob;
    if (job.next.load(std::memory_order_relaxed) < job.columns.size()) {
        job.sliceDeadlineNs.store(0, std::memory_order_relaxed);
        runSnapshotColumns(job);
    }

    barrierWait = job.barrierWait;
    auto result = finishSnapshotColumns(job);
    if (result != SnapshotCaptureResult::Success) {
        restoreSnapshotDirtyColumns(job);
        discardRotationSnapshot();
        return result;
    }

    auto const stallNs = std::max(job.backgroundSliceMaxNs, job.sliceMaxNs);
    if (stallNs > 0) {
        mLongestSnapshotStall = std::max(
            mLongestSnapshotStall,
            std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::nanoseconds(stallNs))
        );
    }
    mSnapshotCarriedDirtyColumns.merge(job.backgroundDirty);

    job.backgroundDirty.clear();
    job.dirtyTaken.clear();
    mRotationJob.reset();
    return SnapshotCaptureResult::Success;
}

void Recorder::discardRotationSnapshot() {
    if (!mRotationJob) return;
    restoreSnapshotDirtyColumns(*mRotationJob);
    if (!mRotationJob->backgroundDirty.empty()) {
        std::scoped_lock lock(mSnapshotDirtyColumnsMutex);
        mSnapshotDirtyColumns.merge(mRotationJob->backgroundDirty);
        mRotationJob->backgroundDirty.clear();
    }
    mRotationJob.reset();
}

Recorder::SnapshotCaptureResult Recorder::finishSnapshotColumns(SnapshotColumnsJob& job) {
    auto const&  columns    = job.columns;
    size_t const numColumns = columns.size();
    // Claims are in index order, so the first error is the lowest failing column, like a serial capture.
    for (size_t index = 0; index < numColumns; ++index) {
        auto& result = job.results[index];
        if (!result.error.empty()) {
            mSnapshotFailure = std::move(result.error);
            return SnapshotCaptureResult::Failed;
        }
        if (!result.done) {
            mSnapshotFailure =
                snapshotFailure(columns[index].pos, std::nullopt, "serializing the column", "no worker finished it");
            return SnapshotCaptureResult::Failed;
        }
    }

    // Distance order, so the snapshot layout does not depend on worker scheduling.
    std::vector<std::shared_ptr<LevelChunkPacket>>         levelChunks;
    std::vector<std::shared_ptr<SubChunkPacket>>           subChunkPackets;
    std::vector<std::string>                               persistentChunks;
    std::unordered_map<ChunkPos, SnapshotColumnCacheEntry> nextColumnCache;
    levelChunks.reserve(numColumns);
    subChunkPackets.reserve(numColumns);
    persistentChunks.reserve(numColumns);
    nextColumnCache.reserve(numColumns);
    for (size_t index = 0; index < numColumns; ++index) {
        auto& result = job.results[index];
        nextColumnCache.insert_or_assign(
            columns[index].pos,
            SnapshotColumnCacheEntry{
                columns[index].chunk,
                result.subChunkFingerprint,
                result.chunkFingerprint,
                result.levelChunk,
                result.subChunk,
                result.persistentChunk
            }
        );
        levelChunks.emplace_back(std::move(result.levelChunk));
        if (result.subChunk) subChunkPackets.emplace_back(std::move(result.subChunk));
        if (!result.persistentChunk.empty()) persistentChunks.emplace_back(std::move(result.persistentChunk));
    }

    auto        clientInstance = playback::game::clientInstance();
    auto* const localPlayer    = job.player;
    auto const  dimension      = job.dimension;
    auto*       finalPlayer    = clientInstance ? clientInstance->getLocalPlayer() : nullptr;
    if (finalPlayer != localPlayer || !finalPlayer || finalPlayer->getDimensionId() != dimension) {
        mSnapshotFailure = "The player or dimension changed while capturing the chunk snapshot";
        return SnapshotCaptureResult::NotReady;
    }

    std::vector<PlaybackSerializedGamePacket> entityPackets;
    auto                                      appendEntityPacket = [&entityPackets](Packet const& packet) {
        BinaryStream stream;
        packet.write(stream);
        entityPackets.push_back({static_cast<int32_t>(packet.getId()), std::move(stream.mBuffer)});
    };

    try {
        auto& level = finalPlayer->getLevel();
        if (!mRecordedLocalPlayerId) {
            mRecordedLocalPlayerId        = RecordedPlayerUniqueId;
            mRecordedLocalPlayerRuntimeId = detail::RecordedPlayerRuntimeId;
            mRecordedLocalPlayerUuid      = mce::UUID::random();
        }

        auto timePacket = MinecraftPackets::createPacket(MinecraftPacketIds::SetTime);
        if (!timePacket) {
            mSnapshotFailure = "Unable to create the snapshot time packet";
            return SnapshotCaptureResult::Failed;
        }
        static_cast<SetTimePacket&>(*timePacket).mTime = level.getTime();
        appendEntityPacket(*timePacket);

        auto const& levelData = level.getLevelData();

        if (auto rulesPacket = MinecraftPackets::createPacket(MinecraftPacketIds::GameRulesChanged)) {
            auto&       rulesOut  = static_cast<GameRulesChangedPacket&>(*rulesPacket);
            auto const& gameRules = level.getGameRules();
            // Always Day / LockTime keep the raw dodaylightcycle rule true even while world time is frozen.
            bool const  daylightLocked = game::compat::isDaylightCycleLocked(levelData);
            bool        anyRule        = false;
            auto const& rules          = *gameRules.mGameRules;
            for (auto const index :
                 {GameRules::GameRulesIndex::DoDaylightCycle, GameRules::GameRulesIndex::DoWeatherCycle}) {
                auto const ruleIndex = static_cast<size_t>(index);
                if (ruleIndex < rules.size()) {
                    if (index == GameRules::GameRulesIndex::DoDaylightCycle && daylightLocked) {
                        GameRule lockedRule = rules[ruleIndex];
                        lockedRule.mType    = GameRule::Type::Bool;
                        lockedRule.mValue.get().emplace<bool>(false);
                        rulesOut.mRuleData->mRules->push_back(std::move(lockedRule));
                    } else {
                        rulesOut.mRuleData->mRules->push_back(rules[ruleIndex]);
                    }
                    anyRule = true;
                }
            }
            if (anyRule) appendEntityPacket(*rulesPacket);
        }

        auto spawnPacket = MinecraftPackets::createPacket(MinecraftPacketIds::SetSpawnPosition);
        if (!spawnPacket) {
            mSnapshotFailure = "Unable to create the snapshot spawn position packet";
            return SnapshotCaptureResult::Failed;
        }
        auto const& spawnPosition = level.getSharedSpawnPos();
        auto&       spawn         = static_cast<SetSpawnPositionPacket&>(*spawnPacket);
        spawn.mPos                = spawnPosition;
        spawn.mSpawnPosType       = SpawnPositionType::WorldSpawn;
        spawn.mDimensionType      = dimension;
        spawn.mSpawnBlockPos      = spawnPosition;
        appendEntityPacket(*spawnPacket);

        float rainLevel      = levelData.mRainLevel;
        float lightningLevel = levelData.mLightningLevel;
        if (auto const& currentDimension = finalPlayer->getDimension();
            currentDimension.mHasWeather && currentDimension.mWeather.get() != nullptr) {
            auto const& weather = *currentDimension.mWeather;
            rainLevel           = weather.mTargetRainLevel;
            lightningLevel      = weather.mTargetLightningLevel;
        }
        auto encodeWeatherLevel = [](float value) {
            return std::clamp(static_cast<int>(std::lround(std::clamp(value, 0.0f, 1.0f) * 65535.0f)), 1, 65535);
        };
        auto appendWeatherEvent = [&appendEntityPacket](SharedTypes::Legacy::LevelEvent event, int data) {
            auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::LevelEvent);
            if (!packet) return false;
            auto& weather    = static_cast<LevelEventPacket&>(*packet);
            weather.mEventId = static_cast<int>(event);
            weather.mPos     = Vec3{};
            weather.mData    = data;
            appendEntityPacket(*packet);
            return true;
        };
        if (!appendWeatherEvent(
                rainLevel > 0.0f ? SharedTypes::Legacy::LevelEvent::StartRaining
                                 : SharedTypes::Legacy::LevelEvent::StopRaining,
                rainLevel > 0.0f ? encodeWeatherLevel(rainLevel) : 0
            )
            || !appendWeatherEvent(
                lightningLevel > 0.0f ? SharedTypes::Legacy::LevelEvent::StartThunderstorm
                                      : SharedTypes::Legacy::LevelEvent::StopThunderstorm,
                lightningLevel > 0.0f ? encodeWeatherLevel(lightningLevel) : 0
            )) {
            mSnapshotFailure = "Unable to create snapshot weather packets";
            return SnapshotCaptureResult::Failed;
        }

        ensureRecordedItemRegistry(level);

        auto actors = level.getRuntimeActorList();

        // Identity (the menu) is everyone the client already lists, plus any spawned player the list missed.
        // Spawn packets are only for living players in this dimension. One write point, no second pass.
        std::vector<Player*>        spawnPlayers;
        std::unordered_set<int64_t> spawnIds;
        std::unordered_set<int64_t> deadIds;
        int                         runtimePlayers = 0;
        auto const                  considerSpawn  = [&](Player& player, bool fromRuntimeList) {
            if (&player == finalPlayer || player.getDimensionId() != dimension) return;
            auto const uniqueId = player.getOrCreateUniqueID().rawID;
            if (!player.isAlive()) {
                deadIds.insert(uniqueId);
                return;
            }
            if (!spawnIds.insert(uniqueId).second) return;
            spawnPlayers.push_back(&player);
            if (fromRuntimeList) ++runtimePlayers;
        };
        for (auto* actor : actors) {
            if (!actor || !actor->isPlayer()) continue;
            considerSpawn(static_cast<Player&>(*actor), true);
        }
        level.forEachPlayer([&](Player& player) {
            considerSpawn(player, false);
            return true;
        });

        auto const                              playerUniqueId = finalPlayer->getOrCreateUniqueID();
        auto const                              playerUuid     = finalPlayer->getUuid().asString();
        std::vector<PlayerListEntry>            identity;
        std::unordered_map<std::string, size_t> identityIndex;
        auto const                              hasUsableSkin = [](SerializedSkinRef const& skin) {
            if (!skin.mSkinImpl) return false;
            auto const& image = *skin.mSkinImpl->mObject.mSkinImage;
            if (image.mWidth == 0 || image.mHeight == 0 || image.mWidth > 4096 || image.mHeight > 4096) {
                return false;
            }
            auto const expectedBytes = static_cast<size_t>(image.mWidth) * static_cast<size_t>(image.mHeight) * 4u;
            return image.mImageBytes.size() == expectedBytes;
        };
        auto const hasSkin = [&](PlayerListEntry const& entry) { return hasUsableSkin(*entry.mSkin); };
        std::unordered_map<std::string, Player const*> playersByUuid;
        playersByUuid.emplace(playerUuid, finalPlayer);
        level.forEachPlayer([&](Player& player) {
            playersByUuid.emplace(player.getUuid().asString(), &player);
            return true;
        });
        auto const upsertIdentity = [&](PlayerListEntry entry) {
            // A listed entry can carry an empty default-constructed skin; fall back to the skin the actor renders with.
            if (!hasSkin(entry)) {
                auto const source = playersByUuid.find(entry.mUUID->asString());
                if (source != playersByUuid.end()) {
                    if (auto const& ownSkin = source->second->mSkin; ownSkin && hasUsableSkin(*ownSkin)) {
                        entry.mSkin->mSkinImpl = ownSkin->mSkinImpl;
                    }
                }
            }
            auto const entryId = entry.mId->rawID;
            if (entry.mUUID->asString() == playerUuid || (entryId != 0 && entryId == playerUniqueId.rawID)) {
                entry.mId   = *mRecordedLocalPlayerId;
                entry.mUUID = *mRecordedLocalPlayerUuid;
                entry.mXUID->clear();
                entry.mPlatformOnlineId->clear();
            }
            auto const key = entry.mUUID->asString();
            if (key.empty()) return;
            auto const found = identityIndex.find(key);
            if (found == identityIndex.end()) {
                identityIndex.emplace(key, identity.size());
                identity.push_back(std::move(entry));
                return;
            }
            auto& existing = identity[found->second];
            // PlayerListEntry's move assignment is not exported in newer SDKs.
            if (!hasSkin(existing) && hasSkin(entry)) {
                std::destroy_at(&existing);
                std::construct_at(&existing, std::move(entry));
            }
        };
        for (auto const& listed : level.getPlayerList()) upsertIdentity(PlayerListEntry(listed.second));
        upsertIdentity(PlayerListEntry(*finalPlayer));
        for (auto const* player : spawnPlayers) upsertIdentity(PlayerListEntry(*player));

        if (!identity.empty()) {
            auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::PlayerList);
            if (!packet) {
                mSnapshotFailure = "Unable to create the entity snapshot player list packet";
                return SnapshotCaptureResult::Failed;
            }

            auto& playerListPacket = static_cast<PlayerListPacket&>(*packet);
            [](auto& pkt) {
                if constexpr (requires { pkt.mAction; }) {
                    pkt.mAction = PlayerListPacketType::Add;
                }
            }(playerListPacket);
            playerListPacket.mEntries->reserve(identity.size());
#if __has_include("mc/network/packet/PlayerListPacketPayload.h")
            for (auto const& entry : identity) {
                playerListPacket.mEntries->emplace_back(PlayerListPacketPayload::AddEntry(entry));
            }
#else
            for (auto& entry : identity) playerListPacket.mEntries->emplace_back(std::move(entry));
#endif
            appendEntityPacket(playerListPacket);
        }

        auto appendActorState = [&](Actor const& actor, ActorRuntimeID runtimeId) {
            for (auto const& effect : actor.getAllEffects()) {
                auto effectPacket = MinecraftPackets::createPacket(MinecraftPacketIds::MobEffect);
                if (!effectPacket) {
                    mSnapshotFailure = "Unable to create an entity snapshot effect packet";
                    return false;
                }
                auto& payload                = static_cast<MobEffectPacket&>(*effectPacket);
                payload.mRuntimeId           = runtimeId;
                payload.mEffectDurationTicks = *effect.mDuration;
                payload.mEventId             = MobEffectPacketPayload::Event::Add;
                payload.mEffectId            = static_cast<int>(effect.mId);
                payload.mEffectAmplifier     = effect.mAmplifier;
                payload.mShowParticles       = effect.mEffectVisible;
                payload.mAmbient             = effect.mAmbient;
                payload.mTick->mValue        = 0;
                appendEntityPacket(*effectPacket);
            }

            if (actor.isPlayer() || actor.hasCategory(ActorCategory::Mob)) {
                auto const selectedSlot =
                    actor.isPlayer() ? static_cast<Player const&>(actor).getSelectedItemSlot() : 0;
                PlaybackSetEquipmentPacket equipment(actor, runtimeId, selectedSlot);
                for (auto const& packet : equipment.createPackets()) {
                    appendEntityPacket(*packet);
                }
            }
            return true;
        };

        ports::LocalPlayerRemapSpec const snapshotRemapSpec{
            .sourceUniqueId  = finalPlayer->getOrCreateUniqueID().rawID,
            .sourceRuntimeId = finalPlayer->getRuntimeID().rawID,
            .sourceUuid      = std::bit_cast<std::array<uint8_t, 16>>(finalPlayer->getUuid()),
            .targetUniqueId  = mRecordedLocalPlayerId->rawID,
            .targetRuntimeId = mRecordedLocalPlayerRuntimeId->rawID,
            .targetUuid      = std::bit_cast<std::array<uint8_t, 16>>(*mRecordedLocalPlayerUuid),
        };
        auto appendRemappedEntityPacket = [&entityPackets, &snapshotRemapSpec](Packet const& packet) {
            BinaryStream stream;
            packet.write(stream);
            auto const packetId = static_cast<uint16_t>(packet.getId());
            if (auto remapped =
                    ports::packetCodec().remapLocalPlayerPacket(packetId, stream.mBuffer, snapshotRemapSpec)) {
                entityPackets.push_back({static_cast<int32_t>(packetId), std::move(*remapped)});
            } else {
                entityPackets.push_back({static_cast<int32_t>(packetId), std::move(stream.mBuffer)});
            }
        };

        // The recorded local player is required snapshot state, independent of the transient runtime actor list.
        auto recordedPlayer             = createSnapshotAddPlayerPacket(*finalPlayer);
        recordedPlayer->mPlayerGameType = finalPlayer->getPlayerGameType();
        BinaryStream recordedPlayerStream;
        recordedPlayer->write(recordedPlayerStream);
        if (auto remapped = ports::packetCodec().remapLocalPlayerPacket(
                core::protocol::PacketIds::AddPlayer,
                recordedPlayerStream.mBuffer,
                snapshotRemapSpec
            )) {
            mSnapshotLocalPlayerPayload = std::move(*remapped);
        } else {
            mSnapshotLocalPlayerPayload = std::move(recordedPlayerStream.mBuffer);
        }
        if (!appendActorState(*finalPlayer, *mRecordedLocalPlayerRuntimeId)) {
            return SnapshotCaptureResult::Failed;
        }

        // The observer's HUD state: a seek restores it from the snapshot instead of waiting for the next change.
        for (int slot = 0; slot < detail::HudHotbarSlots; ++slot) {
            appendEntityPacket(
                *detail::makeHudSlotPacket(ContainerID::Inventory, slot, finalPlayer->getInventory().getItem(slot))
            );
        }
        for (int slot = 0; slot < detail::HudArmorSlots; ++slot) {
            appendEntityPacket(*detail::makeHudSlotPacket(
                ContainerID::Armor,
                slot,
                finalPlayer->getArmor(static_cast<SharedTypes::Legacy::ArmorSlot>(slot))
            ));
        }
        appendEntityPacket(*detail::makeHudSlotPacket(ContainerID::Offhand, 0, finalPlayer->getOffhandSlot()));
        appendEntityPacket(*detail::makeHudSelectedSlotPacket(*finalPlayer));
        appendEntityPacket(*detail::makeHudAttributePacket(*finalPlayer, *mRecordedLocalPlayerRuntimeId));
        appendEntityPacket(*detail::makeHudGameTypePacket(*finalPlayer, *mRecordedLocalPlayerId));
        for (auto const* item : {&finalPlayer->getCarriedItem(), &finalPlayer->getOffhandSlot()}) {
            auto const mapId = detail::heldMapId(*item);
            if (!mapId) continue;
            if (auto mapPacket = detail::makeHeldMapPacket(*finalPlayer, *mapId)) appendEntityPacket(*mapPacket);
        }

        std::unordered_set<int64_t> serializedPlayers;
        std::unordered_set<int64_t> serializedActorIds;
        std::vector<Actor const*>   ridingActors;
        serializedActorIds.insert(finalPlayer->getOrCreateUniqueID().rawID);
        if (game::compat::isActorRiding(*finalPlayer)) ridingActors.push_back(finalPlayer);
        for (auto* actor : actors) {
            if (!actor || actor == finalPlayer || !actor->isAlive() || actor->getDimensionId() != dimension) continue;
            if (actor->isPlayer()) continue;

            auto packet = actor->tryCreateAddActorPacket();
            if (!packet) continue;
            detail::syncAddActorPacketTransform(*packet, *actor);
            serializedActorIds.insert(actor->getOrCreateUniqueID().rawID);
            if (game::compat::isActorRiding(*actor)) ridingActors.push_back(actor);
            appendRemappedEntityPacket(*packet);
            if (!appendActorState(*actor, actor->getRuntimeID())) return SnapshotCaptureResult::Failed;
        }
        for (auto* player : spawnPlayers) {
            auto       packet   = createSnapshotAddPlayerPacket(*player);
            auto const playerId = player->getOrCreateUniqueID().rawID;
            serializedPlayers.insert(playerId);
            serializedActorIds.insert(playerId);
            if (game::compat::isActorRiding(*player)) ridingActors.push_back(player);
            appendEntityPacket(*packet);
            if (!appendActorState(*player, player->getRuntimeID())) return SnapshotCaptureResult::Failed;
        }
        for (auto const* rider : ridingActors) {
            auto const* vehicle = rider->getVehicle();
            if (!vehicle || !vehicle->isAlive() || vehicle->getDimensionId() != dimension) continue;
            if (!serializedActorIds.contains(vehicle->getOrCreateUniqueID().rawID)) continue;

            auto linkPacket = MinecraftPackets::createPacket(MinecraftPacketIds::SetActorLink);
            if (!linkPacket) {
                mSnapshotFailure = "Unable to create a snapshot actor link packet";
                return SnapshotCaptureResult::Failed;
            }
            auto& link                   = *static_cast<SetActorLinkPacket&>(*linkPacket).mLink;
            link.type                    = ActorLinkType::Riding;
            link.A                       = vehicle->getOrCreateUniqueID();
            link.B                       = rider->getOrCreateUniqueID();
            link.mImmediate              = true;
            link.mPassengerInitiated     = false;
            link.mVehicleAngularVelocity = 0.0f;
            appendRemappedEntityPacket(*linkPacket);
        }
        detail::getRecorderLogger().debug(
            "replay snapshot players runtime={} listed={} serialized={} deadSkipped={} identity={}",
            runtimePlayers,
            static_cast<int>(spawnPlayers.size()),
            static_cast<int>(serializedPlayers.size()),
            static_cast<int>(deadIds.size()),
            static_cast<int>(identity.size())
        );

        auto&                                scoreboard = level.getScoreboard();
        std::unordered_set<Objective const*> displayedObjectives;
        for (auto const& slot : scoreboard.getDisplayObjectiveSlotNames()) {
            auto const* display = scoreboard.getDisplayObjective(slot);
            if (!display || !display->mObjective) continue;

            auto const& objective = *display->mObjective;
            auto        packet    = MinecraftPackets::createPacket(MinecraftPacketIds::SetDisplayObjective);
            if (!packet) {
                mSnapshotFailure = "Unable to create a snapshot display objective packet";
                return SnapshotCaptureResult::Failed;
            }
            auto& payload                 = static_cast<SetDisplayObjectivePacket&>(*packet);
            payload.mDisplaySlotName      = slot;
            payload.mObjectiveName        = *objective.mName;
            payload.mObjectiveDisplayName = *objective.mDisplayName;
            payload.mCriteriaName         = objective.mCriteria.mName;
            payload.mSortOrder            = display->mSortOrder;
            appendEntityPacket(*packet);
            displayedObjectives.emplace(&objective);
        }

        auto const localPlayerId = finalPlayer->getOrCreateUniqueID();
        for (auto const* objective : displayedObjectives) {
            for (auto const& [scoreboardId, score] : *objective->mScores) {
#if __has_include("mc/network/packet/SetScorePacketPayload.h")
                SetScorePacket packet(SetScorePacketPayload::change(scoreboardId, *objective));
                for (auto& info : *packet.mScoreInfo) {
                    // Every "change" variant carries a score; only the owner reference differs.
                    std::visit(
                        [&](auto& entry) {
                            using Entry = std::decay_t<decltype(entry)>;
                            if constexpr (std::is_same_v<Entry, RemoveScore>) {
                                return;
                            } else {
                                entry.mScoreValue = score;
                                if constexpr (std::is_same_v<Entry, ChangePlayerScore>) {
                                    if (entry.mPlayerId->mActorUniqueId == localPlayerId.rawID) {
                                        entry.mPlayerId->mActorUniqueId = mRecordedLocalPlayerId->rawID;
                                    }
                                } else if constexpr (std::is_same_v<Entry, ChangeEntityScore>) {
                                    if (entry.mEntityId == localPlayerId) entry.mEntityId = *mRecordedLocalPlayerId;
                                }
                            }
                        },
                        info
                    );
                }
#else
                SetScorePacket packet(ScorePacketType::Change, scoreboardId, *objective);
                for (auto& info : *packet.mScoreInfo) {
                    info.mScoreValue = score;
                    if (info.mPlayerId->mActorUniqueId == localPlayerId.rawID) {
                        info.mPlayerId->mActorUniqueId = mRecordedLocalPlayerId->rawID;
                    }
                    if (info.mEntityId == localPlayerId) info.mEntityId = *mRecordedLocalPlayerId;
                }
#endif
                appendEntityPacket(packet);
            }
        }
    } catch (std::exception const& exception) {
        mSnapshotFailure = "Unable to serialize the entity snapshot: " + std::string(exception.what());
        return SnapshotCaptureResult::Failed;
    } catch (...) {
        mSnapshotFailure = "Unable to serialize the entity snapshot";
        return SnapshotCaptureResult::Failed;
    }

    mSnapshotLevelChunks      = std::move(levelChunks);
    mSnapshotSubChunks        = std::move(subChunkPackets);
    mSnapshotPersistentChunks = std::move(persistentChunks);
    mSnapshotEntityPackets    = std::move(entityPackets);
    {
        std::scoped_lock lock(mPendingGamePacketsMutex);
        auto const&      packets = mConfigurationStore.packets();
        mSnapshotConfigurationPackets.clear();
        mSnapshotConfigurationPackets.reserve(packets.size());
        for (auto const& packet : packets) {
            mSnapshotConfigurationPackets.push_back(
                PlaybackSerializedGamePacket{static_cast<int32_t>(packet.packetId), packet.payload}
            );
        }
    }
    mSnapshotView       = job.view;
    mSnapshotCamera     = job.camera;
    mSnapshotDimension  = SnapshotDimension{dimension, job.minHeight, job.maxHeight, job.dimensionName};
    mRecordingDimension = dimension;

    mSnapshotColumnCache          = std::move(nextColumnCache);
    mSnapshotColumnCacheDimension = dimension;
    mSnapshotCarriedDirtyColumns  = std::move(job.dirtyTaken);
    job.dirtyTaken.clear();

    return SnapshotCaptureResult::Success;
}

bool Recorder::commitChunkSnapshot(
    std::chrono::steady_clock::duration captureElapsed,
    std::chrono::steady_clock::duration barrierWait
) {
    mSnapshotView.reset();
    mSnapshotCamera.reset();
    mSnapshotDimension.reset();
    mLongestSnapshotStall = std::max(mLongestSnapshotStall, captureElapsed);

    auto elapsedMs = std::chrono::duration<double, std::milli>(captureElapsed).count();
    auto longestMs = std::chrono::duration<double, std::milli>(mLongestSnapshotStall).count();
    auto waitMs    = std::chrono::duration<double, std::milli>(barrierWait).count();
    detail::getRecorderLogger().debug(
        "Captured replay snapshot with {} columns in {:.3f} ms (longest stall {:.3f} ms, barrier wait {:.3f} ms)",
        mSnapshotLevelChunks.size(),
        elapsedMs,
        longestMs,
        waitMs
    );
    return true;
}

void Recorder::onSnapshotConfigurationPackets(std::vector<core::format::SerializedPacket> const& packets) {
    // Packs are zipped on their own thread so the replay writer is not stalled by thousands of small files.
    if (!mPackWorker || packets.empty()) return;
    auto packs = packs::collectServerPacks(packets);
    if (!packs.announced.empty()) mPackWorker->submit(std::move(packs));
}

ports::RecordingSnapshotStatus Recorder::stepInitialSnapshot(
    ports::RecordingSnapshotBundle& out,
    bool                            finishNow,
    bool                            pendingDimensionSnapshot,
    std::string*                    error
) {
    // Same 8 ms slices as chunk rotation. Ticks are not written until the snapshot commits, so the baseline matches
    // the world the following tick records. Closing drains whatever is left in this tick.
    if (!mRotationJob) {
        // The terrain of a new dimension arrives behind the game's loading screen. The snapshot waits for that screen
        // to go, so it holds the terrain the player first saw and the replay has no ticks of the loading itself.
        if (pendingDimensionSnapshot && !finishNow && isDimensionLoading()) {
            return ports::RecordingSnapshotStatus::NotReady;
        }
        auto const launched = launchRotationSnapshot(InitialSnapshotBarrierTimeout);
        if (launched == SnapshotCaptureResult::NotReady) {
            return ports::RecordingSnapshotStatus::NotReady;
        }
        if (launched == SnapshotCaptureResult::Failed) {
            detail::getRecorderLogger().error("Initial snapshot launch failed: {}", mSnapshotFailure);
            if (error) {
                *error =
                    mSnapshotFailure.empty() ? "Unable to prepare the initial replay chunk snapshot" : mSnapshotFailure;
            }
            return ports::RecordingSnapshotStatus::Failed;
        }
        mRotationJob->initial = true;
        if (pendingDimensionSnapshot) dropPendingSnapshotColumnPackets(*mRotationJob);
        if (!finishNow) return ports::RecordingSnapshotStatus::Pending;
    }

    auto drainNow = [this](SnapshotColumnsJob& job) {
        if (job.next.load(std::memory_order_relaxed) >= job.columns.size()) return;
        job.sliceDeadlineNs.store(0, std::memory_order_relaxed);
        runSnapshotColumns(job);
    };
    if (finishNow && !mRotationJob->finalPass) drainNow(*mRotationJob);

    bool const drained = mRotationJob->finalPass && finishNow ? true : runRotationSlice();
    bool const capped  = mRotationJob->slices >= ROTATION_JOB_MAX_SLICES;
    if (!mRotationJob->finalPass && (drained || finishNow) && !capped) {
        auto const begun = beginSnapshotFinalPass();
        if (begun == SnapshotCaptureResult::NotReady) {
            return ports::RecordingSnapshotStatus::NotReady;
        }
        if (begun == SnapshotCaptureResult::Failed) {
            detail::getRecorderLogger().error("Initial snapshot final pass failed: {}", mSnapshotFailure);
            if (error) {
                *error =
                    mSnapshotFailure.empty() ? "Unable to prepare the initial replay chunk snapshot" : mSnapshotFailure;
            }
            discardRotationSnapshot();
            return ports::RecordingSnapshotStatus::Failed;
        }
        // Columns that loaded during the slices are in the final pass as well.
        if (pendingDimensionSnapshot) dropPendingSnapshotColumnPackets(*mRotationJob);
        if (!finishNow) return ports::RecordingSnapshotStatus::Pending;
    }
    if (finishNow && mRotationJob->finalPass) drainNow(*mRotationJob);
    if (!finishNow && !drained && !capped) return ports::RecordingSnapshotStatus::Pending;

    if (!mRotationJob->finalPass) {
        auto const begun = beginSnapshotFinalPass();
        if (begun == SnapshotCaptureResult::NotReady) {
            return ports::RecordingSnapshotStatus::NotReady;
        }
        if (begun == SnapshotCaptureResult::Failed) {
            detail::getRecorderLogger().error("Initial snapshot final pass failed: {}", mSnapshotFailure);
            if (error) {
                *error =
                    mSnapshotFailure.empty() ? "Unable to prepare the initial replay chunk snapshot" : mSnapshotFailure;
            }
            discardRotationSnapshot();
            return ports::RecordingSnapshotStatus::Failed;
        }
        if (pendingDimensionSnapshot) dropPendingSnapshotColumnPackets(*mRotationJob);
    }

    auto                                captureStart = std::chrono::steady_clock::now();
    std::chrono::steady_clock::duration barrierWait{};
    auto const                          captureResult = finishRotationSnapshot(barrierWait);
    auto const                          elapsed       = std::chrono::steady_clock::now() - captureStart;

    if (captureResult == SnapshotCaptureResult::NotReady) {
        return ports::RecordingSnapshotStatus::NotReady;
    }
    if (captureResult == SnapshotCaptureResult::Failed) {
        detail::getRecorderLogger().error(
            "Initial snapshot capture failed after {:.3f} ms: {}",
            std::chrono::duration<double, std::milli>(elapsed).count(),
            mSnapshotFailure
        );
        if (error) {
            *error =
                mSnapshotFailure.empty() ? "Unable to prepare the initial replay chunk snapshot" : mSnapshotFailure;
        }
        discardRotationSnapshot();
        return ports::RecordingSnapshotStatus::Failed;
    }

    if (!mSnapshotView || !mSnapshotCamera || !mSnapshotDimension) {
        if (error) *error = "Replay snapshot context is unavailable";
        resetChunkSnapshot();
        return ports::RecordingSnapshotStatus::Failed;
    }
    if (!buildSnapshotBundle(
            out,
            *mSnapshotView,
            *mSnapshotCamera,
            mSnapshotDimension->id,
            mSnapshotDimension->minHeight,
            mSnapshotDimension->maxHeight,
            mSnapshotDimension->name,
            mSnapshotConfigurationPackets,
            mSnapshotLocalPlayerPayload,
            mSnapshotPersistentChunks,
            mSnapshotLevelChunks,
            mSnapshotSubChunks,
            mSnapshotEntityPackets,
            error
        )) {
        resetChunkSnapshot();
        return ports::RecordingSnapshotStatus::Failed;
    }

    // The packets queued while the snapshot was being taken are written after it.
    dropPendingSpawnPackets();
    if (!commitChunkSnapshot(elapsed, barrierWait)) {
        resetChunkSnapshot();
        return ports::RecordingSnapshotStatus::Failed;
    }
    resetChunkSnapshot();
    return ports::RecordingSnapshotStatus::Ready;
}

bool Recorder::beginRotationSnapshot(std::string* error) {
    if (mRotationJob) discardRotationSnapshot();
    auto const launched = launchRotationSnapshot(detail::ChunkRotationBarrierTimeout);
    if (launched == SnapshotCaptureResult::Success) {
        return true;
    }
    if (launched == SnapshotCaptureResult::NotReady) {
        if (error) error->clear();
        return false;
    }
    if (error) {
        *error = mSnapshotFailure.empty() ? "Unable to launch the replay chunk snapshot" : mSnapshotFailure;
    }
    return false;
}

ports::RecordingSnapshotStatus
Recorder::stepRotationSnapshot(ports::RecordingSnapshotBundle& out, bool finalPass, std::string* error) {
    if (!mRotationJob) {
        auto const launched = launchRotationSnapshot(detail::ChunkRotationBarrierTimeout);
        if (launched == SnapshotCaptureResult::NotReady) {
            return ports::RecordingSnapshotStatus::NotReady;
        }
        if (launched == SnapshotCaptureResult::Failed) {
            if (error) {
                *error = mSnapshotFailure.empty() ? "Unable to launch the replay chunk snapshot" : mSnapshotFailure;
            }
            return ports::RecordingSnapshotStatus::Failed;
        }
        if (!finalPass) return ports::RecordingSnapshotStatus::Pending;
    }

    auto drainNow = [this](SnapshotColumnsJob& job) {
        if (job.next.load(std::memory_order_relaxed) >= job.columns.size()) return;
        job.sliceDeadlineNs.store(0, std::memory_order_relaxed);
        runSnapshotColumns(job);
    };
    if (finalPass && !mRotationJob->finalPass) drainNow(*mRotationJob);

    bool const drained = mRotationJob->finalPass && finalPass ? true : runRotationSlice();
    bool const capped  = mRotationJob->slices >= ROTATION_JOB_MAX_SLICES;
    if (!mRotationJob->finalPass && (drained || finalPass) && !capped) {
        auto const begun = beginSnapshotFinalPass();
        if (begun == SnapshotCaptureResult::NotReady) {
            return ports::RecordingSnapshotStatus::NotReady;
        }
        if (begun == SnapshotCaptureResult::Failed) {
            if (error) {
                *error = mSnapshotFailure.empty() ? "Unable to prepare the replay chunk snapshot" : mSnapshotFailure;
            }
            discardRotationSnapshot();
            return ports::RecordingSnapshotStatus::Failed;
        }
        if (!finalPass) return ports::RecordingSnapshotStatus::Pending;
    }
    if (finalPass && mRotationJob->finalPass) drainNow(*mRotationJob);
    if (!finalPass && !drained && !capped) return ports::RecordingSnapshotStatus::Pending;

    auto                                captureStart = std::chrono::steady_clock::now();
    std::chrono::steady_clock::duration barrierWait{};
    auto const                          captureResult = finishRotationSnapshot(barrierWait);
    auto const                          elapsed       = std::chrono::steady_clock::now() - captureStart;

    if (captureResult == SnapshotCaptureResult::NotReady) {
        return ports::RecordingSnapshotStatus::NotReady;
    }
    if (captureResult == SnapshotCaptureResult::Failed) {
        if (error) {
            *error = mSnapshotFailure.empty() ? "Unable to prepare the replay chunk snapshot" : mSnapshotFailure;
        }
        discardRotationSnapshot();
        return ports::RecordingSnapshotStatus::Failed;
    }

    if (!mSnapshotView || !mSnapshotCamera || !mSnapshotDimension) {
        if (error) *error = "Replay snapshot context is unavailable";
        resetChunkSnapshot();
        return ports::RecordingSnapshotStatus::Failed;
    }
    if (!buildSnapshotBundle(
            out,
            *mSnapshotView,
            *mSnapshotCamera,
            mSnapshotDimension->id,
            mSnapshotDimension->minHeight,
            mSnapshotDimension->maxHeight,
            mSnapshotDimension->name,
            mSnapshotConfigurationPackets,
            mSnapshotLocalPlayerPayload,
            mSnapshotPersistentChunks,
            mSnapshotLevelChunks,
            mSnapshotSubChunks,
            mSnapshotEntityPackets,
            error
        )) {
        resetChunkSnapshot();
        return ports::RecordingSnapshotStatus::Failed;
    }

    if (!commitChunkSnapshot(elapsed, barrierWait)) {
        resetChunkSnapshot();
        return ports::RecordingSnapshotStatus::Failed;
    }
    resetChunkSnapshot();
    return ports::RecordingSnapshotStatus::Ready;
}

bool Recorder::isDimensionLoading() const {
    if (std::chrono::steady_clock::now() - mDimensionEnteredAt > DimensionLoadingTimeout) return false;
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
    if (std::chrono::steady_clock::now() - mDimensionEnteredAt <= DimensionSubChunkReadyTimeout) {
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

void Recorder::dropPendingSnapshotColumnPackets(SnapshotColumnsJob const& job) {
    std::unordered_set<ChunkPos> columns;
    columns.reserve(job.columns.size());
    for (auto const& column : job.columns) columns.insert(column.pos);

    // Played after the snapshot, a column packet would load again a column the snapshot has just loaded. Subchunk
    // packets stay: one that had not landed in its column when the column was serialized is only in the timeline.
    std::scoped_lock                          lock(mPendingGamePacketsMutex);
    std::vector<PlaybackSerializedGamePacket> keptPackets;
    std::vector<DeferredCompletedChunk>       keptDeferred;
    keptPackets.reserve(mPendingGamePackets.size());
    size_t deferredIndex = 0;
    for (auto& pending : mPendingGamePackets) {
        bool covered = false;
        if (pending.mPacketId == DeferredChunkPacketId) {
            if (deferredIndex < mDeferredCompletedChunks.size()) {
                auto& deferred = mDeferredCompletedChunks[deferredIndex];
                covered        = deferred.dimensionId == job.dimension && columns.contains(deferred.pos);
                if (!covered) keptDeferred.push_back(std::move(deferred));
            }
            ++deferredIndex;
        } else if (pending.mPacketId == static_cast<int32_t>(MinecraftPacketIds::FullChunkData)) {
            auto                 packet = MinecraftPackets::createPacket(MinecraftPacketIds::FullChunkData);
            ReadOnlyBinaryStream input(pending.mPayload, false);
            if (packet && packet->read(input)) {
                auto const& chunk = static_cast<LevelChunkPacket const&>(*packet);
                covered           = *chunk.mDimensionId == job.dimension && columns.contains(*chunk.mPos);
            }
        }
        if (!covered) keptPackets.push_back(std::move(pending));
    }
    mPendingGamePackets      = std::move(keptPackets);
    mDeferredCompletedChunks = std::move(keptDeferred);

    std::scoped_lock portableLock(mPendingPortableChunksMutex);
    if (auto const byDimension = mPendingPortableChunks.find(game::compat::dimensionIdValue(job.dimension));
        byDimension != mPendingPortableChunks.end()) {
        for (auto const& pos : columns) byDimension->second.erase(pos);
        if (byDimension->second.empty()) mPendingPortableChunks.erase(byDimension);
    }
}

void Recorder::dropPendingSpawnPackets() {
    std::scoped_lock            lock(mPendingGamePacketsMutex);
    [[maybe_unused]] auto const dropped = std::erase_if(mPendingGamePackets, [](auto const& pending) {
        switch (static_cast<MinecraftPacketIds>(pending.mPacketId)) {
        case MinecraftPacketIds::AddActor:
        case MinecraftPacketIds::AddItemActor:
        case MinecraftPacketIds::AddPainting:
        case MinecraftPacketIds::AddPlayer:
            return true;
        default:
            return false;
        }
    });
}

} // namespace playback::record
