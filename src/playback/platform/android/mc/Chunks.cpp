#include "playback/platform/android/runtime/AndroidGameRuntime.h"

#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/replay/BlockOverridePolicy.h"
#include "playback/platform/android/abi/Structs.h"
#include "playback/platform/android/drivers/WorldInternal.h"
#include "playback/platform/android/mc/AddressNorm.h"
#include "playback/platform/android/mc/RuntimeInternal.h"

#include "playback/utils/Log.h"

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
#include <pl/memory/Hook.hpp>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace playback::platform::android {

using namespace detail;

namespace {

enum class ApplyBlockStatus { Applied, Idempotent, Deferred, Failed };

struct CompoundVersionScan {
    bool                   valid{false};
    bool                   hasVersionKey{false};
    std::optional<int32_t> intVersion{};
    size_t                 endTagOffset{0};
};

[[nodiscard]] CompoundVersionScan scanCompoundVersion(std::string_view binaryNbt) noexcept {
    CompoundVersionScan out{};
    constexpr uint8_t   kTagEnd      = 0x00u;
    constexpr uint8_t   kTagInt      = 0x03u;
    constexpr uint8_t   kTagCompound = 0x0au;

    std::string_view cursor = binaryNbt;
    uint8_t          root   = 0;
    std::string_view rootKey;
    if (!core::replay::detail::readLeU8(cursor, root) || root != kTagCompound) return out;
    if (!core::replay::detail::readNbtStringPayload(cursor, rootKey)) return out;

    while (true) {
        uint8_t          tagType = 0;
        std::string_view key;
        if (!core::replay::detail::readLeU8(cursor, tagType)) return out;
        if (tagType == kTagEnd) {
            out.valid        = true;
            out.endTagOffset = binaryNbt.size() - cursor.size() - 1u;
            return out;
        }
        if (!core::replay::detail::readNbtStringPayload(cursor, key)) return out;
        if (key == "version") {
            out.hasVersionKey = true;
            if (tagType == kTagInt) {
                int32_t ver = 0;
                if (!core::replay::detail::readLeI32(cursor, ver)) return out;
                out.intVersion = ver;
                continue;
            }
        }
        if (!core::replay::detail::skipNbtPayload(cursor, tagType, 1u)) return out;
    }
}

[[nodiscard]] std::string patchCompoundVersion(
    std::string_view           binaryNbt,
    CompoundVersionScan const& scan,
    int32_t                    version
) {
    if (!scan.valid || scan.hasVersionKey || scan.endTagOffset >= binaryNbt.size()) return {};
    constexpr char kVersionHeader[] = "\x03\x07\x00version";
    std::string    out;
    out.reserve(scan.endTagOffset + (sizeof(kVersionHeader) - 1u) + sizeof(version) + 1u);
    out.append(binaryNbt.data(), scan.endTagOffset);
    out.append(kVersionHeader, sizeof(kVersionHeader) - 1u);
    out.append(reinterpret_cast<char const*>(&version), sizeof(version));
    out.push_back('\x00');
    return out;
}

[[nodiscard]] std::optional<int32_t> readBlockVersion(
    AndroidGameRuntime& rt, AndroidGameAnchors const& a, void const* block
) noexcept {
    try {
        auto const scan = scanCompoundVersion(game::world::internal::saveCompound(
            rt, static_cast<uint8_t const*>(block) + a.blockSerializationIdOff
        ));
        return scan.valid ? scan.intVersion : std::nullopt;
    } catch (...) {
        return std::nullopt;
    }
}

[[nodiscard]] std::optional<int32_t> readPaletteBlockVersion(
    AndroidGameRuntime&       rt,
    void*                     clientInstance,
    AndroidGameAnchors const& a
) noexcept {
    if (a.levelBlockPaletteOff < 0 || !isSanePtr(clientInstance) || !isCodePtrInImage(a.ciGetLevelVa, a)) {
        return std::nullopt;
    }
    try {
        void* const level = reinterpret_cast<CiPtrFn>(mc::stripTag(a.ciGetLevelVa))(clientInstance);
        if (!isSanePtr(level)) return std::nullopt;
        try {
            auto const scan = scanCompoundVersion(game::world::internal::saveBlock(rt, level, 0u));
            if (scan.valid && scan.intVersion) return scan.intVersion;
        } catch (...) {
            // A malformed sample does not invalidate the rest of the palette.
        }
        if (a.blockPaletteSeqVecOff >= 0) {
            void* const palette = readField<void*>(level, a.levelBlockPaletteOff);
            if (!isSanePtr(palette)) return std::nullopt;
            auto const* const entries = readField<void const* const*>(palette, a.blockPaletteSeqVecOff);
            auto const begin = mc::stripTag(entries);
            auto const end   = mc::stripTag(
                readField<uintptr_t>(palette, a.blockPaletteSeqVecOff + static_cast<int32_t>(sizeof(uintptr_t)))
            );
            if (!isSaneAddr(begin) || !isSaneAddr(end) || end <= begin || (end - begin) % sizeof(void*) != 0) {
                return std::nullopt;
            }
            auto const count = (end - begin) / sizeof(void*);
            if (count > (size_t{1} << 20)) return std::nullopt; // Same sanity limit as saveBlock.
            for (size_t i = 0; i < count; ++i) {
                if (!isSanePtr(entries[i])) continue;
                if (auto version = readBlockVersion(rt, a, entries[i])) return version;
            }
        }
        return std::nullopt;
    } catch (...) {
        return std::nullopt;
    }
}

struct PersistentBlockWarnThrottle {
    static constexpr uint32_t kInitialBurst = 8u;
    std::atomic<uint32_t>     count{0u};
    std::atomic<int64_t>      lastLogMs{0};

    bool shouldLog() noexcept {
        auto const n = count.fetch_add(1u, std::memory_order_relaxed);
        if (n < kInitialBurst) return true;
        auto const nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now().time_since_epoch()
        )
                               .count();
        auto prev = lastLogMs.load(std::memory_order_relaxed);
        if (nowMs - prev < 5000) return false;
        return lastLogMs.compare_exchange_strong(prev, nowMs, std::memory_order_relaxed);
    }
};

void warnPersistentBlockFailure(
    PersistentBlockWarnThrottle& throttle,
    char const*                  stage,
    int32_t                      x,
    int32_t                      y,
    int32_t                      z,
    uint32_t                     layer,
    int32_t                      state
) noexcept {
    if (!throttle.shouldLog()) return;
    try {
        playback::log::warn(
            game::activeContext(),
            "Persistent block update failed: stage={}, pos=({}, {}, {}), layer={}, state={}",
            stage,
            x,
            y,
            z,
            layer,
            state
        );
    } catch (...) {
    }
}

void* resolveDimensionChunkSource(
    void*                     clientInstance,
    AndroidGameAnchors const& a,
    int32_t                   dimensionId,
    void**                    outLevel,
    void**                    outDimension
) noexcept {
    if (outLevel) *outLevel = nullptr;
    if (outDimension) *outDimension = nullptr;
    if (!isSanePtr(clientInstance) || dimensionId < 0 || a.dimensionChunkSourceOff < 0
        || !isCodePtrInImage(a.ciGetLevelVa, a))
        return nullptr;
    void* const level = reinterpret_cast<CiPtrFn>(mc::stripTag(a.ciGetLevelVa))(clientInstance);
    if (!isSanePtr(level)) return nullptr;
    auto const lookup = reinterpret_cast<GetDimensionFn>(
        resolveInstanceVtableFn(level, a.clientLevelGetDimensionSlot, a.clientLevelGetDimensionVa, a)
    );
    if (!lookup) return nullptr;
    WeakRefSret const dim = lookup(level, dimensionId);
    if (!isSanePtr(dim.ptr)) return nullptr;
    void* const source = readField<void*>(dim.ptr, a.dimensionChunkSourceOff);
    if (!isSanePtr(source)) return nullptr;
    if (outLevel) *outLevel = level;
    if (outDimension) *outDimension = dim.ptr;
    return source;
}

ScopedMcSharedPtr fetchExistingLevelChunk(void* source, AndroidGameAnchors const& a, int32_t x, int32_t z) noexcept {
    if (!isSanePtr(source)) return ScopedMcSharedPtr{AndroidGameRuntime::RawSharedPtr{}};
    auto const         fetch = reinterpret_cast<GetExistingChunkFn>(resolveInstanceVtableFn(
        source,
        a.networkChunkSourceGetExistingChunkSlot,
        a.networkChunkSourceGetExistingChunkVa,
        a
    ));
    ChunkPosData const pos{x, z};
    return ScopedMcSharedPtr{fetch ? fetch(source, &pos) : AndroidGameRuntime::RawSharedPtr{}};
}

} // namespace

bool AndroidGameRuntime::hasChunkSourceBinding() const noexcept {
    auto const& a = mDetourAnchors;
    return !mStopping.load() && a.hasChunkSourceAnchors() && a.ciGetLevelVa && a.clientLevelGetDimensionVa;
}

bool AndroidGameRuntime::hasSubChunkRequestBinding() const noexcept {
    return !mStopping.load() && mDetourAnchors.hasSubChunkRequestAnchors();
}

bool AndroidGameRuntime::hasChunkDirtyBinding() const noexcept {
    return !mStopping.load() && mDetourAnchors.hasChunkDirtyAnchors() && mDetourAnchors.ciGetLevelRendererVa;
}

bool AndroidGameRuntime::hasResidentChunk(int32_t dim, int32_t x, int32_t z) const noexcept {
    if (!isOnGameThread() || !hasChunkSourceBinding()) return false;
    auto const& a      = mDetourAnchors;
    auto*       source = resolveDimensionChunkSource(mClientInstance.load(), a, dim, nullptr, nullptr);
    auto const  chunk  = fetchExistingLevelChunk(source, a, x, z);
    return isSanePtr(chunk.sp.ptr);
}

bool AndroidGameRuntime::notifySubChunkRequestManager(int32_t dim, int32_t x, int32_t z, int8_t sy) {
    auto const& a = mDetourAnchors;
    if (!isOnGameThread() || !hasChunkSourceBinding() || !hasSubChunkRequestBinding()
        || !isCodePtrInImage(a.clientLevelOnSubChunkLoadedVa, a))
        return false;
    void*      level{};
    auto*      source = resolveDimensionChunkSource(mClientInstance.load(), a, dim, &level, nullptr);
    auto const chunk  = fetchExistingLevelChunk(source, a, x, z);
    if (!isSanePtr(chunk.sp.ptr)) return false;
    reinterpret_cast<OnSubChunkLoadedFn>(mc::stripTag(a.clientLevelOnSubChunkLoadedVa))(
        level,
        source,
        chunk.sp.ptr,
        sy,
        true
    );
    return true;
}

using RenderChunkOnAreaChangedFn =
    void (*)(void* coordinator, void* blockSource, BlockPosData const* minPos, BlockPosData const* maxPos);

bool AndroidGameRuntime::markChunkDirty(int32_t dim, int32_t x, int32_t z) {
    auto const& a = mDetourAnchors;
    if (!isOnGameThread() || !hasChunkSourceBinding() || !hasChunkDirtyBinding() || x < INT32_MIN / 16
        || x > INT32_MAX / 16 || z < INT32_MIN / 16 || z > INT32_MAX / 16
        || !isCodePtrInImage(a.levelChunkRecomputeHeightMapVa, a) || !isCodePtrInImage(a.ciGetLevelRendererVa, a)
        || !isCodePtrInImage(a.levelRendererGetRenderChunkCoordinatorVa, a)
        || !isCodePtrInImage(a.renderChunkCoordinatorSetDirtyVa, a))
        return false;
    void* const ci     = mClientInstance.load();
    void*       dimPtr = nullptr;
    auto*       source = resolveDimensionChunkSource(ci, a, dim, nullptr, &dimPtr);
    auto const  chunk  = fetchExistingLevelChunk(source, a, x, z);
    if (!isSanePtr(chunk.sp.ptr)) return false;
    reinterpret_cast<LevelChunkRecomputeHeightMapFn>(mc::stripTag(a.levelChunkRecomputeHeightMapVa))(
        chunk.sp.ptr,
        false
    );
    void* const renderer = reinterpret_cast<CiPtrFn>(mc::stripTag(a.ciGetLevelRendererVa))(ci);
    if (!isSanePtr(renderer)) return false;
    ScopedMcSharedPtr const coordinator{
        reinterpret_cast<GetRenderChunkCoordinatorFn>(mc::stripTag(a.levelRendererGetRenderChunkCoordinatorVa))(
            renderer,
            dim
        )
    };
    if (!isSanePtr(coordinator.sp.ptr)) return false;
    auto const [minY, maxY] = readDimensionHeightRange(dim);
    if (maxY <= minY) return false;
    BlockPosData const lo{x * 16, minY, z * 16};
    BlockPosData const hi{lo.x + 15, maxY - 1, lo.z + 15};
    if (isSanePtr(dimPtr) && isCodePtrInImage(a.dimGetBlockSourceVa, a)) {
        void* const blockSource = reinterpret_cast<CiPtrFn>(mc::stripTag(a.dimGetBlockSourceVa))(dimPtr);
        if (isSanePtr(blockSource)) {
            if (auto const onAreaChanged = reinterpret_cast<RenderChunkOnAreaChangedFn>(resolveInstanceVtableFn(
                    coordinator.sp.ptr,
                    a.renderChunkCoordinatorOnAreaChangedSlot,
                    a.renderChunkCoordinatorOnAreaChangedVa,
                    a
                ))) {
                onAreaChanged(coordinator.sp.ptr, blockSource, &lo, &hi);
            }
        }
    }
    reinterpret_cast<RenderChunkSetDirtyFn>(mc::stripTag(a.renderChunkCoordinatorSetDirtyVa))(
        coordinator.sp.ptr,
        &lo,
        &hi,
        true,
        true,
        false
    );
    return true;
}

void* AndroidGameRuntime::localBlockSourceOnGameThread() const {
    auto const& a  = mDetourAnchors;
    void* const ci = mClientInstance.load();
    if (!isOnGameThread() || mStopping.load() || !isInWorld() || isDimensionTransitionScreenVisible() || !isSanePtr(ci)
        || !isCodePtrInImage(a.ciGetLocalPlayerVa, a))
        return nullptr;
    void* const player = reinterpret_cast<CiGetLocalPlayerFn>(mc::stripTag(a.ciGetLocalPlayerVa))(ci);
    if (!isSanePtr(player)) return nullptr;
    if (isCodePtrInImage(a.actorGetDimensionBlockSourceVa, a)) {
        void* const source = reinterpret_cast<CiPtrFn>(mc::stripTag(a.actorGetDimensionBlockSourceVa))(player);
        if (isSanePtr(source)) return source;
    }
    int32_t const id = readLocalDimensionId();
    if (id < 0 || !isCodePtrInImage(a.ciGetLevelVa, a) || !isCodePtrInImage(a.clientLevelGetDimensionVa, a)
        || !isCodePtrInImage(a.dimGetBlockSourceVa, a))
        return nullptr;
    void* const level = reinterpret_cast<CiPtrFn>(mc::stripTag(a.ciGetLevelVa))(ci);
    if (!isSanePtr(level)) return nullptr;
    using DimensionLookup = RawSharedPtr (*)(void*, int32_t);
    auto const ref        = reinterpret_cast<DimensionLookup>(mc::stripTag(a.clientLevelGetDimensionVa))(level, id);
    if (!isSanePtr(ref.ptr)) return nullptr;
    return reinterpret_cast<CiPtrFn>(mc::stripTag(a.dimGetBlockSourceVa))(ref.ptr);
}

bool AndroidGameRuntime::hasPersistentBlockHooks() const noexcept {
    auto const& a = mDetourAnchors;
    return hasChunkSourceBinding() && hasDimensionProfileBinding() && a.hasPersistentBlockHooks() && hasPersistentNbtHooks(a)
        && isValidVtable(a.vtableBlockSource, a) && isCodePtrInImage(a.ciGetLocalPlayerVa, a)
        && isCodePtrInImage(a.actorGetDimensionBlockSourceVa, a) && isCodePtrInImage(a.tryGetBlockFromNbtVa, a)
        && isCodePtrInImage(a.blockSourceGetBlockVa, a) && isCodePtrInImage(a.blockSourceGetExtraBlockVa, a)
        && (isCodePtrInImage(a.compoundTagWriteVa, a) || isCodePtrInImage(a.nbtIoWriteVa, a))
        && isValidVtable(a.vtableBinaryStream, a) && isValidVtable(a.vtableVarIntDataOutput, a)
        && isCodePtrInImage(a.blockSourceSetBlockVa, a) && isCodePtrInImage(a.blockSourceSetExtraBlockVa, a);
}

PersistentBlockApplyResult
AndroidGameRuntime::applyPersistentBlockUpdatesOnGameThread(core::format::PersistentBlockUpdates const& batch) {
    auto const count = static_cast<uint32_t>(batch.entries.size());
    if (!isOnGameThread() || !hasPersistentBlockHooks()) return {0, 0, 0, batch.entries};
    int32_t const dimension = readLocalDimensionId();
    if (dimension < 0) return {0, 0, 0, batch.entries};
    if (dimension != batch.dimensionId) return {0, count, 0, {}};
    void* const source = localBlockSourceOnGameThread();
    if (!isSanePtr(source)) return {0, 0, 0, batch.entries};

    struct BlockPos {
        int32_t x, y, z;
    };
    using TryGetBlock       = McTryGetBlockResult (*)(void const*, void*);
    using GetBlock          = void const* (*)(void const*, BlockPos const*);
    using SetBlock          = bool (*)(void*, BlockPos const*, void const*, int, void*, void const*);
    using SetExtraBlock     = bool (*)(void*, BlockPos const*, void const*, int);
    auto const& a           = mDetourAnchors;
    auto const  tryGetBlock = reinterpret_cast<TryGetBlock>(mc::stripTag(a.tryGetBlockFromNbtVa));
    auto const  setBlock    = reinterpret_cast<SetBlock>(
        resolveInstanceVtableFn(source, a.blockSourceSetBlockSlot, a.blockSourceSetBlockVa, a)
    );
    auto const setExtraBlock = reinterpret_cast<SetExtraBlock>(
        resolveInstanceVtableFn(source, a.blockSourceSetExtraBlockSlot, a.blockSourceSetExtraBlockVa, a)
    );
    auto const getBlock = reinterpret_cast<GetBlock>(
        resolveInstanceVtableFn(source, a.blockSourceGetBlockSlot, a.blockSourceGetBlockVa, a)
    );
    auto const getExtraBlock = reinterpret_cast<GetBlock>(
        resolveInstanceVtableFn(source, a.blockSourceGetExtraBlockSlot, a.blockSourceGetExtraBlockVa, a)
    );
    if (!getBlock || !getExtraBlock || !setBlock || !setExtraBlock) return {0, 0, 0, batch.entries};

    void* const chunkSource = resolveDimensionChunkSource(mClientInstance.load(), a, dimension, nullptr, nullptr);
    if (!isSanePtr(chunkSource)) return {0, 0, 0, batch.entries};
    bool degraded = false;
    auto const [minY, maxY] = readDimensionHeightRange(dimension, &degraded);
    if (degraded || maxY <= minY) return {0, 0, 0, batch.entries};

    // W4.9: structure change context, shared by all primary-layer writes in this batch.
    alignas(abi::ChangeContext::Alignment) uint8_t changeCtx[abi::ChangeContext::Size]{};
    constexpr uint32_t structure = abi::ChangeContext::Structure;
    std::memcpy(changeCtx + abi::ChangeContext::StructureOff, &structure, sizeof(structure));
    changeCtx[abi::ChangeContext::FlagOff] = 1;

    uint32_t               applied            = 0;
    uint32_t               idempotent         = 0;
    uint32_t               deferred           = 0;
    uint32_t               dropped            = 0;
    uint32_t               nbtDecodeFailed    = 0;
    uint32_t               tryGetBlockFailed  = 0;
    uint32_t               setBlockFailed     = 0;
    uint32_t               invalidLayerFailed = 0;
    bool                   versionLookedUp    = false;
    std::optional<int32_t> runtimeBlockVersion{};

    static PersistentBlockWarnThrottle nbtDecodeThrottle;
    static PersistentBlockWarnThrottle tryGetBlockThrottle;
    static PersistentBlockWarnThrottle setBlockThrottle;
    static PersistentBlockWarnThrottle summaryThrottle;

    auto const applyEntry = [&](core::format::PersistentBlockUpdateEntry const& entry) -> ApplyBlockStatus {
        using Action = core::format::PersistentBlockPreflightAction;
        auto const preflight = [&](bool loaded, bool matches) {
            return core::format::preflightPersistentBlockUpdate(entry.layer, entry.y, minY, maxY, loaded, matches);
        };
        // Validate coordinates before native lookup; block identity is known only after decoding.
        auto const bounds = preflight(false, false);
        if (bounds == Action::FailInvalidLayer) {
            ++invalidLayerFailed;
            return ApplyBlockStatus::Failed;
        }
        if (bounds == Action::FailOutOfHeight) return ApplyBlockStatus::Failed;
        auto const chunk = fetchExistingLevelChunk(chunkSource, a, entry.x >> 4, entry.z >> 4);
        bool const loaded = isSanePtr(chunk.sp.ptr)
            && __atomic_load_n(static_cast<uint8_t const*>(chunk.sp.ptr) + a.levelChunkLoadStateOff, __ATOMIC_ACQUIRE)
                   == a.levelChunkStateLoadedVal;
        if (preflight(loaded, false) == Action::DeferMissingChunk) return ApplyBlockStatus::Deferred;
        std::string_view nbtView = entry.blockNbt;
        std::string      patchedNbt;
        auto const       versionScan = scanCompoundVersion(nbtView);
        using core::format::BlockNbtVersionAction;
        // Reject malformed NBT before native reads. Only a missing key needs runtime versions.
        auto versionPlan = core::format::planBlockNbtVersion(
            versionScan.valid, versionScan.hasVersionKey, versionScan.intVersion, std::nullopt, std::nullopt
        );
        if (versionPlan.action == BlockNbtVersionAction::Fail) {
            ++nbtDecodeFailed;
            return ApplyBlockStatus::Failed;
        }
        BlockPos const pos{entry.x, entry.y, entry.z};
        auto const* existing = (entry.layer == 0 ? getBlock : getExtraBlock)(source, &pos);
        if (!isSanePtr(existing)) return ApplyBlockStatus::Deferred;
        if (versionPlan.action == BlockNbtVersionAction::Defer) {
            if (!isPacketCodecReady() || !mcDeleteFn()) return ApplyBlockStatus::Deferred;
            auto const existingVersion = readBlockVersion(*this, a, existing);
            if (!existingVersion && !versionLookedUp) {
                versionLookedUp     = true;
                runtimeBlockVersion = readPaletteBlockVersion(*this, mClientInstance.load(), a);
            }
            versionPlan = core::format::planBlockNbtVersion(
                versionScan.valid, versionScan.hasVersionKey, versionScan.intVersion, existingVersion, runtimeBlockVersion
            );
            if (versionPlan.action != BlockNbtVersionAction::Patch) return ApplyBlockStatus::Deferred;
            patchedNbt = patchCompoundVersion(nbtView, versionScan, versionPlan.targetVersion);
            if (patchedNbt.empty()) return ApplyBlockStatus::Failed;
            nbtView = patchedNbt;
        }
        auto const tag = readPersistentTag(a, nbtView);
        if (!tag) {
            ++nbtDecodeFailed;
            warnPersistentBlockFailure(nbtDecodeThrottle, "nbt_decode", entry.x, entry.y, entry.z, entry.layer, 0);
            return ApplyBlockStatus::Failed;
        }
        auto const result = tryGetBlock(tag.get(), nullptr);
        if (result.state != 2 || !result.block) {
            ++tryGetBlockFailed;
            warnPersistentBlockFailure(
                tryGetBlockThrottle,
                "try_get_block",
                entry.x,
                entry.y,
                entry.z,
                entry.layer,
                result.state
            );
            return ApplyBlockStatus::Failed;
        }
        // Both getters and the NBT decoder return canonical palette blocks.
        bool const matches = mc::stripTag(existing) == mc::stripTag(result.block);
        if (preflight(loaded, matches) == Action::SkipIdempotent) return ApplyBlockStatus::Idempotent;
        bool const written = entry.layer == 0 ? setBlock(source, &pos, result.block, 3, nullptr, changeCtx)
                                              : setExtraBlock(source, &pos, result.block, 3);
        if (!written) {
            ++setBlockFailed;
            warnPersistentBlockFailure(setBlockThrottle, "set_block", entry.x, entry.y, entry.z, entry.layer, 0);
            return ApplyBlockStatus::Failed;
        }
        return ApplyBlockStatus::Applied;
    };

    std::vector<core::format::PersistentBlockUpdateEntry> deferredEntries;
    for (auto const& entry : batch.entries) {
        try {
            switch (applyEntry(entry)) {
            case ApplyBlockStatus::Applied: ++applied; break;
            case ApplyBlockStatus::Idempotent: ++idempotent; break;
            case ApplyBlockStatus::Deferred:
                ++deferred;
                deferredEntries.push_back(entry);
                break;
            case ApplyBlockStatus::Failed: ++dropped; break;
            }
        } catch (...) {
            ++dropped;
        }
    }
    if ((dropped > 0 || deferred > 0) && summaryThrottle.shouldLog()) {
        playback::log::warn(
            game::activeContext(),
            "Persistent block update summary: dim={} total={} applied={} idempotent={} deferred={} dropped={} "
            "(nbt_decode={} try_get_block={} set_block={} invalid_layer={})",
            dimension,
            count,
            applied,
            idempotent,
            deferred,
            dropped,
            nbtDecodeFailed,
            tryGetBlockFailed,
            setBlockFailed,
            invalidLayerFailed
        );
    }
    auto const effective = core::format::effectiveAppliedBlockCount({applied, idempotent, dropped});
    return {static_cast<uint32_t>(effective), 0, dropped, std::move(deferredEntries)};
}

bool AndroidGameRuntime::hasBlockRaycastHooks() const noexcept {
    return !mStopping.load() && mDetourAnchors.hasBlockRaycastHooks();
}

std::optional<std::array<int, 3>> AndroidGameRuntime::pickBlockOnGameThread(
    std::array<float, 3> const& origin,
    std::array<float, 3> const& direction,
    float                       maxDistance
) const {
    auto const& a = mDetourAnchors;
    if (!hasBlockRaycastHooks() || !isCodePtrInImage(a.blockSourceClipVa, a)
        || !isCodePtrInImage(a.hitResultWeakRefReleaseVa, a)) {
        return std::nullopt;
    }
    if (!isInWorld() || isDimensionTransitionScreenVisible()) {
        return std::nullopt;
    }
    if (!std::isfinite(origin[0]) || !std::isfinite(origin[1]) || !std::isfinite(origin[2])
        || !std::isfinite(direction[0]) || !std::isfinite(direction[1]) || !std::isfinite(direction[2])
        || !std::isfinite(maxDistance) || maxDistance <= 0.0f) {
        return std::nullopt;
    }
    float const dirLenSq = direction[0] * direction[0] + direction[1] * direction[1] + direction[2] * direction[2];
    float const dirLen   = std::sqrt(dirLenSq);
    if (!std::isfinite(dirLen) || dirLen <= 1e-5f) {
        return std::nullopt;
    }

    void* const source = localBlockSourceOnGameThread();
    if (!isSanePtr(source)) {
        return std::nullopt;
    }

    float const            invLen            = 1.0f / dirLen;
    float const            ux                = direction[0] * invLen;
    float const            uy                = direction[1] * invLen;
    float const            uz                = direction[2] * invLen;
    constexpr float        kSegmentLength    = 16.0f;
    constexpr int          kShapeTypeOutline = 0;
    constexpr int          kSegmentMaxDist   = 17;
    McLibcxxFunction const shouldCheckBlock{};
    auto const             clipFn = reinterpret_cast<ClipFn>(mc::stripTag(a.blockSourceClipVa));

    for (float traveled = 0.0f; traveled < maxDistance; traveled += kSegmentLength) {
        float const segEnd = std::min(traveled + kSegmentLength, maxDistance);
        if (segEnd - traveled <= 1e-5f) {
            break;
        }
        game::Vec3 const segStart{
            origin[0] + ux * traveled,
            origin[1] + uy * traveled,
            origin[2] + uz * traveled,
        };
        game::Vec3 const segTarget{
            origin[0] + ux * segEnd,
            origin[1] + uy * segEnd,
            origin[2] + uz * segEnd,
        };
        auto const result = clipFn(
            source,
            segStart,
            segTarget,
            false,
            kShapeTypeOutline,
            kSegmentMaxDist,
            false,
            false,
            nullptr,
            shouldCheckBlock,
            false
        );
        if (void* const weakCtrl = readField<void*>(result.hit, abi::HitResult::WeakControl)) {
            reinterpret_cast<DeleteVoidFn>(mc::stripTag(a.hitResultWeakRefReleaseVa))(weakCtrl);
        }
        if (readField<uint32_t>(result.hit, abi::HitResult::Type) == 0) {
            return std::array<int, 3>{
                readField<int32_t>(result.hit, abi::HitResult::BlockX),
                readField<int32_t>(result.hit, abi::HitResult::BlockY),
                readField<int32_t>(result.hit, abi::HitResult::BlockZ),
            };
        }
    }
    return std::nullopt;
}

std::optional<std::array<int, 3>> AndroidGameRuntime::pickBlock(
    std::array<float, 3> const& origin,
    std::array<float, 3> const& direction,
    float                       maxDistance
) const {
    if (!isOnGameThread()) {
        return std::nullopt;
    }
    return pickBlockOnGameThread(origin, direction, maxDistance);
}

void AndroidGameRuntime::processPendingBlockPick() {
    std::optional<BlockPickRequest> req;
    {
        std::lock_guard lock(mBlockPickMutex);
        if (!isInWorld() || isDimensionTransitionScreenVisible()) {
            mPendingBlockPick.reset();
            mInProgressBlockPickToken = 0;
            return;
        }
        if (!mPendingBlockPick || mInProgressBlockPickToken != 0) {
            return;
        }
        req.swap(mPendingBlockPick);
        mInProgressBlockPickToken = req->token;
    }
    auto const            hit = pickBlockOnGameThread(req->origin, req->direction, req->maxDistance);
    game::BlockPickResult result{};
    if (hit) result = {true, (*hit)[0], (*hit)[1], (*hit)[2], -1, {}};
    std::lock_guard lock(mBlockPickMutex);
    if (mInProgressBlockPickToken != req->token) {
        return;
    }
    mInProgressBlockPickToken = 0;
    if (mCompletedBlockPick.size() >= 64) {
        mCompletedBlockPick.clear();
    }
    mCompletedBlockPick[req->token] = result;
}

void AndroidGameRuntime::clearBlockPickState() {
    std::lock_guard lock(mBlockPickMutex);
    mPendingBlockPick.reset();
    mInProgressBlockPickToken = 0;
    mCompletedBlockPick.clear();
}

bool AndroidGameRuntime::setRenderChunkHooksEnabled(bool enable) {
    std::lock_guard lock(mRenderChunkMutex);
    if (!enable) {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
        if (mHookOwner) {
            mHookOwner->renderChunkEndRebuildHook.reset();
        }
#endif
        mRenderChunkHooked.store(false, std::memory_order_release);
        return true;
    }

    if (mStopping.load(std::memory_order_acquire)) {
        return false;
    }
    if (mRenderChunkHooked.load(std::memory_order_acquire)) {
        return true;
    }

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    AndroidGameAnchors anchorsCopy;
    bool               initialized = false;
    {
        std::lock_guard lifecycleLock(mLifecycleMutex);
        initialized = mInitialized;
        anchorsCopy = mDetourAnchors;
    }
    if (!initialized || mStopping.load(std::memory_order_acquire) || !mHookOwner) {
        return false;
    }

    if (installDetour(
            anchorsCopy.renderChunkEndRebuildVa,
            anchorsCopy,
            hookEntry<&renderChunkEndRebuildDetour>(),
            mOrigRenderChunkEndRebuild,
            mHookOwner->renderChunkEndRebuildHook,
            mRenderChunkHooked,
            "RenderChunkShared::endRebuild"
        )) {
        playback::log::info(game::activeContext(), "AndroidGameRuntime: hooked RenderChunkShared::endRebuild");
        return true;
    }
    return false;
#else
    playback::log::warn(
        game::activeContext(),
        "AndroidGameRuntime: RenderChunk hooks unavailable without preloader hook backend"
    );
    return false;
#endif
}

bool AndroidGameRuntime::isRenderChunkHooksInstalled() const noexcept {
    return mRenderChunkHooked.load(std::memory_order_acquire);
}

uint64_t AndroidGameRuntime::renderChunkRebuildCount() const noexcept {
    return mRenderChunkRebuildCount.load(std::memory_order_acquire);
}

void AndroidGameRuntime::clearRenderChunkMeshData(void* renderChunkShared) const noexcept {
    if (mStopping.load(std::memory_order_acquire) || !isSanePtr(renderChunkShared)) {
        return;
    }
    AndroidGameAnchors const& a = mDetourAnchors;
    if (!isCodePtrInImage(a.renderChunkClearMeshDataVa, a)) {
        return;
    }
    reinterpret_cast<RenderChunkVoidFn>(mc::stripTag(a.renderChunkClearMeshDataVa))(renderChunkShared);
}

void AndroidGameRuntime::resetRenderChunkGeometry(void* renderChunkGeometry) const noexcept {
    if (mStopping.load(std::memory_order_acquire) || !isSanePtr(renderChunkGeometry)) {
        return;
    }
    AndroidGameAnchors const& a = mDetourAnchors;
    if (!isCodePtrInImage(a.renderChunkGeometryResetVa, a)) {
        return;
    }
    reinterpret_cast<RenderChunkVoidFn>(mc::stripTag(a.renderChunkGeometryResetVa))(renderChunkGeometry);
}

uintptr_t AndroidGameRuntime::onRenderChunkEndRebuild(
    void*     renderChunkShared,
    uintptr_t a1,
    uintptr_t a2,
    uintptr_t a3,
    uintptr_t a4,
    uintptr_t a5,
    uintptr_t a6,
    uintptr_t a7
) {
    DetourDepthGuard depthGuard(mActiveDetours);

    auto            orig = reinterpret_cast<RenderChunkEndRebuildFn>(loadOrigPtr(mOrigRenderChunkEndRebuild));
    uintptr_t const ret  = orig ? orig(renderChunkShared, a1, a2, a3, a4, a5, a6, a7) : 0;
    if (!mStopping.load(std::memory_order_acquire)) {
        mRenderChunkRebuildCount.fetch_add(1u, std::memory_order_relaxed);
    }
    return ret;
}

bool AndroidGameRuntime::hasSubChunkDirectHooks() const noexcept {
    return !mStopping.load(std::memory_order_acquire) && mDetourAnchors.hasSubChunkDirectHooks();
}

int32_t AndroidGameRuntime::subChunkStride() const noexcept {
    if (mStopping.load(std::memory_order_acquire)) {
        return -1;
    }
    return mDetourAnchors.subChunkStride;
}

bool AndroidGameRuntime::resetSubChunkLights(void* subChunk, bool resetBlockLight, bool resetSkyLight) const noexcept {
    if (mStopping.load(std::memory_order_acquire) || !isSanePtr(subChunk)) {
        return false;
    }
    AndroidGameAnchors const& a = mDetourAnchors;
    if (!isCodePtrInImage(a.subChunkResetLightsVa, a)) {
        return false;
    }
    reinterpret_cast<SubChunkResetLightsFn>(mc::stripTag(a.subChunkResetLightsVa))(
        subChunk,
        resetBlockLight,
        resetSkyLight
    );
    return true;
}

bool AndroidGameRuntime::resetSubChunk(
    void*       subChunk,
    void const* block,
    bool        resetBlockLight,
    bool        resetSkyLight
) const noexcept {
    if (mStopping.load(std::memory_order_acquire)) {
        return false;
    }
    AndroidGameAnchors const& a = mDetourAnchors;
    return subChunkBlockResetImpl(a.subChunkResetVa, a, subChunk, block, resetBlockLight, resetSkyLight);
}

bool AndroidGameRuntime::setSubChunkBlocksToUniform(
    void*       subChunk,
    void const* block,
    bool        resetBlockLight,
    bool        resetSkyLight
) const noexcept {
    if (mStopping.load(std::memory_order_acquire)) {
        return false;
    }
    AndroidGameAnchors const& a = mDetourAnchors;
    return subChunkBlockResetImpl(a.subChunkSetBlocksToUniformVa, a, subChunk, block, resetBlockLight, resetSkyLight);
}

void* AndroidGameRuntime::getLevelChunkSubChunk(void* levelChunk, int16_t absY) const noexcept {
    if (mStopping.load(std::memory_order_acquire) || !isSanePtr(levelChunk)) {
        return nullptr;
    }
    AndroidGameAnchors const& a = mDetourAnchors;
    if (isCodePtrInImage(a.levelChunkGetSubChunkVa, a)) {
        void* const sc =
            reinterpret_cast<LevelChunkGetSubChunkFn>(mc::stripTag(a.levelChunkGetSubChunkVa))(levelChunk, absY);
        return isSanePtr(sc) ? sc : nullptr;
    }
    return a.levelChunkGetSubChunkVa == 0 ? inlineSubChunk(levelChunk, absY, a).ptr : nullptr;
}

bool AndroidGameRuntime::isSubChunkPlaceHolder(void* subChunk) const noexcept {
    if (mStopping.load(std::memory_order_acquire) || !isSanePtr(subChunk)) return true;
    auto const& a = mDetourAnchors;
    if (isCodePtrInImage(a.subChunkIsPlaceHolderVa, a))
        return reinterpret_cast<SubChunkBoolFn>(mc::stripTag(a.subChunkIsPlaceHolderVa))(subChunk);
    if (!isCodePtrInImage(a.placeholderBlockLookupVa, a) || !isSaneAddr(a.placeholderBlockRegVa)
        || !isSaneAddr(a.placeholderBlockNameVa) || a.subChunkBlocksOff < 0)
        return true;
    using PlaceholderLookupFn = void const* (*)(void const*, void const*, uint8_t);
    using LayerIsUniformFn    = bool (*)(void*, void const*);
    auto const* blk = reinterpret_cast<PlaceholderLookupFn>(mc::stripTag(a.placeholderBlockLookupVa))(
        reinterpret_cast<void const*>(a.placeholderBlockRegVa),
        reinterpret_cast<void const*>(a.placeholderBlockNameVa),
        1u
    );
    if (!isSanePtr(blk)) return true;
    auto* layer0 = readField<void*>(subChunk, a.subChunkBlocksOff);
    auto* layer1 = readField<void*>(subChunk, a.subChunkBlocksOff + 8);
    if (!isSanePtr(layer0)) return true;
    auto fn0 = reinterpret_cast<LayerIsUniformFn>(resolveInstanceVtableFn(layer0, 2, 0, a));
    if (!fn0) return true;
    if (!fn0(layer0, blk)) return false;
    if (!isSanePtr(layer1)) return true;
    auto fn1 = reinterpret_cast<LayerIsUniformFn>(resolveInstanceVtableFn(layer1, 2, 0, a));
    if (!fn1) return true;
    return fn1(layer1, blk);
}

uintptr_t AndroidGameRuntime::levelChunkDeserializeSubChunkFn() const noexcept {
    if (mStopping.load(std::memory_order_acquire)) {
        return 0;
    }
    AndroidGameAnchors const& a = mDetourAnchors;
    return isCodePtrInImage(a.levelChunkDeserializeSubChunkVa, a) ? mc::stripTag(a.levelChunkDeserializeSubChunkVa) : 0;
}

uintptr_t AndroidGameRuntime::levelChunkDeserializeBiomesFn() const noexcept {
    if (mStopping.load(std::memory_order_acquire)) {
        return 0;
    }
    AndroidGameAnchors const& a = mDetourAnchors;
    return isCodePtrInImage(a.levelChunkDeserializeBiomesVa, a) ? mc::stripTag(a.levelChunkDeserializeBiomesVa) : 0;
}

uintptr_t AndroidGameRuntime::levelChunkDeserializeBorderBlocksFn() const noexcept {
    if (mStopping.load(std::memory_order_acquire)) {
        return 0;
    }
    AndroidGameAnchors const& a = mDetourAnchors;
    return isCodePtrInImage(a.levelChunkDeserializeBorderBlocksVa, a)
             ? mc::stripTag(a.levelChunkDeserializeBorderBlocksVa)
             : 0;
}

} // namespace playback::platform::android
