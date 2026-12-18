#include "playback/platform/android/runtime/AndroidGameRuntime.h"

#include "playback/core/protocol/PacketIds.h"
#include "playback/platform/android/mc/AddressNorm.h"
#include "playback/platform/android/mc/ChunkInjectionQueue.h"
#include "playback/platform/android/mc/RuntimeInternal.h"

#include "playback/ports/PlatformHost.h"

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
#include <pl/memory/Hook.hpp>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <optional>

namespace playback::platform::android {

using namespace detail;

namespace {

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

bool AndroidGameRuntime::applyNativeSubChunkPayload(game::SubChunkPayload const& p) {
    if (!isOnGameThread() || !mc::validateSubChunkPayload(p) || !hasSubChunkDirectHooks()
        || !hasSubChunkRequestBinding() || !hasChunkDirtyBinding()
        || !hasResidentChunk(p.dimensionId, p.chunkX, p.chunkZ))
        return false;
    // Reset/uniform helpers require a borrowed Block*. Let the native decoder resolve air and palette entries.
    auto const layout =
        mDetourAnchors.packets.subChunkIsCerealLayout ? mc::SubChunkWireLayout::Cereal : mc::SubChunkWireLayout::Legacy;
    auto const wire = mc::buildSubChunkWirePacket(p, layout);
    if (wire.empty() || !injectPacketOnGameThread(core::protocol::PacketIds::SubChunkPacket, wire)) return false;
    return notifySubChunkRequestManager(p.dimensionId, p.chunkX, p.chunkZ, p.subChunkY)
        && markChunkDirty(p.dimensionId, p.chunkX, p.chunkZ);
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
        false
    );
    return true;
}

bool AndroidGameRuntime::markChunkDirty(int32_t dim, int32_t x, int32_t z) {
    auto const& a = mDetourAnchors;
    if (!isOnGameThread() || !hasChunkSourceBinding() || !hasChunkDirtyBinding() || x < INT32_MIN / 16
        || x > INT32_MAX / 16 || z < INT32_MIN / 16 || z > INT32_MAX / 16
        || !isCodePtrInImage(a.levelChunkRecomputeHeightMapVa, a) || !isCodePtrInImage(a.ciGetLevelRendererVa, a)
        || !isCodePtrInImage(a.levelRendererGetRenderChunkCoordinatorVa, a)
        || !isCodePtrInImage(a.renderChunkCoordinatorSetDirtyVa, a))
        return false;
    void* const ci     = mClientInstance.load();
    auto*       source = resolveDimensionChunkSource(ci, a, dim, nullptr, nullptr);
    auto const  chunk  = fetchExistingLevelChunk(source, a, x, z);
    if (!isSanePtr(chunk.sp.ptr)) return false;
    reinterpret_cast<LevelChunkRecomputeHeightMapFn>(mc::stripTag(a.levelChunkRecomputeHeightMapVa))(
        chunk.sp.ptr,
        true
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
    if (maxY < minY) return false;
    BlockPosData const lo{x * 16, minY, z * 16};
    BlockPosData const hi{lo.x + 15, maxY, lo.z + 15};
    reinterpret_cast<RenderChunkSetDirtyFn>(mc::stripTag(a.renderChunkCoordinatorSetDirtyVa))(
        coordinator.sp.ptr,
        &lo,
        &hi,
        false,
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

bool AndroidGameRuntime::hasBlockEntity(int32_t x, int32_t y, int32_t z) const {
    if (!isOnGameThread() || mStopping.load()) return false;
    auto const fn = mDetourAnchors.blockSourceGetBlockEntityVa;
    if (!isCodePtrInImage(fn, mDetourAnchors)) return false;
    void* const source = localBlockSourceOnGameThread();
    struct BlockPos {
        int32_t x, y, z;
    } const pos{x, y, z};
    using GetBlockEntity = void* (*)(void*, BlockPos const*);
    return isSanePtr(source) && reinterpret_cast<GetBlockEntity>(mc::stripTag(fn))(source, &pos);
}

bool AndroidGameRuntime::hasPersistentBlockHooks() const noexcept {
    auto const& a = mDetourAnchors;
    return !mStopping.load() && a.hasPersistentBlockHooks() && hasPersistentNbtHooks(a)
        && isValidVtable(a.vtableBlockSource, a) && isCodePtrInImage(a.ciGetLocalPlayerVa, a)
        && isCodePtrInImage(a.actorGetDimensionBlockSourceVa, a) && isCodePtrInImage(a.tryGetBlockFromNbtVa, a)
        && isCodePtrInImage(a.blockSourceSetBlockVa, a) && isCodePtrInImage(a.blockSourceSetExtraBlockVa, a);
}

ports::PersistentBlockApplyResult
AndroidGameRuntime::applyPersistentBlockUpdatesOnGameThread(core::format::PersistentBlockUpdates const& batch) {
    auto const count = static_cast<uint32_t>(batch.entries.size());
    if (!isOnGameThread() || !hasPersistentBlockHooks()) return {0, 0, 0, count};
    int32_t const dimension = readLocalDimensionId();
    if (dimension >= 0 && dimension != batch.dimensionId) return {0, count, 0, 0};
    void* const source = localBlockSourceOnGameThread();
    if (!isSanePtr(source)) return {0, 0, 0, count};

    struct BlockPos {
        int32_t x, y, z;
    };
    using TryGetBlock       = McTryGetBlockResult (*)(void const*, void*);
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
    if (!setBlock || !setExtraBlock) return {0, 0, 0, count};

    // W4.9: structure change context, shared by all primary-layer writes in this batch.
    alignas(16) uint8_t changeCtx[0x40]{};
    constexpr uint32_t  structure = 0x37;
    std::memcpy(changeCtx + 0x20, &structure, sizeof(structure));
    changeCtx[0x24] = 1;

    uint32_t applied = 0;
    uint32_t dropped = 0;
    for (auto const& entry : batch.entries) {
        try {
            auto const tag = readPersistentTag(a, entry.blockNbt);
            if (!tag) {
                ++dropped;
                continue;
            }
            auto const result = tryGetBlock(tag.get(), nullptr);
            if (result.state != 2 || !result.block) {
                ++dropped;
                continue;
            }
            BlockPos const pos{entry.x, entry.y, entry.z};
            bool const     written = entry.layer == 0 ? setBlock(source, &pos, result.block, 3, nullptr, changeCtx)
                                                      : setExtraBlock(source, &pos, result.block, 3);
            if (written) ++applied;
            else ++dropped;
        } catch (...) {
            ++dropped;
        }
    }
    return {applied, 0, 0, dropped};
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
        ports::RuntimeVec3 const segStart{
            origin[0] + ux * traveled,
            origin[1] + uy * traveled,
            origin[2] + uz * traveled,
        };
        ports::RuntimeVec3 const segTarget{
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
        if (void* const weakCtrl = readField<void*>(result.hit, 0x40)) {
            reinterpret_cast<DeleteVoidFn>(mc::stripTag(a.hitResultWeakRefReleaseVa))(weakCtrl);
        }
        if (readField<uint32_t>(result.hit, 0x18) == 0) {
            return std::array<int, 3>{
                readField<int32_t>(result.hit, 0x20),
                readField<int32_t>(result.hit, 0x24),
                readField<int32_t>(result.hit, 0x28),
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

uint64_t AndroidGameRuntime::requestBlockPick(
    std::array<float, 3> const& origin,
    std::array<float, 3> const& direction,
    float                       maxDistance
) {
    if (!hasBlockRaycastHooks()) {
        return 0;
    }
    std::lock_guard lock(mBlockPickMutex);
    uint64_t const  token = mNextBlockPickToken++;
    if (mNextBlockPickToken == 0) {
        mNextBlockPickToken = 1;
    }
    mPendingBlockPick = BlockPickRequest{token, origin, direction, maxDistance};
    return token;
}

ports::BlockPickResult AndroidGameRuntime::pollBlockPick(uint64_t token) const {
    if (token == 0) {
        return {};
    }
    std::lock_guard lock(mBlockPickMutex);
    if (auto const it = mCompletedBlockPick.find(token); it != mCompletedBlockPick.end()) {
        return it->second;
    }
    if (mInProgressBlockPickToken == token || (mPendingBlockPick && mPendingBlockPick->token == token)) {
        return ports::BlockPickResult{
            ports::BlockPickState::Pending,
            {0, 0, 0}
        };
    }
    return {};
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
    auto const             hit = pickBlockOnGameThread(req->origin, req->direction, req->maxDistance);
    ports::BlockPickResult result{};
    if (hit) {
        result.state    = ports::BlockPickState::Hit;
        result.blockPos = *hit;
    } else {
        result.state = ports::BlockPickState::Miss;
    }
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
        ports::logInfo("AndroidGameRuntime: hooked RenderChunkShared::endRebuild");
        return true;
    }
    return false;
#else
    ports::logWarn("AndroidGameRuntime: RenderChunk hooks unavailable without preloader hook backend");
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
    if (!isCodePtrInImage(a.levelChunkGetSubChunkVa, a)) {
        return nullptr;
    }
    void* const sc =
        reinterpret_cast<LevelChunkGetSubChunkFn>(mc::stripTag(a.levelChunkGetSubChunkVa))(levelChunk, absY);
    return isSanePtr(sc) ? sc : nullptr;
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
