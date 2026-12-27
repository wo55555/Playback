#include "playback/platform/android/runtime/AndroidBlockOverrideHooks.h"

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)

#include "playback/core/replay/BlockOverridePolicy.h"
#include "playback/core/replay/ReplayWorldSpec.h"
#include "playback/exporting/ExportActivity.h"
#include "playback/platform/android/abi/Structs.h"
#include "playback/platform/android/drivers/WorldInternal.h"
#include "playback/platform/android/mc/AddressNorm.h"
#include "playback/platform/android/mc/Context.h"
#include "playback/platform/android/mc/RuntimeInternal.h"
#include "playback/platform/android/runtime/AndroidWeatherPin.h"
#include "playback/utils/Log.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

namespace playback::platform::android {
namespace {

struct BlockPos {
    int32_t x, y, z;
};

using SetBlockFn      = bool (*)(void*, BlockPos const*, void const*, int, void*, void const*);
using SetExtraBlockFn = bool (*)(void*, BlockPos const*, void const*, int);

// Singleton lifetime required by detail::HookHandle.
struct HookState {
    detail::HookHandle setBlockHook{};
    detail::HookHandle setExtraBlockHook{};
    void*              origSetBlock{nullptr};
    void*              origSetExtraBlock{nullptr};
    std::atomic<bool>  setBlockHooked{false};
    std::atomic<bool>  setExtraBlockHooked{false};
};

HookState& hookState() noexcept {
    static HookState state;
    return state;
}

[[nodiscard]] bool isStructureChangeContext(void const* changeCtx) noexcept {
    if (!detail::isSanePtr(changeCtx)) return false;
    uint32_t kind = 0;
    std::memcpy(&kind, static_cast<uint8_t const*>(changeCtx) + abi::ChangeContext::StructureOff, sizeof(kind));
    return kind == abi::ChangeContext::Structure;
}

[[nodiscard]] bool canSerializeBlockNbt(AndroidGameRuntime const& rt) noexcept {
    auto const& a = rt.anchors();
    return a.blockSerializationIdOff >= 0 && detail::isValidVtable(a.vtableCompoundTag, a)
        && (detail::isCodePtrInImage(a.compoundTagWriteVa, a) || detail::isCodePtrInImage(a.nbtIoWriteVa, a))
        && rt.isPacketCodecReady() && rt.mcDeleteFn() != nullptr && detail::isValidVtable(a.vtableBinaryStream, a)
        && detail::isValidVtable(a.vtableVarIntDataOutput, a);
}

using GetDimensionIdFn = int32_t (*)(void*);

[[nodiscard]] void* resolveBlockSourceLevel(void* blockSource, AndroidGameAnchors const& a) noexcept {
    if (detail::isCodePtrInImage(a.blockSourceGetLevelVa, a)) {
        auto const fn = reinterpret_cast<detail::CiPtrFn>(
            detail::resolveInstanceVtableFn(blockSource, a.blockSourceGetLevelSlot, a.blockSourceGetLevelVa, a)
        );
        return fn ? fn(blockSource) : nullptr;
    }
    if (a.blockSourceLevelOff >= 0) {
        return detail::readField<void*>(blockSource, static_cast<int32_t>(a.blockSourceLevelOff));
    }
    return nullptr;
}

[[nodiscard]] bool hasBlockSourceDimensionIdAnchor(AndroidGameAnchors const& a) noexcept {
    return detail::isCodePtrInImage(a.blockSourceGetDimensionIdVa, a)
        || (a.blockSourceDimensionOff >= 0
            && (a.dimensionGetIdSlot >= 0 || detail::isCodePtrInImage(a.dimensionGetIdVa, a)));
}

[[nodiscard]] std::optional<int32_t>
readBlockSourceDimensionId(void* blockSource, AndroidGameAnchors const& a) noexcept {
    if (detail::isCodePtrInImage(a.blockSourceGetDimensionIdVa, a)) {
        auto const fn = reinterpret_cast<GetDimensionIdFn>(detail::resolveInstanceVtableFn(
            blockSource,
            a.blockSourceGetDimensionIdSlot,
            a.blockSourceGetDimensionIdVa,
            a
        ));
        if (fn) return fn(blockSource);
    }
    if (a.blockSourceDimensionOff >= 0
        && (a.dimensionGetIdSlot >= 0 || detail::isCodePtrInImage(a.dimensionGetIdVa, a))) {
        void* const dimPtr = detail::readField<void*>(blockSource, static_cast<int32_t>(a.blockSourceDimensionOff));
        if (!detail::isSanePtr(dimPtr)) return std::nullopt;
        auto const fn = reinterpret_cast<GetDimensionIdFn>(
            detail::resolveInstanceVtableFn(dimPtr, a.dimensionGetIdSlot, a.dimensionGetIdVa, a)
        );
        if (fn) return fn(dimPtr);
    }
    return std::nullopt;
}

[[nodiscard]] void* resolveLocalBlockSource(
    void*                     ci,
    AndroidGameAnchors const& a,
    int32_t                   localDim
) noexcept {
    if (!detail::isSanePtr(ci) || !detail::isCodePtrInImage(a.ciGetLocalPlayerVa, a)) return nullptr;
    void* const player = reinterpret_cast<detail::CiGetLocalPlayerFn>(mc::stripTag(a.ciGetLocalPlayerVa))(ci);
    if (!detail::isSanePtr(player)) return nullptr;
    if (detail::isCodePtrInImage(a.actorGetDimensionBlockSourceVa, a)) {
        void* const source =
            reinterpret_cast<detail::CiPtrFn>(mc::stripTag(a.actorGetDimensionBlockSourceVa))(player);
        if (detail::isSanePtr(source)) return source;
    }
    if (localDim < 0 || !detail::isCodePtrInImage(a.ciGetLevelVa, a)
        || !detail::isCodePtrInImage(a.clientLevelGetDimensionVa, a)
        || !detail::isCodePtrInImage(a.dimGetBlockSourceVa, a)) {
        return nullptr;
    }
    void* const level = reinterpret_cast<detail::CiPtrFn>(mc::stripTag(a.ciGetLevelVa))(ci);
    if (!detail::isSanePtr(level)) return nullptr;
    auto const lookup = reinterpret_cast<GetDimensionFn>(
        detail::resolveInstanceVtableFn(level, a.clientLevelGetDimensionSlot, a.clientLevelGetDimensionVa, a)
    );
    if (!lookup) return nullptr;
    WeakRefSret const dimRef = lookup(level, localDim);
    if (!detail::isSanePtr(dimRef.ptr)) return nullptr;
    return reinterpret_cast<detail::CiPtrFn>(mc::stripTag(a.dimGetBlockSourceVa))(dimRef.ptr);
}

void captureBlockOverride(void* blockSource, BlockPos const* pos, void const* block, uint32_t layer) noexcept {
    try {
        if (core::replay::isInternalBlockWrite()) return;
        if (!detail::isSanePtr(blockSource) || !detail::isSanePtr(pos) || !detail::isSanePtr(block)) return;

        auto& rt = AndroidGameRuntime::instance();
        if (!rt.isInitialized() || rt.isStopping() || !rt.isOnGameThread()) return;
        if (!canSerializeBlockNbt(rt)) return;

        auto& context = game::activeContext();
        bool  active  = false;
        {
            std::lock_guard lock(context.mutex);
            auto const&     mode    = context.simulation;
            auto const&     session = context.session;
            bool const      exportActive =
                mode.exportTimeline || context.offline.has_value() || exporting::isExportActivityActive()
                || exporting::isOfflineRenderActivityActive();
            active = mode.isolated && mode.joined && session.inWorld && !exportActive && session.gameType >= 0
                  && session.gameType != 6 && !session.levelId.empty()
                  && core::replay::isReplayWorldId(session.levelId);
        }
        if (!active) return;

        int32_t dim = rt.readLocalDimensionId();
        if (dim < 0 || !rt.isInWorld() || rt.isDimensionTransitionScreenVisible()) return;

        auto const& a  = rt.anchors();
        void* const ci = context.clientInstance.load(std::memory_order_acquire);
        bool const  hasLevelAnchor =
            (detail::isCodePtrInImage(a.blockSourceGetLevelVa, a) || a.blockSourceLevelOff >= 0)
            && detail::isCodePtrInImage(a.ciGetLevelVa, a);
        bool const hasDimAnchor = hasBlockSourceDimensionIdAnchor(a);
        if (hasLevelAnchor && hasDimAnchor) {
            if (!detail::isSanePtr(ci)) return;
            void* const localLevel = reinterpret_cast<detail::CiPtrFn>(mc::stripTag(a.ciGetLevelVa))(ci);
            void* const bsLevel    = resolveBlockSourceLevel(blockSource, a);
            if (!detail::isSanePtr(localLevel) || !detail::isSanePtr(bsLevel)
                || mc::stripTag(bsLevel) != mc::stripTag(localLevel)) {
                return;
            }
            auto const bsDim = readBlockSourceDimensionId(blockSource, a);
            if (!bsDim || *bsDim < 0) return;
            dim = *bsDim;
        } else {
            // Safe fallback when BlockSource level/dimension anchors are unresolved: require exact
            // pointer identity against the local player's active dimension BlockSource so
            // integrated-server or other-dimension writes are rejected and `dim` matches `blockSource`.
            void* const localSource = resolveLocalBlockSource(ci, a, dim);
            if (!detail::isSanePtr(localSource) || mc::stripTag(blockSource) != mc::stripTag(localSource)) return;
        }

        std::string nbt = game::world::internal::saveCompound(
            rt,
            static_cast<uint8_t const*>(block) + a.blockSerializationIdOff
        );
        if (nbt.empty()) return;

        std::string canonical = core::replay::decodeCanonicalBlockFromNbt(nbt);
        if (canonical.empty()) return;

        core::replay::notifyLocalBlockOverride(
            {dim, pos->x, pos->y, pos->z, layer, std::move(canonical), std::nullopt}
        );
    } catch (...) {
        // Never allow block override capture failures to unwind into BlockSource.
    }
}

bool setBlockDetour(
    void*           self,
    BlockPos const* pos,
    void const*     block,
    int             updateFlags,
    void*           syncMessage,
    void const*     changeCtx
) {
    auto const orig = reinterpret_cast<SetBlockFn>(detail::loadOrigPtr(hookState().origSetBlock));
    if (!orig) return false;
    bool const ok = orig(self, pos, block, updateFlags, syncMessage, changeCtx);
    if (!ok) return false;
    if (core::replay::isInternalBlockWrite() || isStructureChangeContext(changeCtx)) return true;
    captureBlockOverride(self, pos, block, 0u);
    return true;
}

bool setExtraBlockDetour(void* self, BlockPos const* pos, void const* block, int updateFlags) {
    auto const orig = reinterpret_cast<SetExtraBlockFn>(detail::loadOrigPtr(hookState().origSetExtraBlock));
    if (!orig) return false;
    bool const ok = orig(self, pos, block, updateFlags);
    if (!ok) return false;
    if (core::replay::isInternalBlockWrite()) return true;
    captureBlockOverride(self, pos, block, 1u);
    return true;
}

} // namespace

bool installBlockOverrideCaptureHooks() {
    auto& rt = AndroidGameRuntime::instance();
    if (!rt.isInitialized() || rt.isStopping()) return false;

    auto const& a = rt.anchors();
    if (!detail::isCodePtrInImage(a.blockSourceSetBlockVa, a)
        || !detail::isCodePtrInImage(a.blockSourceSetExtraBlockVa, a) || !canSerializeBlockNbt(rt)) {
        playback::log::warn(
            game::activeContext(),
            "AndroidBlockOverrideHooks: required BlockSource/NBT anchors unresolved; capture hooks skipped"
        );
        return false;
    }

    auto&      state = hookState();
    bool const okSet = detail::installDetour(
        a.blockSourceSetBlockVa,
        a,
        detail::hookEntry<&setBlockDetour>(),
        state.origSetBlock,
        state.setBlockHook,
        state.setBlockHooked,
        "BlockSource::setBlock"
    );
    bool const okExtra = detail::installDetour(
        a.blockSourceSetExtraBlockVa,
        a,
        detail::hookEntry<&setExtraBlockDetour>(),
        state.origSetExtraBlock,
        state.setExtraBlockHook,
        state.setExtraBlockHooked,
        "BlockSource::setExtraBlock"
    );
    if (!okSet || !okExtra) {
        bool const removed = uninstallBlockOverrideCaptureHooks();
        playback::log::warn(
            game::activeContext(),
            "AndroidBlockOverrideHooks: install failed (setBlock={} setExtraBlock={} rollback={})",
            okSet,
            okExtra,
            removed
        );
        return false;
    }
    playback::log::info(game::activeContext(), "AndroidBlockOverrideHooks: installed both BlockSource hooks");
    return true;
}

bool uninstallBlockOverrideCaptureHooks() {
    auto& state = hookState();
    state.setBlockHook.reset();
    state.setExtraBlockHook.reset();
    bool const setBlockRemoved      = !state.setBlockHook.target;
    bool const setExtraBlockRemoved = !state.setExtraBlockHook.target;
    if (setBlockRemoved) state.setBlockHooked.store(false, std::memory_order_release);
    if (setExtraBlockRemoved) state.setExtraBlockHooked.store(false, std::memory_order_release);
    return setBlockRemoved && setExtraBlockRemoved;
}

} // namespace playback::platform::android

#else

namespace playback::platform::android {

bool installBlockOverrideCaptureHooks() { return false; }
bool uninstallBlockOverrideCaptureHooks() { return true; }

} // namespace playback::platform::android

#endif
