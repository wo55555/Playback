#include "playback/platform/android/drivers/WorldInternal.h"
#include <vector>

namespace playback::game::world {
using namespace internal;

namespace {
using Pin = std::shared_ptr<ScopedMcSharedPtr>;
Result<Pin> fetch(WorldGuard g, ColumnKey key) {
    auto const& a     = runtime().anchors();
    auto        level = liveLevel(g);
    if (!isSanePtr(level) || !runtime().hasChunkSourceBinding() || a.dimensionChunkSourceOff < 0)
        return unavailable("retainColumn", "Level or chunk source unavailable");
    auto lookup = reinterpret_cast<platform::android::GetDimensionFn>(
        resolveInstanceVtableFn(level, a.clientLevelGetDimensionSlot, a.clientLevelGetDimensionVa, a)
    );
    if (!lookup) return unavailable("getDimension");
    auto dimension = lookup(level, g.dimensionId);
    if (!isSanePtr(dimension.ptr)) return unavailable("getDimension");
    auto source = readField<void*>(dimension.ptr, a.dimensionChunkSourceOff);
    if (!isSanePtr(source)) return unavailable("chunkSource");
    auto get = reinterpret_cast<GetExistingChunkFn>(resolveInstanceVtableFn(
        source,
        a.networkChunkSourceGetExistingChunkSlot,
        a.networkChunkSourceGetExistingChunkVa,
        a
    ));
    if (!get) return unavailable("getExistingChunk");
    ChunkPosData pos{key.first, key.second};
    return std::make_shared<ScopedMcSharedPtr>(get(source, &pos));
}
Result<ColumnState> inspect(WorldGuard g, Pin const& pin) {
    auto const& a = runtime().anchors();
    if (!columnStateReady(runtime()))
        return unavailable("readColumnState", "Unverified chunk load state");
    auto ptr = static_cast<uint8_t*>(pin->sp.ptr);
    if (!ptr) return ColumnState{false, true, {}};
    if (!isSanePtr(ptr)) return failed("readColumnState");
    auto state = __atomic_load_n(ptr + a.levelChunkLoadStateOff, __ATOMIC_ACQUIRE);
    if (state != a.levelChunkStateLoadedVal) return ColumnState{false, true, {}};
    // Replay worlds inject request-mode FullChunkData (-2) whose subchunks stay placeholders
    // until ChunkInjectionQueue applies SubChunkPacket (174) after isColumnReady() succeeds.
    if (runtime().isReplayIsolationActive()) return ColumnState{true, false, {}};
    bool degraded{};
    auto [low, high] = runtime().readDimensionHeightRange(g.dimensionId, &degraded);
    if (degraded || low % 16 || high % 16 || high - low > 2048) return failed("readColumnState");
    for (int y = low / 16; y < high / 16; ++y) {
        auto sub = runtime().getLevelChunkSubChunk(ptr, static_cast<int16_t>(y));
        if (sub && !runtime().isSubChunkPlaceHolder(sub)) return ColumnState{true, false, {}};
    }
    return ColumnState{true, true, {}};
}
SubChunkPresence inspectSection(Runtime& rt, void* sub) {
    auto const& a = rt.anchors();
    if (isCodePtrInImage(a.subChunkIsPlaceHolderVa, a))
        return {rt.isSubChunkPlaceHolder(sub) ? SubChunkResidency::Missing : SubChunkResidency::Resident};

    // The runtime's inline boolean fallback also returns true on lookup failure. Keep that case unknown here.
    using Lookup = void const* (*)(void const*, void const*, uint8_t);
    using Uniform = bool (*)(void*, void const*);
    auto* block = reinterpret_cast<Lookup>(mc::stripTag(a.placeholderBlockLookupVa))(
        reinterpret_cast<void const*>(a.placeholderBlockRegVa), reinterpret_cast<void const*>(a.placeholderBlockNameVa), 1u
    );
    if (!isSanePtr(block)) return {};
    for (int i = 0; i < 2; ++i) {
        auto* layer = readField<void*>(sub, a.subChunkBlocksOff + i * static_cast<int32_t>(sizeof(void*)));
        if (!layer && i == 1) break;
        if (!isSanePtr(layer)) return {};
        auto uniform = reinterpret_cast<Uniform>(resolveInstanceVtableFn(layer, 2, 0, a));
        if (!uniform) return {};
        if (!uniform(layer, block)) return {SubChunkResidency::Resident};
    }
    return {SubChunkResidency::Missing};
}

Result<Pin> ready(Context&, WorldGuard g, ColumnKey key) {
    auto pin = fetch(g, key);
    if (auto e = errorOf(pin)) return *e;
    auto state = inspect(g, std::get<Pin>(pin));
    if (auto e = errorOf(state)) return *e;
    if (!std::get<ColumnState>(state).ready())
        return failure(ErrorCode::Busy, "readColumnState", "Column unloading or not ready");
    return pin;
}
} // namespace

} // namespace playback::game::world

namespace playback::platform::android::drivers {
using namespace game;
using namespace game::world;
using namespace game::world::internal;

class AndroidWorldTerrainDriver final : public game::ITerrainAccessCap {
    game::Context& mContext;

public:
    explicit AndroidWorldTerrainDriver(game::Context& c) : mContext(c) {}

    Result<WorldSample> sampleWorld(WorldGuard) override;
    Result<BlockPickResult> pickBlock(WorldGuard, Vec3 start, Vec3 end) override;
    Result<std::vector<ColumnKey>> enumerateLoadedColumns(WorldGuard, ColumnKey center, std::int32_t radius) override;
    Result<ColumnState> readColumnState(WorldGuard, ColumnKey) override;
    SubChunkPresence readSubChunkPresence(WorldGuard, ColumnKey, int8_t) override;
    Result<SerializedColumn> serializeColumn(WorldGuard, ColumnKey, bool persistent) override;
    Status applyLevelChunk(WorldGuard, std::string_view payload) override;
    Status applySubChunk(WorldGuard, std::string_view payload) override;
    Status notifySubChunkLoaded(WorldGuard, ColumnKey, std::int8_t absoluteY) override;
    Status markChunkDirty(WorldGuard, ColumnKey) override;
    Result<ColumnLease> retainColumn(WorldGuard, ColumnKey) override;
    Status releaseColumn(ColumnLease const&) override;
    std::optional<bool> hasBlockEntity(WorldGuard, int x, int y, int z) override;
};

std::optional<bool> AndroidWorldTerrainDriver::hasBlockEntity(WorldGuard g, int x, int y, int z) try {
    auto result = onGameThread<bool>(mContext, __func__, g, [&](Runtime& rt) -> Result<bool> {
        auto const& a = rt.anchors();
        if (g.dimensionId < 0 || rt.isDimensionTransitionScreenVisible() || a.blockSourceGetBlockEntitySlot < 0
            || a.blockSourceGetBlockEntitySlot >= a.blockSourceSlotCount
            || !isCodePtrInImage(a.blockSourceGetBlockEntityVa, a) || !isCodePtrInImage(a.dimGetBlockSourceVa, a))
            return unavailable("hasBlockEntity");
        auto pin = ready(mContext, g, {x >> 4, z >> 4});
        if (auto e = errorOf(pin)) return *e;
        auto level = liveLevel(g);
        if (!isSanePtr(level)) return unavailable("hasBlockEntity");
        auto lookup = reinterpret_cast<platform::android::GetDimensionFn>(
            resolveInstanceVtableFn(level, a.clientLevelGetDimensionSlot, a.clientLevelGetDimensionVa, a)
        );
        if (!lookup) return unavailable("getDimension");
        auto dimension = lookup(level, g.dimensionId);
        if (!isSanePtr(dimension.ptr)) return unavailable("getDimension");
        auto source = reinterpret_cast<CiPtrFn>(mc::stripTag(a.dimGetBlockSourceVa))(dimension.ptr);
        if (!isSanePtr(source)) return unavailable("hasBlockEntity");
        using GetBlockEntity = void* (*)(void*, BlockPosData const*);
        auto const fn = resolveInstanceVtableFn(source, a.blockSourceGetBlockEntitySlot, 0, a);
        if (!fn || fn != mc::stripTag(a.blockSourceGetBlockEntityVa)) return unavailable("hasBlockEntity");
        BlockPosData const pos{x, y, z};
        auto entity = reinterpret_cast<GetBlockEntity>(fn)(source, &pos);
        if (entity && !isSanePtr(entity)) return failed("hasBlockEntity");
        return entity != nullptr;
    });
    if (errorOf(result) || runtime().isStopping() || currentGuard(mContext) != g) return std::nullopt;
    return std::get<bool>(result);
} catch (...) {
    return std::nullopt;
}

Result<std::vector<ColumnKey>> AndroidWorldTerrainDriver::enumerateLoadedColumns(
    WorldGuard g, ColumnKey center, std::int32_t radius
) {
    auto& c = mContext;
    return onGameThread<std::vector<ColumnKey>>(
        c,
        "enumerateLoadedColumns",
        g,
        [&](Runtime& rt) -> Result<std::vector<ColumnKey>> {
            if (radius < 0) return invalid("enumerateLoadedColumns");
            if (!rt.hasChunkSourceBinding()) return unavailable("enumerateLoadedColumns");
            std::vector<ColumnKey> out;
            for (int64_t x = int64_t(center.first) - radius; x <= int64_t(center.first) + radius; ++x)
                for (int64_t z = int64_t(center.second) - radius; z <= int64_t(center.second) + radius; ++z) {
                    if (!std::in_range<int32_t>(x) || !std::in_range<int32_t>(z)) continue;
                    if (rt.hasResidentChunk(g.dimensionId, x, z)) out.emplace_back(x, z);
                }
            return out;
        }
    );
}
Result<ColumnState> AndroidWorldTerrainDriver::readColumnState(WorldGuard g, ColumnKey key) {
    auto& c = mContext;
    return onGameThread<ColumnState>(c, "readColumnState", g, [&](Runtime&) -> Result<ColumnState> {
        auto pin = fetch(g, key);
        if (auto e = errorOf(pin)) return *e;
        return inspect(g, std::get<Pin>(pin));
    });
}
SubChunkPresence AndroidWorldTerrainDriver::readSubChunkPresence(WorldGuard g, ColumnKey key, int8_t y) try {
    auto result = onGameThread<SubChunkPresence>(mContext, __func__, g, [&](Runtime& rt) -> Result<SubChunkPresence> {
        auto pin = fetch(g, key);
        if (auto e = errorOf(pin)) return *e;
        auto* ptr = static_cast<uint8_t*>(std::get<Pin>(pin)->sp.ptr);
        if (!ptr) return SubChunkPresence{SubChunkResidency::Missing, true};
        auto const& a = rt.anchors();
        if (!isSanePtr(ptr) || !columnStateReady(rt) || !subChunkAccessReady(a) || a.subChunkStateOff < 0)
            return SubChunkPresence{};
        auto loaded = [&] {
            return __atomic_load_n(ptr + a.levelChunkLoadStateOff, __ATOMIC_ACQUIRE) == a.levelChunkStateLoadedVal;
        };
        if (!loaded()) return SubChunkPresence{};
        auto* sub = rt.getLevelChunkSubChunk(ptr, y);
        if (!sub) return SubChunkPresence{};
        auto state = readField<int32_t>(sub, a.subChunkStateOff);
        // SubChunkState: Normal, NeedsRequest, RequestFinished. Never inspect layers during processing.
        if (state != 0 && state != 2 && state != 7) return SubChunkPresence{};
        auto presence = inspectSection(rt, sub);
        if (!loaded() || readField<int32_t>(sub, a.subChunkStateOff) != state) return SubChunkPresence{};
        return presence;
    });
    if (errorOf(result) || runtime().isStopping() || currentGuard(mContext) != g) return {};
    return std::get<SubChunkPresence>(result);
} catch (...) {
    return {};
}
Result<ColumnLease> AndroidWorldTerrainDriver::retainColumn(WorldGuard g, ColumnKey key) {
    auto& c = mContext;
    return onGameThread<ColumnLease>(c, "retainColumn", g, [&](Runtime&) -> Result<ColumnLease> {
        auto pin = ready(c, g, key);
        if (auto e = errorOf(pin)) return *e;
        ColumnLease     lease{c.ticket(), g, key};
        std::lock_guard lock(c.mutex);
        c.leases.emplace(lease.id.sequence, std::make_pair(lease, std::get<Pin>(pin)));
        return lease;
    });
}
Status AndroidWorldTerrainDriver::releaseColumn(ColumnLease const& lease) {
    auto& c = mContext;
    if (lease.id.generation != c.generation || !lease.id.sequence) return invalid("releaseColumn");
    std::shared_ptr<void> pin;
    std::lock_guard       lock(c.mutex);
    auto                  it = c.leases.find(lease.id.sequence);
    if (it != c.leases.end()) {
        if (it->second.first.guard != lease.guard || it->second.first.key != lease.key) return invalid("releaseColumn");
        pin = std::move(it->second.second);
        c.leases.erase(it);
    }
    return okStatus();
}

} // namespace playback::platform::android::drivers

namespace playback::game::world {
namespace {
std::string encodePersistentColumnFromPackets(Runtime& rt, void* chunk, SerializedColumn const& packets) {
    auto const& a = rt.anchors();
    auto level = core::protocol::parseLevelChunkPacket(packets.level.payload);
    if (!level || level->cacheEnabled || level->payload.empty() || !isCodePtrInImage(a.subChunkSerializeVa, a)
        || !isValidVtable(a.vtableBinaryStream, a) || !isValidVtable(a.vtableVarIntDataOutput, a)) return {};
    bool degraded{};
    auto [low, high] = rt.readDimensionHeightRange(level->dimensionId, &degraded);
    if (degraded || low % 16 || high % 16 || low >= high) return {};
    core::format::PersistentChunkColumn column;
    column.chunkX           = level->chunkX;
    column.chunkZ           = level->chunkZ;
    column.dimensionId      = level->dimensionId;
    column.minimumSubChunkY = low / 16;
    column.biomesAndBorders = level->payload;
    auto serialize = reinterpret_cast<SubChunkSerializeFn>(mc::stripTag(a.subChunkSerializeVa));
    auto entities = isCodePtrInImage(a.levelChunkSerializeSubChunkBlockEntitiesVa, a)
        ? reinterpret_cast<LevelChunkSerializeSubChunkBlockEntitiesFn>(mc::stripTag(a.levelChunkSerializeSubChunkBlockEntitiesVa))
        : nullptr;
    // The snapshot path already checked that the block entity list is empty if this hook is absent.
    std::unordered_set<int32_t> seen;
    for (auto const& packet : packets.subs) {
        auto sub = core::protocol::parseSubChunkPacket(packet.payload);
        if (!sub || sub->cacheEnabled || sub->dimensionId != column.dimensionId) return {};
        for (auto const& entry : sub->entries) {
            int64_t const y = int64_t{sub->originY} + entry.dy;
            if (int64_t{sub->originX} + entry.dx != column.chunkX || int64_t{sub->originZ} + entry.dz != column.chunkZ
                || y < column.minimumSubChunkY || y >= high / 16 || !std::in_range<int16_t>(y)
                || !std::in_range<int8_t>(y - column.minimumSubChunkY) || !seen.insert(static_cast<int32_t>(y)).second)
                return {};
            auto& data = column.subChunks.emplace_back();
            data.offsetY = static_cast<int8_t>(y - column.minimumSubChunkY);
            data.allAir = entry.result == core::protocol::kSubChunkResultSuccessAllAir;
            if (!data.allAir && entry.result != core::protocol::kSubChunkResultSuccess) return {};
            if (entry.heightMap.type <= 3) data.heightMapType = static_cast<int8_t>(entry.heightMap.type);
            if (data.heightMapType == 1) {
                if (entry.heightMap.bytes.size() != 256) return {};
                data.heightMapBytes = entry.heightMap.bytes;
            }
            // Network palettes contain runtime IDs. Let the native persistent serializer write block NBT.
            PersistentOutput buffer(rt);
            auto& out = buffer.output;
            if (!data.allAir) {
                auto native = rt.getLevelChunkSubChunk(chunk, static_cast<int16_t>(y));
                if (!isSanePtr(native)) return {};
                serialize(native, &out, false);
            }
            if (entities) {
                BlockPosData const pos{column.chunkX, static_cast<int32_t>(y), column.chunkZ};
                uint8_t const networkSaveContext = 1;
                entities(chunk, &out, &pos, &networkSaveContext);
            }
            if (buffer.stream.mHasOverflowed) return {};
            data.serializedSubChunk = buffer.take();
            if (!data.allAir && data.serializedSubChunk.empty()) return {};
        }
    }
    if (column.subChunks.empty()) return {};
    return core::format::encodePersistentChunkColumn(column);
}
} // namespace

} // namespace playback::game::world

namespace playback::platform::android::drivers {
Result<SerializedColumn> AndroidWorldTerrainDriver::serializeColumn(WorldGuard g, ColumnKey key, bool persistent) {
    auto& c = mContext;
    return onGameThread<SerializedColumn>(c, "serializeColumn", g, [&](Runtime& rt) -> Result<SerializedColumn> {
        if (persistent ? !mc::persistentChunksBound(rt) : !rt.hasWorldSnapshotBinding())
            return unavailable("serializeColumn");
        auto pin = ready(c, g, key);
        if (auto e = errorOf(pin)) return *e;
        auto level = rt.serializeLiveLevelChunkPacket(g.dimensionId, key.first, key.second);
        if (!level) return failed("serializeColumn");
        SerializedColumn result;
        result.level = {level->packetId, std::move(level->payload)};
        for (auto& sub : rt.serializeLiveSubChunkPackets(g.dimensionId, key.first, key.second))
            result.subs.push_back({sub.packetId, std::move(sub.payload)});
        if (result.subs.empty() || !result.validFor(g.dimensionId, key.first, key.second))
            return failed("serializeColumn");
        if (persistent) {
            result.persistentChunk = encodePersistentColumnFromPackets(rt, std::get<Pin>(pin)->sp.ptr, result);
            if (result.persistentChunk.empty()) return failed("serializeColumn");
        }
        auto check = ready(c, g, key);
        if (auto e = errorOf(check)) return *e;
        if (std::get<Pin>(check)->sp.ptr != std::get<Pin>(pin)->sp.ptr)
            return failure(ErrorCode::Busy, "serializeColumn", "Column changed");
        return result;
    });
}

Status AndroidWorldTerrainDriver::applyLevelChunk(WorldGuard g, std::string_view data) {
    auto& c = mContext;
    return onGameThread(c, "applyLevelChunk", g, [&](Runtime& rt) -> Status {
        auto packet = core::protocol::parseLevelChunkPacket(data);
        if (!packet || packet->cacheEnabled || packet->dimensionId != g.dimensionId) return invalid("applyLevelChunk");
        return applied(rt.injectPacketOnGameThread(ids::FullChunkData, data), "applyLevelChunk");
    });
}
Status AndroidWorldTerrainDriver::applySubChunk(WorldGuard g, std::string_view data) {
    auto& c = mContext;
    return onGameThread(c, "applySubChunk", g, [&](Runtime& rt) -> Status {
        auto packet = core::protocol::parseSubChunkPacket(data);
        if (!packet || packet->cacheEnabled || packet->dimensionId != g.dimensionId || packet->entries.empty())
            return invalid("applySubChunk");
        std::map<ColumnKey, Pin> pins;
        for (auto const& e : packet->entries) {
            if (e.result != core::protocol::kSubChunkResultSuccess
                && e.result != core::protocol::kSubChunkResultSuccessAllAir)
                continue;
            auto x = int64_t(packet->originX) + e.dx, z = int64_t(packet->originZ) + e.dz;
            if (!std::in_range<int32_t>(x) || !std::in_range<int32_t>(z)
                || !std::in_range<int8_t>(int64_t(packet->originY) + e.dy))
                return invalid("applySubChunk");
            ColumnKey key{x, z};
            if (pins.contains(key)) continue;
            auto pin = ready(c, g, key);
            if (auto err = errorOf(pin)) return *err;
            pins.emplace(key, std::get<Pin>(pin));
        }
        if (pins.empty()) return okStatus();
        auto const& a = rt.anchors();
        auto const getState = [&](void* sub) -> int32_t {
            if (isCodePtrInImage(a.subChunkStateGetVa, a))
                return reinterpret_cast<int32_t (*)(void const*)>(mc::stripTag(a.subChunkStateGetVa))(sub);
            return readField<int32_t>(sub, a.subChunkStateOff);
        };
        auto const setState = [&](void* sub, int32_t state) {
            if (isCodePtrInImage(a.subChunkStateSetVa, a))
                reinterpret_cast<void (*)(void*, int32_t)>(mc::stripTag(a.subChunkStateSetVa))(sub, state);
            else
                writeField<int32_t>(sub, a.subChunkStateOff, state);
        };
        std::vector<std::pair<void*, int32_t>> savedStates;
        if (a.subChunkStateOff >= 0 && subChunkAccessReady(a) && columnStateReady(rt)) {
            // Pass 1: validate every target subchunk read-only before mutating any state.
            for (auto const& e : packet->entries) {
                if (e.result != core::protocol::kSubChunkResultSuccess
                    && e.result != core::protocol::kSubChunkResultSuccessAllAir)
                    continue;
                auto const x = int64_t(packet->originX) + e.dx;
                auto const z = int64_t(packet->originZ) + e.dz;
                auto* chunkPtr = static_cast<uint8_t*>(pins.at(ColumnKey{x, z})->sp.ptr);
                if (!isSanePtr(chunkPtr)
                    || __atomic_load_n(chunkPtr + a.levelChunkLoadStateOff, __ATOMIC_ACQUIRE)
                        != a.levelChunkStateLoadedVal)
                    return failure(ErrorCode::Busy, "applySubChunk", "Column unloading or not ready");
                auto* sub = rt.getLevelChunkSubChunk(chunkPtr, static_cast<int8_t>(int64_t(packet->originY) + e.dy));
                if (!sub) return failure(ErrorCode::Busy, "applySubChunk", "SubChunk unavailable");
                auto const state = getState(sub);
                // Bedrock SubChunk::SubChunkState: 3=ReceivedResponseFromServer,
                // 4=ProcessingSubChunk, 5=WaitingForCacheResponse, 6=ProcessedSubChunk.
                switch (state) {
                case 3:
                case 4:
                case 5:
                case 6:
                    return failure(ErrorCode::Busy, "applySubChunk", "SubChunk busy");
                default:
                    break;
                }
                if (state == 2) continue; // Already NeedsRequest.
                bool seen = false;
                for (auto const& [savedSub, _] : savedStates) {
                    if (savedSub == sub) {
                        seen = true;
                        break;
                    }
                }
                if (!seen) savedStates.emplace_back(sub, state);
            }
            // Pass 2: mark NeedsRequest (2) and roll back on synchronous injection failure.
            for (auto const& [sub, _] : savedStates) setState(sub, 2);
        }
        bool const ok = rt.injectPacketOnGameThread(ids::SubChunkPacket, data);
        if (!ok) {
            for (auto const& [sub, prevState] : savedStates) setState(sub, prevState);
        }
        return applied(ok, "applySubChunk");
    });
}
Status AndroidWorldTerrainDriver::notifySubChunkLoaded(WorldGuard g, ColumnKey k, std::int8_t y) {
    auto& c = mContext;
    return onGameThread(c, "notifySubChunkLoaded", g, [&](Runtime& rt) {
        return applied(rt.notifySubChunkRequestManager(g.dimensionId, k.first, k.second, y), "notifySubChunkLoaded");
    });
}
Status AndroidWorldTerrainDriver::markChunkDirty(WorldGuard g, ColumnKey k) {
    auto& c = mContext;
    return onGameThread(c, "markChunkDirty", g, [&](Runtime& rt) {
        return applied(rt.markChunkDirty(g.dimensionId, k.first, k.second), "markChunkDirty");
    });
}
Result<WorldSample> AndroidWorldTerrainDriver::sampleWorld(WorldGuard g) {
    auto& c = mContext;
    return onGameThread<WorldSample>(c, "sampleWorld", g, [&](Runtime& rt) -> Result<WorldSample> {
        auto const& a = rt.anchors();
        auto level = liveLevel(g);
        if (!isSanePtr(level) || a.dimensionWeatherOff < 0 || a.weatherRainTargetOff < 0 || a.weatherLightningTargetOff < 0)
            return unavailable("sampleWorld", "Weather anchors unavailable");
        auto lookup = reinterpret_cast<platform::android::GetDimensionFn>(
            resolveInstanceVtableFn(level, a.clientLevelGetDimensionSlot, a.clientLevelGetDimensionVa, a));
        if (!lookup) return unavailable("sampleWorld", "Dimension unavailable");
        auto dim = lookup(level, g.dimensionId);
        if (!isSanePtr(dim.ptr)) return failed("sampleWorld");
        auto weather = readField<void*>(dim.ptr, a.dimensionWeatherOff);
        if (!isSanePtr(weather)) return failed("sampleWorld");
        WorldSample sample;
        sample.rainLevel = readField<float>(weather, a.weatherRainTargetOff);
        sample.lightningLevel = readField<float>(weather, a.weatherLightningTargetOff);
        if (!std::isfinite(sample.rainLevel) || !std::isfinite(sample.lightningLevel)) return failed("sampleWorld");
        auto pose = rt.readLivePose();
        if (pose.hasPosition) sample.observerFeet = Vec3{pose.x, platform::android::playerEyeToFeetY(pose.y), pose.z};
        std::lock_guard lock(c.mutex);
        if (c.observed.session != g.sessionId || !c.observed.time) return unavailable("sampleWorld", "No observed world time");
        sample.timeOfDay = *c.observed.time;
        sample.daylightCycle = c.observed.daylightCycle;
        sample.weatherCycle = c.observed.weatherCycle;
        return sample;
    });
}
Result<BlockPickResult> AndroidWorldTerrainDriver::pickBlock(WorldGuard g, Vec3 start, Vec3 end) {
    auto& c = mContext;
    return onGameThread<BlockPickResult>(c, "pickBlock", g, [&](Runtime& rt) -> Result<BlockPickResult> {
        if (!rt.hasBlockRaycastHooks()) return unavailable("pickBlock");
        auto  x = end.x - start.x, y = end.y - start.y, z = end.z - start.z;
        float length = std::hypot(x, y, z);
        if (!std::isfinite(length) || length <= 0) return invalid("pickBlock");
        auto hit = rt.pickBlock({start.x, start.y, start.z}, {x / length, y / length, z / length}, length);
        if (!hit) return BlockPickResult{};
        return BlockPickResult{true, (*hit)[0], (*hit)[1], (*hit)[2], -1, {}};
    });
}

std::unique_ptr<game::ITerrainAccessCap> makeWorldTerrainDriver(game::Context& c) {
    return std::make_unique<AndroidWorldTerrainDriver>(c);
}
} // namespace playback::platform::android::drivers
