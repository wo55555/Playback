#include "ReplayWorldEnvHooks.h"

#include "ReplayWorldEnvState.h"
#include "playback/game/HookGroup.h"
#include "playback/game/variants/rain/RainUpdateVariant.h"
#include "playback/game/variants/render_chunk/RenderChunkEvictionVariant.h"
#include "playback/game/variants/weather/WeatherVariant.h"

#include "ll/api/memory/Hook.h"
#include "mc/client/gui/screens/ScreenContext.h"
#include "mc/client/renderer/game/LevelRendererPlayer.h"
#include "mc/common/SubClientId.h"
#include "mc/deps/minecraft_renderer/objects/SkyRenderObject.h"
#include "mc/deps/minecraft_renderer/objects/ViewRenderObject.h"
#include "mc/deps/minecraft_renderer/objects/WeatherRenderObject.h"
#include "mc/world/level/BlockPos.h"
#include "mc/world/level/BlockSource.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/Weather.h"
#include "mc/world/level/WeatherHelpers.h"
#include "mc/world/level/biome/Biome.h"
#include "mc/world/level/chunk/LevelChunk.h"
#include "mc/world/level/dimension/Dimension.h"

#include <algorithm>
#include <utility>
#include <vector>

namespace playback::visuals {

namespace {

// Overrides dimension time of day during replay with either user override or recorded tick state.
LL_TYPE_INSTANCE_HOOK(
    DimensionGetTimeOfDayHook,
    ll::memory::HookPriority::Normal,
    Dimension,
    &Dimension::$getTimeOfDay,
    float,
    int   time,
    float a
) {
    int   whole = time;
    float frac  = a;
    if (resolveReplayTimeOfDay(whole, frac)) {
        return origin(whole, frac);
    }
    return origin(time, a);
}

LL_STATIC_HOOK(
    WeatherGetTopSnowBlockPosHook,
    ll::memory::HookPriority::Normal,
    &WeatherHelpers::getTopSnowBlockPos,
    ::BlockPos const,
    ::BlockSource&    region,
    ::BlockPos const& pos
) {
    if (isReplayWorldEnvActive() && activeWeatherMode() == ReplayWeatherMode::Snow) {
        if (auto* chunk = region.getChunkAt(pos)) {
            return game::variants::resolveTopRainBlockPos(region, *chunk, pos);
        }
    }
    return origin(region, pos);
}

LL_TYPE_INSTANCE_HOOK(
    BlockSourceGetBiomeHook,
    ll::memory::HookPriority::Normal,
    BlockSource,
    &BlockSource::getBiome,
    ::Biome const&,
    ::BlockPos const& pos
) {
    if (!isInTickRain()) [[likely]]
        return origin(pos);
    auto const& biome = origin(pos);
    if (!biome.mRain) {
        if (auto const* fallback = rainFallbackBiome()) {
            return *fallback;
        }
    }
    return biome;
}

LL_TYPE_INSTANCE_HOOK(
    BiomeGetTemperatureHook,
    ll::memory::HookPriority::Normal,
    Biome,
    &Biome::getTemperature,
    float,
    ::BlockSource const& region,
    ::BlockPos const&    pos
) {
    if (!isInTickRain()) [[likely]]
        return origin(region, pos);
    auto const mode = activeWeatherMode();
    if (mode == ReplayWeatherMode::Snow) return 0.0f;
    if (mode == ReplayWeatherMode::Rain || mode == ReplayWeatherMode::Thunder) return 0.8f;
    return origin(region, pos);
}

// Drives precipitation updates across dry/warm biomes and enforces immediate sky/fog levels.
LL_TYPE_INSTANCE_HOOK(
    LevelRendererPlayerTickRainHook,
    ll::memory::HookPriority::Normal,
    LevelRendererPlayer,
    &LevelRendererPlayer::$tickRain,
    void
) {
    if (!isReplayWorldEnvActive()) {
        origin();
        return;
    }
    auto const mode = activeWeatherMode();
    if (mode == ReplayWeatherMode::Recorded) {
        origin();
        return;
    }

    auto syncWeatherFog = [this, mode]() noexcept {
        if (auto* dim = this->mDimension; dim && dim->mHasWeather && dim->mWeather.get() != nullptr) {
            dim->mWeather.get()->mFogLevel = targetFogLevelForMode(mode);
        }
    };

    if (mode == ReplayWeatherMode::Clear || mode == ReplayWeatherMode::Overcast) {
        syncWeatherFog();
        return;
    }

    Biome const* fallback = nullptr;
    if (auto* dim = this->mDimension; dim && dim->mHasWeather) {
        fallback = game::variants::findRainCapableBiome(this->mLevel);
    }
    {
        RainBiomeScope scope{fallback};
        origin();
    }
    syncWeatherFog();
}

// Adjusts extracted view weather densities, occlusion texture, and sky fog level for the active override mode.
LL_TYPE_INSTANCE_HOOK(
    LevelRendererPlayerCreateViewHook,
    ll::memory::HookPriority::Normal,
    LevelRendererPlayer,
    &LevelRendererPlayer::createViewRenderObject,
    ::ViewRenderObject,
    ::ScreenContext& screenContext,
    ::SubClientId    clientSubId
) {
    bool const        active = isReplayWorldEnvActive();
    ReplayWeatherMode mode   = ReplayWeatherMode::Recorded;
    if (active) {
        mode = activeWeatherMode();
        if (mode != ReplayWeatherMode::Recorded) {
            if (auto* dim = this->mDimension; dim && dim->mHasWeather && dim->mWeather.get() != nullptr) {
                dim->mWeather.get()->mFogLevel = targetFogLevelForMode(mode);
            }
        }
    }
    auto view = origin(screenContext, clientSubId);
    if (active && mode != ReplayWeatherMode::Recorded) {
        view.mSkyState->mFogLevel = targetFogLevelForMode(mode);
        switch (mode) {
        case ReplayWeatherMode::Clear:
        case ReplayWeatherMode::Overcast:
            view.mWeatherState->mDensityRain   = 0.0f;
            view.mWeatherState->mDensitySnow   = 0.0f;
            view.mWeatherState->mParticleCount = 0;
            break;
        case ReplayWeatherMode::Snow: {
            float const density = std::max(
                1.0f,
                std::max(
                    static_cast<float>(view.mWeatherState->mDensitySnow),
                    static_cast<float>(view.mWeatherState->mDensityRain)
                )
            );
            view.mWeatherState->mDensitySnow = density;
            view.mWeatherState->mDensityRain = 0.0f;
            [](auto& snowTex, auto const& rainTex) {
                if constexpr (requires { rainTex.mResourcePointerBlock; }) {
                    if (rainTex.mResourcePointerBlock) {
                        snowTex.mResourcePointerBlock = rainTex.mResourcePointerBlock;
                    }
                }
            }(*view.mWeatherState->mWeatherSnowOcclusionTexture, *view.mWeatherState->mWeatherOcclusionTexture);
            break;
        }
        case ReplayWeatherMode::Rain:
        case ReplayWeatherMode::Thunder: {
            float const density = std::max(
                1.0f,
                std::max(
                    static_cast<float>(view.mWeatherState->mDensityRain),
                    static_cast<float>(view.mWeatherState->mDensitySnow)
                )
            );
            view.mWeatherState->mDensityRain = density;
            view.mWeatherState->mDensitySnow = 0.0f;
            break;
        }
        case ReplayWeatherMode::Recorded:
            break;
        }
    }
    return view;
}

} // namespace

bool hookReplayWorldEnv(bool enable) {
    static game::HookGroup hooks = [] {
        std::vector<game::HookSlot> slots;
        slots.push_back(game::makeHookSlot<DimensionGetTimeOfDayHook>("Dimension::$getTimeOfDay"));
        game::variants::appendWeatherHookSlots(slots);
        slots.push_back(game::makeHookSlot<WeatherGetTopSnowBlockPosHook>("WeatherHelpers::getTopSnowBlockPos"));
        slots.push_back(game::makeHookSlot<BlockSourceGetBiomeHook>("BlockSource::getBiome"));
        slots.push_back(game::makeHookSlot<BiomeGetTemperatureHook>("Biome::getTemperature"));
        slots.push_back(game::makeHookSlot<LevelRendererPlayerTickRainHook>("LevelRendererPlayer::$tickRain"));
        game::variants::appendRainUpdateHookSlots(slots);
        slots.push_back(
            game::makeHookSlot<LevelRendererPlayerCreateViewHook>("LevelRendererPlayer::createViewRenderObject")
        );
        game::variants::appendRenderChunkEvictionHookSlots(slots);
        return game::HookGroup{std::move(slots)};
    }();

    if (enable) {
        if (hooks.allInstalled()) return true;
        return hooks.install("Replay world env");
    }

    hooks.uninstall();
    setReplayWorldEnvActive(false);
    return true;
}

} // namespace playback::visuals
