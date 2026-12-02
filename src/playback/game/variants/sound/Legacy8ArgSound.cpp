#include "playback/game/variants/sound/SoundHookVariant.h"

#include "ll/api/memory/Hook.h"
#include "mc/world/actor/ActorSoundIdentifier.h"
#include "mc/world/level/LevelSoundManager.h"

#include <atomic>
#include <optional>

namespace playback::game::variants {

namespace {

std::atomic<PredictedSoundCallback> gPredictedSoundCallback{nullptr};

// The client plays the local player's predicted sounds (hits, landing, strong attacks) itself, and the server sends
// them to every other player only, so they never arrive as packets.
LL_TYPE_INSTANCE_HOOK(
    PlaybackPredictedSoundHook,
    ll::memory::HookPriority::Normal,
    LevelSoundManager,
    &LevelSoundManager::playPredictiveSynchronizedSound,
    void,
    IDimension&                          dimension,
    SharedTypes::Legacy::LevelSoundEvent type,
    Vec3 const&                          pos,
    Player*                              targetPlayer,
    int                                  data,
    ActorSoundIdentifier const&          actor,
    bool                                 isGlobal,
    std::optional<Vec3> const&           fireAtPosition
) {
    origin(dimension, type, pos, targetPlayer, data, actor, isGlobal, fireAtPosition);
    if (!mIsClientSide) return;
    if (auto const cb = gPredictedSoundCallback.load(std::memory_order_acquire)) {
        cb(SoundEventValue{type}, pos, data, actor, isGlobal, fireAtPosition);
    }
}

} // namespace

void setClientPredictedSoundCallback(PredictedSoundCallback callback) noexcept {
    gPredictedSoundCallback.store(callback, std::memory_order_release);
}

bool hookClientWorldSound(bool enable) {
    return enable ? PlaybackPredictedSoundHook::hook() == 0 : PlaybackPredictedSoundHook::unhook();
}

} // namespace playback::game::variants
