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
    float const targetRain        = (mode == ReplayWeatherMode::Clear) ? 0.0f : 1.0f;
    float const targetLightning   = (mode == ReplayWeatherMode::Thunder) ? 1.0f : 0.0f;
    weather.mRainLevel            = targetRain;
    weather.mOldRainLevel         = targetRain;
    weather.mTargetRainLevel      = targetRain;
    weather.mLightningLevel       = targetLightning;
    weather.mOldLightningLevel    = targetLightning;
    weather.mTargetLightningLevel = targetLightning;
    weather.mFogLevel             = targetFogLevelForMode(mode);
}

} // namespace playback::visuals
