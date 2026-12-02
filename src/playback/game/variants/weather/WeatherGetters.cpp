#include "playback/game/variants/weather/WeatherVariant.h"

#include "playback/visuals/ReplayWorldEnvState.h"

#include "ll/api/memory/Hook.h"
#include "mc/world/level/BlockPos.h"
#include "mc/world/level/BlockSource.h"
#include "mc/world/level/Weather.h"
#include "mc/world/level/WeatherHelpers.h"
#include "mc/world/level/biome/Biome.h"
#include "mc/world/level/chunk/LevelChunk.h"

namespace playback::game::variants {

namespace {

LL_TYPE_INSTANCE_HOOK(
    WeatherRainLevelHook,
    ll::memory::HookPriority::Normal,
    Weather,
    &Weather::getRainLevel,
    float,
    float a
) {
    if (visuals::isReplayWorldEnvActive()) {
        auto const mode = visuals::activeWeatherMode();
        if (mode != visuals::ReplayWeatherMode::Recorded) {
            return mode == visuals::ReplayWeatherMode::Clear ? 0.0f : 1.0f;
        }
    }
    return origin(a);
}

LL_TYPE_INSTANCE_HOOK(
    WeatherLightningLevelHook,
    ll::memory::HookPriority::Normal,
    Weather,
    &Weather::getLightningLevel,
    float,
    float a
) {
    if (visuals::isReplayWorldEnvActive()) {
        auto const mode = visuals::activeWeatherMode();
        if (mode != visuals::ReplayWeatherMode::Recorded) {
            return mode == visuals::ReplayWeatherMode::Thunder ? 1.0f : 0.0f;
        }
    }
    return origin(a);
}

LL_TYPE_INSTANCE_HOOK(
    WeatherIsRainingHook,
    ll::memory::HookPriority::Normal,
    Weather,
    &Weather::isRaining,
    bool
) {
    if (visuals::isReplayWorldEnvActive()) {
        auto const mode = visuals::activeWeatherMode();
        if (mode != visuals::ReplayWeatherMode::Recorded) return mode != visuals::ReplayWeatherMode::Clear;
    }
    return origin();
}

LL_TYPE_INSTANCE_HOOK(
    WeatherIsLightningHook,
    ll::memory::HookPriority::Normal,
    Weather,
    &Weather::isLightning,
    bool
) {
    if (visuals::isReplayWorldEnvActive()) {
        auto const mode = visuals::activeWeatherMode();
        if (mode != visuals::ReplayWeatherMode::Recorded) return mode == visuals::ReplayWeatherMode::Thunder;
    }
    return origin();
}

LL_TYPE_INSTANCE_HOOK(
    BiomeCanHaveSnowfallHook,
    ll::memory::HookPriority::Normal,
    Biome,
    &Biome::canHaveSnowfall,
    bool,
    ::BlockSource const& region,
    ::BlockPos const&    pos
) {
    if (visuals::isReplayWorldEnvActive()) {
        auto const mode = visuals::activeWeatherMode();
        if (mode == visuals::ReplayWeatherMode::Snow) return true;
        if (mode == visuals::ReplayWeatherMode::Rain || mode == visuals::ReplayWeatherMode::Thunder) return false;
    }
    return origin(region, pos);
}

LL_STATIC_HOOK(
    WeatherShouldSnowHook,
    ll::memory::HookPriority::Normal,
    &WeatherHelpers::shouldSnow,
    bool,
    ::BlockSource&    region,
    ::BlockPos const& pos
) {
    if (visuals::isReplayWorldEnvActive()) {
        auto const mode = visuals::activeWeatherMode();
        if (mode == visuals::ReplayWeatherMode::Snow) return true;
        if (mode == visuals::ReplayWeatherMode::Rain || mode == visuals::ReplayWeatherMode::Thunder) return false;
    }
    return origin(region, pos);
}

} // namespace

void appendWeatherHookSlots(std::vector<HookSlot>& slots) {
    slots.push_back(makeHookSlot<WeatherRainLevelHook>("Weather::getRainLevel"));
    slots.push_back(makeHookSlot<WeatherLightningLevelHook>("Weather::getLightningLevel"));
    slots.push_back(makeHookSlot<WeatherIsRainingHook>("Weather::isRaining"));
    slots.push_back(makeHookSlot<WeatherIsLightningHook>("Weather::isLightning"));
    slots.push_back(makeHookSlot<BiomeCanHaveSnowfallHook>("Biome::canHaveSnowfall"));
    slots.push_back(makeHookSlot<WeatherShouldSnowHook>("WeatherHelpers::shouldSnow"));
}

::BlockPos resolveTopRainBlockPos(::BlockSource& /*region*/, ::LevelChunk& chunk, ::BlockPos const& pos) {
    return WeatherHelpers::getTopRainBlockPos(&chunk, pos);
}

} // namespace playback::game::variants
