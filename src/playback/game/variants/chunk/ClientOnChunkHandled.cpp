#include "playback/game/variants/chunk/ChunkHookVariant.h"

#include "ll/api/memory/Hook.h"
#include "mc/client/network/ClientNetworkHandler.h"
#include "mc/network/NetworkIdentifier.h"
#include "mc/world/level/ChunkPos.h"
#include "mc/world/level/dimension/Dimension.h"

#include <atomic>

namespace playback::game::variants {

namespace {

std::atomic<ChunkCompletedCallback> gChunkCompletedCallback{nullptr};

LL_TYPE_INSTANCE_HOOK(
    PlaybackChunkHandleCompletedHook,
    ll::memory::HookPriority::Normal,
    ClientNetworkHandler,
    &ClientNetworkHandler::onChunkHandleCompleted,
    void,
    NetworkIdentifier const& source,
    ChunkPos const&          pos,
    Dimension const&         dimension
) {
    origin(source, pos, dimension);
    if (auto const cb = gChunkCompletedCallback.load(std::memory_order_acquire)) {
        cb(pos, dimension);
    }
}

} // namespace

void setClientChunkCompletedCallback(ChunkCompletedCallback callback) noexcept {
    gChunkCompletedCallback.store(callback, std::memory_order_release);
}

bool hookClientWorldChunk(bool enable) {
    return enable ? PlaybackChunkHandleCompletedHook::hook() == 0 : PlaybackChunkHandleCompletedHook::unhook();
}

} // namespace playback::game::variants
