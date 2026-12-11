#include "ReplayWorldEnvState.h"

#include "playback/game/Services.h"
#include "playback/game/compat/OptionsCompat.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/world/level/Weather.h"

namespace playback::visuals {

namespace {

bool pcIsReplaySolidSkyRendererSupported() noexcept {
    if (!areReplaySolidSkyHooksReady()) return false;
    auto client = game::clientInstance();
    if (!client) return true;
    return game::compat::isSolidSkyRendererSupported(*client);
}

struct SolidSkySupportProbeRegistrar {
    SolidSkySupportProbeRegistrar() noexcept { setReplaySolidSkySupportProbe(&pcIsReplaySolidSkyRendererSupported); }
};

SolidSkySupportProbeRegistrar const gSolidSkySupportProbeRegistrar{};

} // namespace

void pinWeatherLevels(Weather& weather, ReplayWeatherMode mode) noexcept {
    auto const  levels            = core::replay::resolveWeatherOverride(mode);
    float const targetRain        = levels ? levels->rain : 1.0f;
    float const targetLightning   = levels ? levels->lightning : 0.0f;
    float const targetFog         = levels ? levels->fog : targetFogLevelForMode(mode);
    weather.mRainLevel            = targetRain;
    weather.mOldRainLevel         = targetRain;
    weather.mTargetRainLevel      = targetRain;
    weather.mLightningLevel       = targetLightning;
    weather.mOldLightningLevel    = targetLightning;
    weather.mTargetLightningLevel = targetLightning;
    weather.mFogLevel             = targetFog;
}

} // namespace playback::visuals
