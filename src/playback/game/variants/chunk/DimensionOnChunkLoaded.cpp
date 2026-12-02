#include "playback/game/variants/chunk/ChunkHookVariant.h"

#include "ll/api/memory/Hook.h"
#include "mc/world/level/chunk/ChunkSource.h"
#include "mc/world/level/chunk/LevelChunk.h"
#include "mc/world/level/dimension/Dimension.h"

#include <atomic>

namespace playback::game::variants {

namespace {

std::atomic<ChunkCompletedCallback> gChunkCompletedCallback{nullptr};

// 26.40+ inlines network completion; observe the dimension's loaded-column lifecycle instead.
LL_TYPE_INSTANCE_HOOK(
    PlaybackChunkHandleCompletedHook,
    ll::memory::HookPriority::Normal,
    Dimension,
    &Dimension::$onChunkLoaded,
    void,
    ChunkSource& source,
    LevelChunk&  levelChunk
) {
    origin(source, levelChunk);
    if (auto const cb = gChunkCompletedCallback.load(std::memory_order_acquire)) {
        // `this` points at the LevelListener base here, so the chunk's own back-reference is the usable Dimension.
        cb(*levelChunk.mPosition, levelChunk.mDimension);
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
