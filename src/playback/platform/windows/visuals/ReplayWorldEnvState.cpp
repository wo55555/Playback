#include "playback/visuals/ReplayWorldEnvState.h"

#include "playback/platform/windows/game/compat/OptionsCompat.h"
#include "playback/platform/windows/game/Services.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/world/level/Weather.h"

namespace playback::visuals {

bool isPcSolidSkyRendererSupported() noexcept {
    if (!areReplaySolidSkyHooksReady()) return false;
    auto client = game::clientInstance();
    if (!client) return false;
    return game::compat::isSolidSkyRendererSupported(*client);
}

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
