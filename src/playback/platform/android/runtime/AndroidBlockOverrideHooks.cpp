#include "playback/platform/android/runtime/AndroidBlockOverrideHooks.h"

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)

#include "playback/core/replay/BlockOverridePolicy.h"
#include "playback/exporting/ExportActivity.h"
#include "playback/platform/android/abi/Structs.h"
#include "playback/platform/android/drivers/WorldInternal.h"
#include "playback/platform/android/mc/Context.h"
#include "playback/platform/android/mc/RuntimeInternal.h"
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

void captureBlockOverride(BlockPos const* pos, void const* block, uint32_t layer) noexcept {
    try {
        if (core::replay::isInternalBlockWrite()) return;
        if (!detail::isSanePtr(pos) || !detail::isSanePtr(block)) return;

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
                  && session.gameType != 6;
        }
        if (!active) return;

        int32_t const dim = rt.readLocalDimensionId();
        if (dim < 0) return;

        auto const& a   = rt.anchors();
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
    captureBlockOverride(pos, block, 0u);
    return true;
}

bool setExtraBlockDetour(void* self, BlockPos const* pos, void const* block, int updateFlags) {
    auto const orig = reinterpret_cast<SetExtraBlockFn>(detail::loadOrigPtr(hookState().origSetExtraBlock));
    if (!orig) return false;
    bool const ok = orig(self, pos, block, updateFlags);
    if (!ok) return false;
    if (core::replay::isInternalBlockWrite()) return true;
    captureBlockOverride(pos, block, 1u);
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
    if (okSet || okExtra) {
        playback::log::info(
            game::activeContext(),
            "AndroidBlockOverrideHooks: installed (setBlock={} setExtraBlock={})",
            okSet,
            okExtra
        );
    }
    return okSet || okExtra;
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
