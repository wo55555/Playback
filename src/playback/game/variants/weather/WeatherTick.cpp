#include "playback/game/variants/weather/WeatherVariant.h"

#include "playback/visuals/ReplayWorldEnvState.h"

#include "ll/api/memory/Hook.h"
#include "mc/world/level/BlockPos.h"
#include "mc/world/level/BlockSource.h"
#include "mc/world/level/ChunkBlockPos.h"
#include "mc/world/level/Weather.h"
#include "mc/world/level/chunk/LevelChunk.h"

namespace playback::game::variants {

namespace {

// Keeps overridden Weather rain, lightning, and fog levels pinned across vanilla Weather::tick updates.
LL_TYPE_INSTANCE_HOOK(WeatherTickHook, ll::memory::HookPriority::Normal, Weather, &Weather::tick, void) {
    origin();
    if (!visuals::isReplayWorldEnvActive()) return;
    auto const mode = visuals::activeWeatherMode();
    if (mode == visuals::ReplayWeatherMode::Recorded) return;
    visuals::pinWeatherLevels(*this, mode);
}

} // namespace

void appendWeatherHookSlots(std::vector<HookSlot>& slots) {
    slots.push_back(makeHookSlot<WeatherTickHook>("Weather::tick"));
}

::BlockPos resolveTopRainBlockPos(::BlockSource& region, ::LevelChunk& chunk, ::BlockPos const& pos) {
    return chunk.getTopRainBlockPos(ChunkBlockPos{pos, region.getMinHeight()});
}

} // namespace playback::game::variants
