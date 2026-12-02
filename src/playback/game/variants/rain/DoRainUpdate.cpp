#include "playback/game/variants/rain/RainUpdateVariant.h"

#include "ll/api/memory/Hook.h"

namespace playback::game::variants {

namespace {

// Clears rain sample counts and splash particles for Clear, Overcast, and Snow overrides.
LL_TYPE_INSTANCE_HOOK(
    LevelRendererCameraDoRainUpdateHook,
    ll::memory::HookPriority::Normal,
    LevelRendererCamera,
    &LevelRendererCamera::doRainUpdate,
    ::LevelRendererCamera::RainState
) {
    return runRainUpdateWithOverride(*this, [&] { return origin(); });
}

} // namespace

void appendRainUpdateHookSlots(std::vector<HookSlot>& slots) {
    slots.push_back(makeHookSlot<LevelRendererCameraDoRainUpdateHook>("LevelRendererCamera::doRainUpdate"));
}

} // namespace playback::game::variants
