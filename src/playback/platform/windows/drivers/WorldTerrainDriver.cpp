#include "WorldInternal.h"
#include "playback/game/caps/TerrainAccessCap.h"
#include "mc/world/level/Weather.h"
#include "mc/world/level/storage/GameRuleId.h"
#include "mc/world/level/storage/GameRules.h"
#include "mc/world/phys/HitResult.h"
#include "mc/world/phys/HitResultType.h"
#include "playback/platform/windows/game/compat/SubChunkCompat.h"
#include "mc/deps/core/utility/BinaryStream.h"
#include "mc/deps/game_refs/OwnerPtr.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/NetworkIdentifier.h"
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
#include <cmath>
#include <exception>
#include <limits>
#include <span>
#include <string>
#include <type_traits>
#include <unordered_set>
#include <vector>
#include "mc/client/network/LegacyClientNetworkHandler.h"
#include "mc/world/actor/player/Player.h"
#include "mc/deps/nbt/CompoundTag.h"
#include "mc/client/renderer/game/LevelRenderer.h"
#include "mc/world/actor/Actor.h"
#include "mc/world/level/BlockPalette.h"
#include "mc/world/level/BlockSource.h"
#include "mc/client/renderer/chunks/RenderChunkCoordinator.h"
#include "mc/world/level/BlockPos.h"
#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/replay/ChunkInjectionQueue.h"
#include "playback/platform/windows/visuals/RenderChunkEvictionHooks.h"
#include "playback/visuals/ReplayWorldEnvHooks.h"

namespace playback::game::world {
using namespace native;
using namespace internal;

namespace {
using core::replay::TerrainSectionResult;
using core::replay::TerrainSectionState;

TerrainSectionState sectionState(SubChunk::SubChunkState state) {
    using S = SubChunk::SubChunkState;
    switch (state) {
    case S::Normal:                     return TerrainSectionState::Normal;
    case S::NeedsRequest:               return TerrainSectionState::NeedsRequest;
    case S::ReceivedResponseFromServer: return TerrainSectionState::Received;
    case S::ProcessingSubChunk:         return TerrainSectionState::Processing;
    case S::WaitingForCacheResponse:    return TerrainSectionState::WaitingCache;
    case S::ProcessedSubChunk:          return TerrainSectionState::Processed;
    case S::RequestFinished:            return TerrainSectionState::Finished;
    default:                            return TerrainSectionState::Other;
    }
}

TerrainSectionResult sectionResult(SubChunkPacket::SubChunkPacketData const& entry) {
    using R = SubChunkPacket::SubChunkRequestResult;
    switch (static_cast<R>(entry.mResult)) {
    case R::Success:       return TerrainSectionResult::Success;
    case R::SuccessAllAir: return TerrainSectionResult::AllAir;
    default:               return TerrainSectionResult::Other;
    }
}

core::replay::TerrainSectionPosition sectionPosition(
    SubChunkPos const& center, SubChunkPacket::SubChunkPacketData const& entry
) {
    auto const& offset = *entry.mSubChunkPosOffset;
    return core::replay::terrainSectionPosition(center.x, center.y, center.z, offset.mX, offset.mY, offset.mZ);
}

std::string encodePersistentColumnFromPackets(
    ChunkPos const&         pos,
    int32_t                 dimensionId,
    int                     minimumSubChunkY,
    int                     maximumSubChunkY,
    LevelChunkPacket const& levelPacket,
    SubChunkPacket const&   subChunkPacket
) {
    core::format::PersistentChunkColumn persistentCol;
    persistentCol.chunkX           = pos.x;
    persistentCol.chunkZ           = pos.z;
    persistentCol.dimensionId      = dimensionId;
    persistentCol.minimumSubChunkY = minimumSubChunkY;
    persistentCol.biomesAndBorders = *levelPacket.mSerializedChunk;

    auto const&                 subChunkData = *subChunkPacket.mSubChunkData;
    std::unordered_set<int64_t> seen;
    persistentCol.subChunks.reserve(subChunkData.size());
    for (auto const& data : subChunkData) {
        auto const point     = sectionPosition(*subChunkPacket.mCenterPos, data);
        auto const result    = sectionResult(data);
        bool const duplicate = !seen.insert(point.y).second;
        auto const plan      = core::format::planPersistentSection(
            point.x, point.y, point.z, pos.x, pos.z, minimumSubChunkY, maximumSubChunkY,
            result == TerrainSectionResult::Success, result == TerrainSectionResult::AllAir, duplicate
        );
        if (!plan) return {};
        core::format::PersistentSubChunkData persistentSub;
        persistentSub.offsetY = plan->offsetY;
        persistentSub.allAir  = plan->allAir;

        [&](auto const& serializedSub) {
            if constexpr (requires { serializedSub.has_value(); }) {
                if (serializedSub.has_value()) persistentSub.serializedSubChunk = *serializedSub;
            } else {
                persistentSub.serializedSubChunk = serializedSub;
            }
        }(*data.mSerializedSubChunk);
        if (!core::format::persistentSectionBytesValid(plan->allAir, persistentSub.serializedSubChunk)) return {};

        auto const& hm      = *data.mHeightMapData;
        auto const  rawType = static_cast<int>(hm.mHeightMapType);
        bool        hasData = false;
        if (rawType == 1) {
            [&](auto const& hmValue) {
                if constexpr (requires { hmValue.has_value(); }) {
                    hasData = hmValue.has_value();
                } else {
                    hasData = true;
                }
            }(*hm.mSubchunkHeightMap);
        }
        persistentSub.heightMapType = core::format::normalizeHeightMapType(rawType, hasData);
        if (persistentSub.heightMapType == 1) {
            auto copyHeightMap = [&](auto const& map) {
                auto const bytes = std::as_bytes(std::span{map});
                static_assert(decltype(bytes)::extent == 256);
                persistentSub.heightMapBytes.assign(reinterpret_cast<char const*>(bytes.data()), bytes.size());
            };
            [&](auto const& hmValue) {
                if constexpr (requires { hmValue.has_value(); }) {
                    copyHeightMap(*hmValue);
                } else {
                    copyHeightMap(hmValue);
                }
            }(*hm.mSubchunkHeightMap);
        }
        persistentCol.subChunks.push_back(std::move(persistentSub));
    }
    return core::format::encodePersistentChunkColumn(persistentCol);
}

std::shared_ptr<LevelChunk> column(ColumnKey k) {
    auto& source = local()->getDimension().mChunkSource;
    return source ? source->getExistingChunk(ChunkPos{k.first, k.second}) : nullptr;
}
ColumnState stateOf(std::shared_ptr<LevelChunk> const& chunk) {
    if (!chunk) return {false, true, {}};
    return {
        chunk->mLoadState->load(std::memory_order_acquire) == ChunkState::Loaded,
        static_cast<bool>(chunk->mIsEmptyClientChunk),
        {}
    };
}
bool columnReady(std::shared_ptr<LevelChunk> const& chunk, bool allowPlaceholder = false) {
    auto const state = stateOf(chunk);
    return core::replay::terrainInjectionColumnReady(state.loaded, state.empty, allowPlaceholder);
}
} // namespace

namespace {
namespace terrain {
bool isReplayIsolationActive(Context& c) {
    std::lock_guard lock(c.mutex);
    return c.simulation.isolated;
}
std::optional<bool> hasBlockEntity(Context& c, WorldGuard g, int x, int y, int z) try {
    if (check(c, g, __func__).code != ErrorCode::None) return std::nullopt;
    auto* player = local();
    if (!player || !player->hasDimension()) return std::nullopt;
    auto const chunk = column({x >> 4, z >> 4});
    if (!columnReady(chunk)) return std::nullopt;
    BlockSource const* source = player->getDimension().mBlockSource->get();
    if (!source) return std::nullopt;
    return source->getBlockEntity({x, y, z}) != nullptr;
} catch (...) {
    return std::nullopt;
}

std::optional<bool> hasPendingChunkLoads(Context& c, WorldGuard g) try {
    if (check(c, g, __func__).code != ErrorCode::None) return std::nullopt;
    auto* handler = c.networkHandler;
    if (!handler) return std::nullopt;
    return !handler->mPendingChunks->empty() || !handler->mConnectionPausedCallbacks->empty();
} catch (...) {
    return std::nullopt;
}

SubChunkPresence readSubChunkPresence(Context& c, WorldGuard g, ColumnKey key, int8_t y) try {
    if (check(c, g, __func__).code != ErrorCode::None || !local()->getDimension().mChunkSource) return {};
    auto chunk = column(key);
    SubChunkPresence result{SubChunkResidency::Missing, true, false};
    if (chunk) {
        auto const initial = stateOf(chunk);
        if (!initial.loaded) return {};
        result = {SubChunkResidency::Unknown, false, false};
        auto* sub = chunk->getSubChunk(short(y));
        auto const stable = [&] {
            auto const current = stateOf(chunk);
            return current.loaded && current.empty == initial.empty && chunk->getSubChunk(short(y)) == sub;
        };
        if (sub) {
            using S = SubChunk::SubChunkState;
            auto const state   = static_cast<S>(sub->mSubChunkState);
            auto const section = sectionState(state);
            if (core::replay::terrainSectionReadable(section)) {
                bool const placeholder = sub->isPlaceHolderSubChunk();
                if (!stable() || state != static_cast<S>(sub->mSubChunkState)
                    || placeholder != sub->isPlaceHolderSubChunk())
                    return {};
                // Keep request recovery unknown for empty client columns, as before.
                if (!initial.empty) result.state = placeholder ? SubChunkResidency::Missing : SubChunkResidency::Resident;
                result.sectionReady = !placeholder && core::replay::terrainSectionOpenReady(section);
                result.needsRequest = (section == core::replay::TerrainSectionState::NeedsRequest);
            }
            if (!stable() || state != static_cast<S>(sub->mSubChunkState)) return {};
        } else if (!stable()) return {};
    }
    return check(c, g, __func__).code == ErrorCode::None ? result : SubChunkPresence{};
} catch (...) {
    return {};
}

Result<SerializedColumn> serializeColumn(Context& c, WorldGuard g, ColumnKey k, bool persistent) try {
    WORLD_GUARD();
    auto ref = column(k);
    if (!columnReady(ref)) return busy(__func__);
    auto&       chunk       = *ref;
    auto const& subChunks   = *chunk.mSubChunks;
    auto        air         = Block::tryGetFromRegistry(BedrockBlockNames::Air());
    auto        saveContext = SaveContextFactory::createNetworkSaveContext();
    if (!air || !saveContext || subChunks.empty()) return unavailable(__func__);
    ChunkPos pos{k.first, k.second};
    auto     dimension          = local()->getDimensionId();
    auto const& heightRange = *local()->getDimension().mHeightRange;
    auto     levelBase          = MinecraftPackets::createPacket(MinecraftPacketIds::FullChunkData);
    if (!levelBase) return failed(__func__);
    auto level             = std::static_pointer_cast<LevelChunkPacket>(std::move(levelBase));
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

    BinaryStream     levelPayload;
    VarIntDataOutput levelOutput(levelPayload);
    chunk.serializeBiomes(levelOutput);
    if (!chunk.serializeBorderBlocks(levelOutput)) levelOutput.writeByte(0);
    level->mSerializedChunk = std::move(levelPayload.mBuffer);

    auto subChunkBase = MinecraftPackets::createPacket(MinecraftPacketIds::SubChunkPacket);
    if (!subChunkBase) return failed(__func__);
    auto      subChunkPacket   = std::static_pointer_cast<SubChunkPacket>(std::move(subChunkBase));
    int const minimumSubChunkY = heightRange.mMin / 16;
    int const maximumSubChunkY = heightRange.mMax / 16;

    subChunkPacket->mCacheEnabled  = false;
    subChunkPacket->mDimensionType = dimension;
    subChunkPacket->mCenterPos     = SubChunkPos{pos.x, minimumSubChunkY, pos.z};
    subChunkPacket->mSubChunkData->clear();
    subChunkPacket->mSubChunkData->reserve(subChunks.size());

    for (size_t index = 0; index < subChunks.size(); ++index) {
        auto const& subChunk        = subChunks[index];
        int const   actualAbsoluteY = static_cast<int>(static_cast<schar>(subChunk.mAbsoluteIndex));

        auto const state  = sectionState(static_cast<SubChunk::SubChunkState>(subChunk.mSubChunkState));
        auto const action = core::replay::planTerrainSerialization(subChunk.isPlaceHolderSubChunk(), state);
        if (action == core::replay::TerrainSerializeAction::SkipPlaceholder) continue;
        if (action == core::replay::TerrainSerializeAction::Busy) return busy(__func__);

        int const relativeY = actualAbsoluteY - minimumSubChunkY;
        if (!std::in_range<schar>(relativeY)) return invalid(__func__);
        BinaryStream   serializedSubChunk;
        constexpr bool optionalBlobId =
            !std::is_integral_v<std::remove_cvref_t<decltype(SubChunkPacket::SubChunkPacketData::mBlobId)>>;
        bool const uniformAir = !optionalBlobId && subChunk.isUniform(*air);
        bool const allAir     = core::replay::terrainEncodeAllAir(optionalBlobId, uniformAir);

        if (!allAir) {

            VarIntDataOutput subChunkOutput(serializedSubChunk);
            subChunk.serialize(subChunkOutput, false);
        }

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

        chunk.populateHeightMapDataForSubChunkPacket(static_cast<short>(actualAbsoluteY), data);
    }
    if (subChunkPacket->mSubChunkData->empty()) return busy(__func__);
    SerializedColumn out;
    out.level = encode(*level);
    out.subs.push_back(encode(*subChunkPacket));
    if (persistent)
        out.persistentChunk = encodePersistentColumnFromPackets(
            pos, g.dimensionId, minimumSubChunkY, maximumSubChunkY, *level, *subChunkPacket
        );
    if (!columnReady(ref) || column(k) != ref) return busy(__func__);
    if ((persistent && out.persistentChunk.empty()) || !out.validFor(g.dimensionId, k.first, k.second))
        return failed(__func__);
    return out;
} catch (...) {
    return failed(__func__);
}

Result<ColumnState> readColumnState(Context& c, WorldGuard g, ColumnKey k) {
    WORLD_GUARD();
    if (!local()->getDimension().mChunkSource) return unavailable(__func__);
    return stateOf(column(k));
}
Result<std::vector<ColumnKey>> enumerateLoadedColumns(Context& c, WorldGuard g, ColumnKey center, int32_t radius) {
    WORLD_GUARD();
    if (radius < 0) return invalid(__func__);
    auto& source = local()->getDimension().mChunkSource;
    if (!source) return unavailable(__func__);
    std::vector<ColumnKey> out;
    for (auto const& [pos, weak] : source->getStorage())
        if (std::abs(int64_t(pos.x) - center.first) <= radius && std::abs(int64_t(pos.z) - center.second) <= radius
            && columnReady(weak.lock()))
            out.emplace_back(pos.x, pos.z);
    return out;
}
Result<ColumnLease> retainColumn(Context& c, WorldGuard g, ColumnKey k) {
    WORLD_GUARD();
    auto chunk = column(k);
    if (!columnReady(chunk, isReplayIsolationActive(c))) return busy(__func__);
    ColumnLease lease{c.ticket(), g, k};
    c.leases.emplace(lease.id.sequence, std::make_pair(lease, std::move(chunk)));
    return lease;
}
Status releaseColumn(Context& c, ColumnLease const& lease) {
    if (!c.onOwner()) return wrongThread(__func__);
    if (lease.id.generation != c.generation || lease.guard.generation != c.generation || !lease.id.sequence
        || lease.id.sequence > c.sequence)
        return invalid(__func__);
    auto it = c.leases.find(lease.id.sequence);
    if (it != c.leases.end()) {
        auto& old = it->second.first;
        if (old.guard != lease.guard || old.key != lease.key) return invalid(__func__);
        c.leases.erase(it);
    }
    return okStatus();
}

Result<WorldSample> sampleWorld(Context& c, WorldGuard g) {
    WORLD_GUARD();
    auto*       p = local();
    auto&       l = p->getLevel();
    auto&       d = p->getDimension();
    WorldSample s;
    s.timeOfDay    = l.getTime();
    auto feet      = p->getFeetPos();
    s.observerFeet = Vec3{feet.x, feet.y, feet.z};
    if (d.mHasWeather && d.mWeather) {
        s.rainLevel      = d.mWeather->mRainLevel;
        s.lightningLevel = d.mWeather->mLightningLevel;
    }
    auto rule = [&](GameRules::GameRulesIndex index) {
        return l.getGameRules().getBool(GameRuleId{{static_cast<int>(index)}}, true);
    };
    s.daylightCycle = rule(GameRules::GameRulesIndex::DoDaylightCycle);
    s.weatherCycle  = rule(GameRules::GameRulesIndex::DoWeatherCycle);
    return s;
}
Result<BlockPickResult> pickBlock(Context& c, WorldGuard g, Vec3 start, Vec3 end) {
    WORLD_GUARD();
    if (!finite(start) || !finite(end)) return invalid(__func__);
    auto dist = std::abs(start.x - end.x) + std::abs(start.y - end.y) + std::abs(start.z - end.z);
    if (!(dist > 0 && dist < 1000000)) return invalid(__func__);
    auto hit = local()->getDimensionBlockSource().clip(
        {start.x, start.y, start.z},
        {end.x, end.y, end.z},
        false,
        ShapeType::Outline,
        int(dist) + 3,
        false,
        false,
        nullptr,
        [](BlockSource const&, Block const&, bool) { return true; },
        false
    );
    if (hit.mType != HitResultType::Tile) return BlockPickResult{};
    return BlockPickResult{
        true,
        hit.mBlock.x,
        hit.mBlock.y,
        hit.mBlock.z,
        hit.mFacing,
        {hit.mPos.x, hit.mPos.y, hit.mPos.z}
    };
}

Status applyLevelChunk(Context& c, WorldGuard g, std::string_view payload) try {
    WORLD_GUARD();
    auto packet = decode(MinecraftPacketIds::FullChunkData, payload);
    if (!packet) return invalid(__func__);
    auto& level = static_cast<LevelChunkPacket&>(*packet);
    if (level.mCacheEnabled || static_cast<DimensionType const&>(level.mDimensionId) != local()->getDimensionId()
        || level.mSerializedChunk->empty())
        return invalid(__func__);
    return dispatch(c, std::move(packet));
} catch (...) {
    return failed(__func__);
}
Status applySubChunk(Context& c, WorldGuard g, std::string_view payload) try {
    WORLD_GUARD();
    auto packet = decode(MinecraftPacketIds::SubChunkPacket, payload);
    if (!packet) return invalid(__func__);
    auto& sub     = static_cast<SubChunkPacket&>(*packet);
    if (sub.mCacheEnabled || static_cast<DimensionType const&>(sub.mDimensionType) != local()->getDimensionId()
        || sub.mSubChunkData->empty())
        return invalid(__func__);
    using Action = core::replay::TerrainInjectionAction;
    using S = SubChunk::SubChunkState;
    struct Target {
        std::shared_ptr<LevelChunk>               ref;
        short                                     y;
        SubChunkPacket::SubChunkPacketData const* entry;
        Action                                    action;
    };
    std::vector<Target> targets;
    auto&               center           = *sub.mCenterPos;
    bool const          allowPlaceholder = isReplayIsolationActive(c);
    for (auto const& entry : *sub.mSubChunkData) {
        auto const point  = sectionPosition(center, entry);
        auto const action = core::replay::planTerrainInjection(
            point, sectionResult(entry), compat::isSerializedSubChunkEmpty(entry)
        );
        if (action == Action::Ignore) continue;
        if (action == Action::Invalid) return invalid(__func__);
        auto chunk = column({int(point.x), int(point.z)});
        if (!columnReady(chunk, allowPlaceholder)) return busy(__func__);
        auto* sc = chunk->getSubChunk(short(point.y));
        if (!sc) return busy(__func__);
        if (core::replay::terrainInjectionBusy(sectionState(static_cast<S>(sc->mSubChunkState)))) return busy(__func__);
        targets.push_back({chunk, short(point.y), &entry, action});
    }
    if (targets.empty()) return okStatus();
    auto* handler = c.networkHandler;
    if (!handler) return unavailable(__func__);
    auto air = Block::tryGetFromRegistry(BedrockBlockNames::Air());
    if (!air) return unavailable(__func__);
    Synthetic scope(packet.get());
    auto&     region = local()->getDimensionBlockSource();
    for (auto& [chunk, y, entry, action] : targets) {
        if (!columnReady(chunk, allowPlaceholder)) return failed(__func__);
        auto* sc = chunk->getSubChunk(y);
        if (!sc) return failed(__func__);
        compat::clearBlockEntitiesInSubChunk(*chunk, y, region);
        if (action == Action::ResetAir || action == Action::ResetAirAndApply) {
            compat::resetSubChunkToAir(sc, &*air);
            compat::touchSubChunkDirtyTicks(*sc);
            if (action == Action::ResetAir) {
                sc->mSubChunkState = S::RequestFinished;
                continue;
            }
        }
        sc->mSubChunkState = S::NeedsRequest;
        handler->_handleSubChunkData(handler->mServerGuid.get(), sub, *entry, local(), true);
    }
    return okStatus();
} catch (...) {
    return failed(__func__);
}
Status notifySubChunkLoaded(Context& c, WorldGuard g, ColumnKey k, int8_t y) {
    WORLD_GUARD();
    auto chunk = column(k);
    if (!columnReady(chunk, isReplayIsolationActive(c))) return busy(__func__);
    auto& level  = local()->getLevel();
    auto  packet = MinecraftPackets::createPacket(MinecraftPacketIds::SubChunkPacket);
    if (!packet) return unavailable(__func__);
    auto& sub          = static_cast<SubChunkPacket&>(*packet);
    sub.mDimensionType = local()->getDimensionId();
    sub.mCenterPos     = SubChunkPos{k.first, y, k.second};
    sub.mCacheEnabled  = false;
    sub.mSubChunkData->emplace_back(
        SubChunkPacket::SubChunkPosOffset{},
        SubChunkPacket::SubChunkRequestResult::Success
    );
    level.notifySubChunkRequestManager(sub);
    level.onSubChunkLoaded(*local()->getDimension().mChunkSource, *chunk, y, true);
    return okStatus();
}
Status markChunkDirty(Context& c, WorldGuard g, ColumnKey k) {
    WORLD_GUARD();
    if (!std::in_range<int>(int64_t(k.first) * 16) || !std::in_range<int>(int64_t(k.second) * 16))
        return invalid(__func__);
    auto chunk = column(k);
    if (!columnReady(chunk, isReplayIsolationActive(c))) return busy(__func__);
    auto& dim      = local()->getDimension();
    auto* renderer = clientInstance()->getLevelRenderer();
    if (!renderer) return unavailable(__func__);
    auto coordinator = renderer->getRenderChunkCoordinator(dim.getDimensionId());
    if (!coordinator) return busy(__func__);
    BlockPos low{k.first * 16, dim.mHeightRange->mMin, k.second * 16},
        high{low.x + 15, dim.mHeightRange->mMax - 1, low.z + 15};
    chunk->recomputeHeightMap(false);
    compat::fireBlockSourceAreaChanged(local()->getDimensionBlockSource(), low, high);
    coordinator->_setDirty(low, high, true, true, false);
    return okStatus();
}

} // namespace terrain
} // namespace
#undef WORLD_GUARD
} // namespace playback::game::world

namespace playback::platform::windows::drivers {
class WindowsWorldTerrainDriver final : public game::ITerrainAccessCap {
    game::Context& mContext;

public:
    explicit WindowsWorldTerrainDriver(game::Context& c) : mContext(c) {}

    game::Result<game::WorldSample> sampleWorld(game::WorldGuard guard) override {
        return game::world::terrain::sampleWorld(mContext, guard);
    }
    std::optional<bool> hasBlockEntity(game::WorldGuard guard, int x, int y, int z) override {
        return game::world::terrain::hasBlockEntity(mContext, guard, x, y, z);
    }
    std::optional<bool> hasPendingChunkLoads(game::WorldGuard guard) override {
        return game::world::terrain::hasPendingChunkLoads(mContext, guard);
    }
    std::optional<uint64_t> terrainRenderProgress() const noexcept override {
        auto& hooks = visuals::renderChunkEvictionGroup();
        auto  lease = hooks.tryEnter();
        if (!lease || !hooks.allInstalled()) return std::nullopt;
        return visuals::getRenderChunkProgressCounter();
    }
    game::Result<game::BlockPickResult> pickBlock(game::WorldGuard guard, game::Vec3 start, game::Vec3 end) override {
        return game::world::terrain::pickBlock(mContext, guard, start, end);
    }
    game::Result<std::vector<game::ColumnKey>> enumerateLoadedColumns(
        game::WorldGuard guard, game::ColumnKey center, std::int32_t radius
    ) override {
        return game::world::terrain::enumerateLoadedColumns(mContext, guard, center, radius);
    }
    game::Result<game::ColumnState> readColumnState(game::WorldGuard guard, game::ColumnKey key) override {
        return game::world::terrain::readColumnState(mContext, guard, key);
    }
    game::Result<bool> isColumnReadyForInjection(game::WorldGuard guard, game::ColumnKey key) override {
        auto state = readColumnState(guard, key);
        if (auto e = game::errorOf(state)) return *e;
        auto const& column = std::get<0>(state);
        return core::replay::terrainInjectionColumnReady(
            column.loaded, column.empty, game::world::terrain::isReplayIsolationActive(mContext)
        );
    }
    game::SubChunkPresence readSubChunkPresence(game::WorldGuard guard, game::ColumnKey key, int8_t y) override {
        return game::world::terrain::readSubChunkPresence(mContext, guard, key, y);
    }
    game::Result<game::SerializedColumn> serializeColumn(game::WorldGuard guard, game::ColumnKey key, bool persistent) override {
        return game::world::terrain::serializeColumn(mContext, guard, key, persistent);
    }
    game::Status applyLevelChunk(game::WorldGuard guard, std::string_view payload) override {
        return game::world::terrain::applyLevelChunk(mContext, guard, payload);
    }
    game::Status applySubChunk(game::WorldGuard guard, std::string_view payload) override {
        return game::world::terrain::applySubChunk(mContext, guard, payload);
    }
    game::Status notifySubChunkLoaded(game::WorldGuard guard, game::ColumnKey key, std::int8_t absoluteY) override {
        return game::world::terrain::notifySubChunkLoaded(mContext, guard, key, absoluteY);
    }
    game::Status markChunkDirty(game::WorldGuard guard, game::ColumnKey key) override {
        return game::world::terrain::markChunkDirty(mContext, guard, key);
    }
    game::Result<game::ColumnLease> retainColumn(game::WorldGuard guard, game::ColumnKey key) override {
        return game::world::terrain::retainColumn(mContext, guard, key);
    }
    game::Status releaseColumn(game::ColumnLease const& lease) override {
        return game::world::terrain::releaseColumn(mContext, lease);
    }
};

std::unique_ptr<game::ITerrainAccessCap> makeWorldTerrainDriver(game::Context& c) {
    return std::make_unique<WindowsWorldTerrainDriver>(c);
}
} // namespace playback::platform::windows::drivers
