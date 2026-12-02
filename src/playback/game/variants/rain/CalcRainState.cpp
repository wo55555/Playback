#include "playback/game/variants/rain/RainUpdateVariant.h"

#include "ll/api/memory/Hook.h"
#include "mc/deps/core/math/Vec3.h"

namespace playback::game::variants {

namespace {

// Clears rain sample counts and splash particles for Clear, Overcast, and Snow overrides.
LL_TYPE_INSTANCE_HOOK(
    LevelRendererCameraCalcRainStateHook,
    ll::memory::HookPriority::Normal,
    LevelRendererCamera,
    &LevelRendererCamera::calcRainState,
    ::LevelRendererCamera::RainState,
    ::Vec3 const& rainPos
) {
    return runRainUpdateWithOverride(*this, [&] { return origin(rainPos); });
}

} // namespace

void appendRainUpdateHookSlots(std::vector<HookSlot>& slots) {
    slots.push_back(makeHookSlot<LevelRendererCameraCalcRainStateHook>("LevelRendererCamera::calcRainState"));
}

} // namespace playback::game::variants
