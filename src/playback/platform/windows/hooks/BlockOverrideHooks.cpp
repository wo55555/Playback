#include "playback/platform/windows/hooks/BlockOverrideHooks.h"

#include "playback/core/replay/BlockOverridePolicy.h"
#include "playback/core/replay/ReplayWorldSpec.h"
#include "playback/core/replay/SimulationModePolicy.h"
#include "playback/exporting/ExportActivity.h"
#include "playback/platform/windows/mc/Context.h"

#include "ll/api/memory/Hook.h"

#include "mc/deps/nbt/CompoundTag.h"
#include "mc/world/level/BlockPos.h"
#include "mc/world/level/BlockSource.h"
#include "mc/world/level/block/Block.h"
#include "mc/world/level/block/BlockChangeContext.h"
#include "mc/world/level/block/StatelessBlockChangeContext.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <variant>

namespace playback::platform::windows::hooks {

namespace {

std::atomic_bool gInstalled{false};

template <typename ChangeT>
[[nodiscard]] bool isStructureChange(ChangeT const& change) noexcept {
    if constexpr (requires { change.isStatelessChangeContext(StatelessBlockChangeContext::Structure); }) {
        if (change.isStatelessChangeContext(StatelessBlockChangeContext::Structure)) return true;
    }
    auto const* stateless = std::get_if<StatelessBlockChangeContext>(&(*change.mContextSource));
    return stateless && *stateless == StatelessBlockChangeContext::Structure;
}

void captureBlockChange(BlockSource& source, BlockPos const& pos, Block const& block, uint32_t layer) noexcept {
    try {
        if (!gInstalled.load(std::memory_order_acquire)) return;
        auto const mode = mc::simulationMode();
        if (!mode.isolated || !mode.joined || mode.dimensionTransitionPending || mode.exportTimeline
            || exporting::isExportActivityActive() || exporting::isOfflineRenderActivityActive()) return;

        auto& c = game::activeContext();
        if (!c.onOwner() || c.offline) return;

        auto const session = game::client::sessionState(c);
        if (session.waitingForDimensionAck || session.loadingScreenVisible || !playback::core::replay::isNonSpectatorInteractiveSession(session, mode)
            || session.levelId != c.launch.levelId
            || !core::replay::isReplayWorldId(session.levelId)) {
            return;
        }

        auto* const player = game::native::local();
        if (!player || &source.getLevel() != &player->getLevel()) return;

        int32_t const     dim = game::compat::dimensionIdValue(source.getDimensionId());
        std::string const nbt = block.mSerializationId->toBinaryNbt(true);
        if (nbt.empty()) return;

        std::string canonical = core::replay::decodeCanonicalBlockFromNbt(nbt);
        if (canonical.empty()) return;

        core::replay::notifyLocalBlockOverride({dim, pos.x, pos.y, pos.z, layer, std::move(canonical), std::nullopt});
    } catch (...) {
    }
}

LL_TYPE_INSTANCE_HOOK(
    BlockSourceSetBlockCaptureHook,
    ll::memory::HookPriority::Normal,
    BlockSource,
    &BlockSource::$setBlock,
    bool,
    BlockPos const&              pos,
    Block const&                 block,
    int                          updateFlags,
    ActorBlockSyncMessage const* syncMsg,
    BlockChangeContext const&    changeSourceContext
) {
    bool const ok = origin(pos, block, updateFlags, syncMsg, changeSourceContext);
    if (!ok) return false;
    if (core::replay::isInternalBlockWrite() || isStructureChange(changeSourceContext)) return true;
    captureBlockChange(static_cast<BlockSource&>(*this), pos, block, 0u);
    return true;
}

LL_TYPE_INSTANCE_HOOK(
    BlockSourceSetExtraBlockCaptureHook,
    ll::memory::HookPriority::Normal,
    BlockSource,
    &BlockSource::$setExtraBlock,
    bool,
    BlockPos const& pos,
    Block const&    block,
    int             updateFlags
) {
    bool const ok = origin(pos, block, updateFlags);
    if (!ok) return false;
    if (core::replay::isInternalBlockWrite()) return true;
    captureBlockChange(static_cast<BlockSource&>(*this), pos, block, 1u);
    return true;
}

} // namespace

bool hookBlockOverrideCapture(bool install) noexcept try {
    struct HookState {
        bool setBlock{};
        bool setExtraBlock{};
    };
    static std::mutex stateMutex;
    static HookState  state;
    std::scoped_lock  lock(stateMutex);

    auto allInstalled  = [&] { return state.setBlock && state.setExtraBlock; };
    auto noneInstalled = [&] { return !state.setBlock && !state.setExtraBlock; };
    auto installAll    = [&] {
        if (!state.setBlock) state.setBlock = BlockSourceSetBlockCaptureHook::hook() == 0;
        if (!state.setBlock) return false;
        if (!state.setExtraBlock) state.setExtraBlock = BlockSourceSetExtraBlockCaptureHook::hook() == 0;
        return state.setExtraBlock;
    };
    auto removeAll = [&] {
        if (state.setExtraBlock && BlockSourceSetExtraBlockCaptureHook::unhook()) state.setExtraBlock = false;
        if (state.setBlock && BlockSourceSetBlockCaptureHook::unhook()) state.setBlock = false;
        return noneInstalled();
    };

    if (install) {
        if (allInstalled()) {
            gInstalled.store(true, std::memory_order_release);
            return true;
        }
        if (installAll()) {
            gInstalled.store(true, std::memory_order_release);
            return true;
        }
        (void)removeAll();
        gInstalled.store(false, std::memory_order_release);
        return false;
    }

    if (noneInstalled()) {
        gInstalled.store(false, std::memory_order_release);
        return true;
    }
    if (removeAll()) {
        gInstalled.store(false, std::memory_order_release);
        return true;
    }
    gInstalled.store(true, std::memory_order_release);
    return false;
} catch (...) {
    gInstalled.store(false, std::memory_order_release);
    return false;
}

bool isBlockOverrideCaptureInstalled() noexcept { return gInstalled.load(std::memory_order_acquire); }

} // namespace playback::platform::windows::hooks
