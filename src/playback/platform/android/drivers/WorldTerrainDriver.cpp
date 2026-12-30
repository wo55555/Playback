#include "playback/core/replay/ChunkInjectionQueue.h"
#include "playback/platform/android/drivers/WorldInternal.h"
#include <optional>
#include <vector>

namespace playback::game::world {
using namespace internal;

namespace {
using Pin = std::shared_ptr<ScopedMcSharedPtr>;

constexpr core::replay::TerrainSectionState sectionState(int32_t state) noexcept {
    using State = core::replay::TerrainSectionState;
    switch (state) {
    case 0: return State::Normal;
    case 2: return State::NeedsRequest;
    case 3: return State::Received;
    case 4: return State::Processing;
    case 5: return State::WaitingCache;
    case 6: return State::Processed;
    case 7: return State::Finished;
    default: return State::Other;
    }
}

constexpr core::replay::TerrainSectionResult sectionResult(uint8_t result) noexcept {
    using SectionResult = core::replay::TerrainSectionResult;
    switch (result) {
    case core::protocol::kSubChunkResultSuccess: return SectionResult::Success;
    case core::protocol::kSubChunkResultSuccessAllAir: return SectionResult::AllAir;
    default: return SectionResult::Other;
    }
}

core::replay::TerrainSectionPosition sectionPosition(
    core::protocol::SubChunkPacket const& packet, core::protocol::SubChunkEntry const& entry
) noexcept {
    return core::replay::terrainSectionPosition(
        packet.originX, packet.originY, packet.originZ, entry.dx, entry.dy, entry.dz
    );
}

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
Result<ColumnState> inspect(WorldGuard g, Pin const& pin, bool serializing = false) {
    auto const& a = runtime().anchors();
    if (!columnStateReady(runtime()))
        return unavailable("readColumnState", "Unverified chunk load state");
    if (a.levelChunkIsEmptyClientChunkOff <= 0)
        return unavailable("readColumnState", "Unverified empty client chunk flag");
    auto ptr = static_cast<uint8_t*>(pin->sp.ptr);
    if (!ptr) return ColumnState{false, true, {}};
    if (!isSanePtr(ptr)) return failed("readColumnState");
    ColumnState const column{
        __atomic_load_n(ptr + a.levelChunkLoadStateOff, __ATOMIC_ACQUIRE) == a.levelChunkStateLoadedVal,
        ptr[a.levelChunkIsEmptyClientChunkOff] != 0,
        {}
    };
    if (!serializing || !core::replay::terrainSerializationColumnReady(column.loaded, column.empty)) return column;

    // The native serializer walks the entire column. Check all non-placeholder sections first.
    bool degraded{};
    auto [low, high] = runtime().readDimensionHeightRange(g.dimensionId, &degraded);
    if (degraded || low % 16 || high % 16 || high - low > 2048) return failed("readColumnState");
    bool hasSerializableSection = false;
    for (int y = low / 16; y < high / 16; ++y) {
        auto sub = runtime().getLevelChunkSubChunk(ptr, static_cast<int16_t>(y));
        bool const placeholder = !sub || runtime().isSubChunkPlaceHolder(sub);
        if (!placeholder && a.subChunkStateOff < 0) return unavailable("serializeColumn", "Unverified section state");
        auto const section = placeholder ? core::replay::TerrainSectionState::Other
                                         : sectionState(readField<int32_t>(sub, a.subChunkStateOff));
        switch (core::replay::planTerrainSerialization(placeholder, section)) {
        case core::replay::TerrainSerializeAction::SkipPlaceholder: continue;
        case core::replay::TerrainSerializeAction::Busy:
            return failure(ErrorCode::Busy, "serializeColumn", "SubChunk busy");
        case core::replay::TerrainSerializeAction::Serialize: hasSerializableSection = true; break;
        }
    }
    if (!hasSerializableSection) return failure(ErrorCode::Busy, "serializeColumn", "No serializable sections");
    return column;
}
std::optional<bool> inspectSection(Runtime& rt, void* sub) {
    auto const& a = rt.anchors();
    if (isCodePtrInImage(a.subChunkIsPlaceHolderVa, a)) return rt.isSubChunkPlaceHolder(sub);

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
        if (!uniform(layer, block)) return false;
    }
    return true;
}

Result<Pin> ready(Context&, WorldGuard g, ColumnKey key, bool serializing = false, bool allowPlaceholder = false) {
    auto pin = fetch(g, key);
    if (auto e = errorOf(pin)) return *e;
    auto state = inspect(g, std::get<Pin>(pin), serializing);
    if (auto e = errorOf(state)) return *e;
    auto const& column = std::get<ColumnState>(state);
    bool const  ok     = serializing
        ? core::replay::terrainSerializationColumnReady(column.loaded, column.empty)
        : core::replay::terrainInjectionColumnReady(column.loaded, column.empty, allowPlaceholder);
    if (!ok)
        return failure(ErrorCode::Busy, serializing ? "serializeColumn" : "readColumnState", "Column unloading or not ready");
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
    Result<bool> isColumnReadyForInjection(WorldGuard, ColumnKey) override;
    SubChunkPresence readSubChunkPresence(WorldGuard, ColumnKey, int8_t) override;
    Result<SerializedColumn> serializeColumn(WorldGuard, ColumnKey, bool persistent) override;
    Status applyLevelChunk(WorldGuard, std::string_view payload) override;
    Status applySubChunk(WorldGuard, std::string_view payload) override;
    Status notifySubChunkLoaded(WorldGuard, ColumnKey, std::int8_t absoluteY) override;
    Status markChunkDirty(WorldGuard, ColumnKey) override;
    Result<ColumnLease> retainColumn(WorldGuard, ColumnKey) override;
    Status releaseColumn(ColumnLease const&) override;
    std::optional<bool> hasBlockEntity(WorldGuard, int x, int y, int z) override;
    std::optional<bool> hasPendingChunkLoads(WorldGuard) override;
    std::optional<uint64_t> terrainRenderProgress() const noexcept override {
        auto const& rt = runtime();
        if (!rt.isRenderChunkHooksInstalled()) return std::nullopt;
        return rt.renderChunkRebuildCount();
    }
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

std::optional<bool> AndroidWorldTerrainDriver::hasPendingChunkLoads(WorldGuard g) try {
    auto result = onGameThread<bool>(mContext, __func__, g, [&](Runtime& rt) -> Result<bool> {
        auto const& a = rt.anchors();
        auto* lcnh = mContext.networkHandler.load(std::memory_order_acquire);
        if (g.dimensionId < 0 || !a.hasPendingChunkLoadsAnchors() || !isSanePtr(lcnh))
            return unavailable("hasPendingChunkLoads");
        uint64_t const pending  = readField<uint64_t>(lcnh, a.lcnhPendingChunksSizeOff);
        uint64_t const deferred = readField<uint64_t>(lcnh, a.lcnhDeferredCallbacksSizeOff);
        return pending != 0 || deferred != 0;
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
Result<bool> AndroidWorldTerrainDriver::isColumnReadyForInjection(WorldGuard g, ColumnKey key) {
    auto& c = mContext;
    return onGameThread<bool>(c, "isColumnReadyForInjection", g, [&](Runtime& rt) -> Result<bool> {
        auto pin = fetch(g, key);
        if (auto e = errorOf(pin)) return *e;
        auto state = inspect(g, std::get<Pin>(pin));
        if (auto e = errorOf(state)) return *e;
        auto const& column = std::get<ColumnState>(state);
        return core::replay::terrainInjectionColumnReady(
            column.loaded, column.empty, rt.isReplayIsolationActive()
        );
    });
}
SubChunkPresence AndroidWorldTerrainDriver::readSubChunkPresence(WorldGuard g, ColumnKey key, int8_t y) try {
    auto result = onGameThread<SubChunkPresence>(mContext, __func__, g, [&](Runtime& rt) -> Result<SubChunkPresence> {
        auto const& a = rt.anchors();
        if (!a.hasLevelChunkIsEmptyClientChunkAnchor()) return SubChunkPresence{};
        auto pin = fetch(g, key);
        if (auto e = errorOf(pin)) return *e;
        auto* ptr = static_cast<uint8_t*>(std::get<Pin>(pin)->sp.ptr);
        if (!ptr) return SubChunkPresence{SubChunkResidency::Missing, true, false};
        if (!isSanePtr(ptr) || !columnStateReady(rt) || !subChunkAccessReady(a) || a.subChunkStateOff < 0)
            return SubChunkPresence{};
        auto loaded = [&] {
            return __atomic_load_n(ptr + a.levelChunkLoadStateOff, __ATOMIC_ACQUIRE) == a.levelChunkStateLoadedVal;
        };
        if (!loaded()) return SubChunkPresence{};
        bool const empty  = ptr[a.levelChunkIsEmptyClientChunkOff] != 0;
        auto*      sub    = rt.getLevelChunkSubChunk(ptr, y);
        auto const stable = [&] {
            return loaded() && (ptr[a.levelChunkIsEmptyClientChunkOff] != 0) == empty
                && rt.getLevelChunkSubChunk(ptr, y) == sub;
        };
        SubChunkPresence presence{SubChunkResidency::Unknown, false, false};
        if (!sub) return stable() ? presence : SubChunkPresence{};
        auto const state         = readField<int32_t>(sub, a.subChunkStateOff);
        auto const section       = sectionState(state);
        auto const sectionStable = [&] {
            return stable() && readField<int32_t>(sub, a.subChunkStateOff) == state;
        };
        if (core::replay::terrainSectionReadable(section)) {
            auto const placeholder = inspectSection(rt, sub);
            if (!placeholder || !sectionStable() || inspectSection(rt, sub) != placeholder) return SubChunkPresence{};
            // As on Windows, empty client columns still report readiness, but cannot establish residency.
            if (!empty) presence.state = *placeholder ? SubChunkResidency::Missing : SubChunkResidency::Resident;
            presence.sectionReady = !*placeholder && core::replay::terrainSectionOpenReady(section);
            presence.needsRequest = (section == core::replay::TerrainSectionState::NeedsRequest);
        }
        if (!sectionStable()) return SubChunkPresence{};
        return presence;
    });
    if (errorOf(result) || runtime().isStopping() || currentGuard(mContext) != g) return {};
    return std::get<SubChunkPresence>(result);
} catch (...) {
    return {};
}
Result<ColumnLease> AndroidWorldTerrainDriver::retainColumn(WorldGuard g, ColumnKey key) {
    auto& c = mContext;
    return onGameThread<ColumnLease>(c, "retainColumn", g, [&](Runtime& rt) -> Result<ColumnLease> {
        auto pin = ready(c, g, key, false, rt.isReplayIsolationActive());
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
    std::unordered_set<int64_t> seen;
    for (auto const& packet : packets.subs) {
        auto sub = core::protocol::parseSubChunkPacket(packet.payload);
        if (!sub || sub->cacheEnabled || sub->dimensionId != column.dimensionId) return {};
        for (auto const& entry : sub->entries) {
            auto const position = sectionPosition(*sub, entry);
            auto const plan = core::format::planPersistentSection(
                position.x, position.y, position.z, column.chunkX, column.chunkZ, column.minimumSubChunkY, high / 16,
                entry.result == core::protocol::kSubChunkResultSuccess,
                entry.result == core::protocol::kSubChunkResultSuccessAllAir,
                !seen.insert(position.y).second
            );
            if (!plan) return {};
            auto& data = column.subChunks.emplace_back();
            data.offsetY = plan->offsetY;
            data.allAir  = plan->allAir;
            if (entry.heightMap.type <= 3) data.heightMapType = static_cast<int8_t>(entry.heightMap.type);
            if (data.heightMapType == 1) {
                if (entry.heightMap.bytes.size() != 256) return {};
                data.heightMapBytes = entry.heightMap.bytes;
            }
            // Network palettes contain runtime IDs. Let the native persistent serializer write block NBT.
            PersistentOutput buffer(rt);
            auto& out = buffer.output;
            if (!data.allAir) {
                auto native = rt.getLevelChunkSubChunk(chunk, plan->absoluteY);
                if (!isSanePtr(native)) return {};
                serialize(native, &out, false);
            }
            if (entities) {
                BlockPosData const pos{column.chunkX, plan->absoluteY, column.chunkZ};
                uint8_t const networkSaveContext = 1;
                entities(chunk, &out, &pos, &networkSaveContext);
            }
            if (buffer.stream.mHasOverflowed) return {};
            data.serializedSubChunk = buffer.take();
            if (!core::format::persistentSectionBytesValid(data.allAir, data.serializedSubChunk)) return {};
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
        auto pin = ready(c, g, key, true);
        if (auto e = errorOf(pin)) return *e;
        auto level = rt.serializeLiveLevelChunkPacket(g.dimensionId, key.first, key.second);
        if (!level) return failed("serializeColumn");
        SerializedColumn result;
        result.level = {level->packetId, std::move(level->payload)};
        for (auto& sub : rt.serializeLiveSubChunkPackets(g.dimensionId, key.first, key.second))
            result.subs.push_back({sub.packetId, std::move(sub.payload)});
        if (result.subs.empty()) {
            auto recheck = ready(c, g, key, true);
            if (auto e = errorOf(recheck)) return *e;
            if (std::get<Pin>(recheck)->sp.ptr != std::get<Pin>(pin)->sp.ptr)
                return failure(ErrorCode::Busy, "serializeColumn", "Column changed");
            return failed("serializeColumn");
        }
        if (!result.validFor(g.dimensionId, key.first, key.second)) return failed("serializeColumn");
        if (persistent) {
            result.persistentChunk = encodePersistentColumnFromPackets(rt, std::get<Pin>(pin)->sp.ptr, result);
            if (result.persistentChunk.empty()) return failed("serializeColumn");
        }
        auto check = ready(c, g, key, true);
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
        using Action = core::replay::TerrainInjectionAction;
        std::map<ColumnKey, Pin> pins;
        std::vector<core::replay::TerrainSectionPosition> targets;
        for (auto const& e : packet->entries) {
            auto const pos    = sectionPosition(*packet, e);
            auto const action = core::replay::planTerrainInjection(
                pos, sectionResult(e.result), !e.payload || e.payload->empty()
            );
            if (action == Action::Ignore) continue;
            if (action == Action::Invalid) return invalid("applySubChunk");
            // The native packet handler performs both ordinary and all-air updates.
            targets.push_back(pos);
            ColumnKey key{pos.x, pos.z};
            if (pins.contains(key)) continue;
            auto pin = ready(c, g, key, false, rt.isReplayIsolationActive());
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
        bool const hasStateFn =
            isCodePtrInImage(a.subChunkStateGetVa, a) && isCodePtrInImage(a.subChunkStateSetVa, a);
        if ((!hasStateFn && a.subChunkStateOff < 0) || !subChunkAccessReady(a) || !columnStateReady(rt))
            return unavailable("applySubChunk", "SubChunk state or access anchors unavailable");
        std::vector<std::pair<void*, int32_t>> savedStates;
        // Pass 1: validate every target subchunk read-only before mutating any state.
        for (auto const& pos : targets) {
            auto* chunkPtr = static_cast<uint8_t*>(pins.at(ColumnKey{pos.x, pos.z})->sp.ptr);
            if (!isSanePtr(chunkPtr)
                || __atomic_load_n(chunkPtr + a.levelChunkLoadStateOff, __ATOMIC_ACQUIRE)
                    != a.levelChunkStateLoadedVal)
                return failure(ErrorCode::Busy, "applySubChunk", "Column unloading or not ready");
            auto* sub = rt.getLevelChunkSubChunk(chunkPtr, static_cast<int8_t>(pos.y));
            if (!sub) return failure(ErrorCode::Busy, "applySubChunk", "SubChunk unavailable");
            auto const state   = getState(sub);
            auto const section = sectionState(state);
            if (core::replay::terrainInjectionBusy(section))
                return failure(ErrorCode::Busy, "applySubChunk", "SubChunk busy");
            if (section == core::replay::TerrainSectionState::NeedsRequest) continue;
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
