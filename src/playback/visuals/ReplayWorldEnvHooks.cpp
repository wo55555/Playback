#include "ReplayWorldEnvHooks.h"

#include "ReplayWorldEnvState.h"
#include "playback/game/compat/RenderChunkCompat.h"
#include "playback/generated/SdkExports.h"
#include "playback/ports/PlatformHost.h"

#include "ll/api/memory/Hook.h"
#include "mc/client/gui/screens/ScreenContext.h"
#include "mc/client/renderer/game/LevelRendererCamera.h"
#include "mc/client/renderer/game/LevelRendererPlayer.h"
#include "mc/common/SubClientId.h"
#include "mc/deps/core/math/Vec3.h"
#include "mc/deps/minecraft_renderer/objects/SkyRenderObject.h"
#include "mc/deps/minecraft_renderer/objects/ViewRenderObject.h"
#include "mc/deps/minecraft_renderer/objects/WeatherRenderObject.h"
#include "mc/world/level/BlockPos.h"
#include "mc/world/level/BlockSource.h"
#include "mc/world/level/ChunkBlockPos.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/Weather.h"
#include "mc/world/level/WeatherHelpers.h"
#include "mc/world/level/biome/Biome.h"
#include "mc/world/level/biome/registry/BiomeRegistry.h"
#include "mc/world/level/chunk/LevelChunk.h"
#include "mc/world/level/dimension/Dimension.h"

#include <algorithm>
#include <string>
#include <vector>

namespace playback::visuals {

namespace {

[[nodiscard]] Biome const* findRainCapableBiome(Level const& level) noexcept {
    auto const& registry = level.getBiomeRegistry();
    if (auto const* plains = registry.lookupByName("plains"); plains && plains->mRain) {
        return plains;
    }
    if (auto const* forest = registry.lookupByName("forest"); forest && forest->mRain) {
        return forest;
    }
    for (auto const* biome : registry.getBiomesInDimension(DimensionType{0})) {
        if (biome && biome->mRain) return biome;
    }
    return nullptr;
}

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

#if PLAYBACK_STRATEGY_WEATHER_HOOK == PLAYBACK_WEATHER_HOOK_GETTERS
LL_TYPE_INSTANCE_HOOK(
    WeatherRainLevelHook,
    ll::memory::HookPriority::Normal,
    Weather,
    &Weather::getRainLevel,
    float,
    float a
) {
    if (isReplayWorldEnvActive()) {
        auto const mode = activeWeatherMode();
        if (mode != ReplayWeatherMode::Recorded) return mode == ReplayWeatherMode::Clear ? 0.0f : 1.0f;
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
    if (isReplayWorldEnvActive()) {
        auto const mode = activeWeatherMode();
        if (mode != ReplayWeatherMode::Recorded) return mode == ReplayWeatherMode::Thunder ? 1.0f : 0.0f;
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
    if (isReplayWorldEnvActive()) {
        auto const mode = activeWeatherMode();
        if (mode != ReplayWeatherMode::Recorded) return mode != ReplayWeatherMode::Clear;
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
    if (isReplayWorldEnvActive()) {
        auto const mode = activeWeatherMode();
        if (mode != ReplayWeatherMode::Recorded) return mode == ReplayWeatherMode::Thunder;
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
    if (isReplayWorldEnvActive()) {
        auto const mode = activeWeatherMode();
        if (mode == ReplayWeatherMode::Snow) return true;
        if (mode == ReplayWeatherMode::Rain || mode == ReplayWeatherMode::Thunder) return false;
    }
    return origin(region, pos);
}
#elif PLAYBACK_STRATEGY_WEATHER_HOOK == PLAYBACK_WEATHER_HOOK_WEATHER_TICK
// Keeps overridden Weather rain, lightning, and fog levels pinned across vanilla Weather::tick updates.
LL_TYPE_INSTANCE_HOOK(WeatherTickHook, ll::memory::HookPriority::Normal, Weather, &Weather::tick, void) {
    origin();
    if (!isReplayWorldEnvActive()) return;
    auto const mode = activeWeatherMode();
    if (mode == ReplayWeatherMode::Recorded) return;
    pinWeatherLevels(*this, mode);
}
#elif PLAYBACK_STRATEGY_WEATHER_HOOK == PLAYBACK_WEATHER_HOOK_DIMENSION_TICK
// Keeps overridden Weather rain, lightning, and fog levels pinned across vanilla Dimension::$tick updates.
LL_TYPE_INSTANCE_HOOK(DimensionTickHook, ll::memory::HookPriority::Normal, Dimension, &Dimension::$tick, void) {
    origin();
    if (!isReplayWorldEnvActive()) return;
    auto const mode = activeWeatherMode();
    if (mode == ReplayWeatherMode::Recorded) return;
    if (!this->mHasWeather || this->mWeather.get() == nullptr) return;
    pinWeatherLevels(*this->mWeather.get(), mode);
}
#else
#error "Unsupported PLAYBACK_STRATEGY_WEATHER_HOOK"
#endif

#if (PLAYBACK_STRATEGY_WEATHER_HOOK == PLAYBACK_WEATHER_HOOK_GETTERS) \
    || (PLAYBACK_STRATEGY_WEATHER_HOOK == PLAYBACK_WEATHER_HOOK_WEATHER_TICK && PLAYBACK_SDK_HAS_MC_WEATHER_SHOULD_SNOW)
LL_STATIC_HOOK(
    WeatherShouldSnowHook,
    ll::memory::HookPriority::Normal,
    &WeatherHelpers::shouldSnow,
    bool,
    ::BlockSource&    region,
    ::BlockPos const& pos
) {
    if (isReplayWorldEnvActive()) {
        auto const mode = activeWeatherMode();
        if (mode == ReplayWeatherMode::Snow) return true;
        if (mode == ReplayWeatherMode::Rain || mode == ReplayWeatherMode::Thunder) return false;
    }
    return origin(region, pos);
}
#endif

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
#if PLAYBACK_STRATEGY_WEATHER_HOOK == PLAYBACK_WEATHER_HOOK_GETTERS
            return WeatherHelpers::getTopRainBlockPos(chunk, pos);
#else
            return chunk->getTopRainBlockPos(ChunkBlockPos{pos, region.getMinHeight()});
#endif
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
        fallback = findRainCapableBiome(this->mLevel);
    }
    {
        RainBiomeScope scope{fallback};
        origin();
    }
    syncWeatherFog();
}

template <typename OriginFn>
::LevelRendererCamera::RainState runRainUpdateWithOverride(
    LevelRendererCamera& camera,
    OriginFn&&           callOrigin
) {
    bool const        active = isReplayWorldEnvActive();
    ReplayWeatherMode mode   = active ? activeWeatherMode() : ReplayWeatherMode::Recorded;
    auto              state  = [&]() -> ::LevelRendererCamera::RainState {
        if (active && mode != ReplayWeatherMode::Recorded && !isInTickRain()) {
            Biome const* fallback = nullptr;
            if (auto* dim = camera.mDimension; dim && dim->mHasWeather) {
                fallback = findRainCapableBiome(camera.mLevel);
            }
            RainBiomeScope scope{fallback};
            return callOrigin();
        }
        return callOrigin();
    }();
    if (active && isRainSuppressedMode(mode)) {
        state.mRainCount      = 0;
        state.mRainPosSamples = 0;
        state.mRainSplashParticles->clear();
        state.mSmokeParticles->clear();
    }
    return state;
}

// Clears rain sample counts and splash particles for Clear, Overcast, and Snow overrides.
#if PLAYBACK_STRATEGY_RAIN_UPDATE_HOOK == PLAYBACK_RAIN_UPDATE_CALC_RAIN_STATE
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
#elif PLAYBACK_STRATEGY_RAIN_UPDATE_HOOK == PLAYBACK_RAIN_UPDATE_DO_RAIN_UPDATE
LL_TYPE_INSTANCE_HOOK(
    LevelRendererCameraDoRainUpdateHook,
    ll::memory::HookPriority::Normal,
    LevelRendererCamera,
    &LevelRendererCamera::doRainUpdate,
    ::LevelRendererCamera::RainState
) {
    return runRainUpdateWithOverride(*this, [&] { return origin(); });
}
#else
#error "Unsupported PLAYBACK_STRATEGY_RAIN_UPDATE_HOOK"
#endif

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

#if PLAYBACK_HAS_RENDER_CHUNK_EVICTION_HOOKS
PLAYBACK_DEFINE_RENDER_CHUNK_END_REBUILD_HOOK(RenderChunkGeometryEndRebuildHook, isReplayWorldEnvActive)
PLAYBACK_DEFINE_RENDER_CHUNK_PROMOTE_HOOK(RenderChunkInstancedPromoteHook, isReplayWorldEnvActive)
#endif

struct HookSlot {
    char const* name;
    bool (*hook)();
    bool (*unhook)();
    bool ok;
};

template <class H>
HookSlot makeSlot(char const* name) {
    return HookSlot{name, [] { return H::hook() == 0; }, [] { return H::unhook(); }, false};
}

} // namespace

bool hookReplayWorldEnv(bool enable) {
    static bool                  installed = false;
    static std::vector<HookSlot> slots;

    if (enable) {
        if (installed) return true;
        if (slots.empty()) {
            slots = {
                makeSlot<DimensionGetTimeOfDayHook>("Dimension::$getTimeOfDay"),
#if PLAYBACK_STRATEGY_WEATHER_HOOK == PLAYBACK_WEATHER_HOOK_GETTERS
                makeSlot<WeatherRainLevelHook>("Weather::getRainLevel"),
                makeSlot<WeatherLightningLevelHook>("Weather::getLightningLevel"),
                makeSlot<WeatherIsRainingHook>("Weather::isRaining"),
                makeSlot<WeatherIsLightningHook>("Weather::isLightning"),
                makeSlot<BiomeCanHaveSnowfallHook>("Biome::canHaveSnowfall"),
#elif PLAYBACK_STRATEGY_WEATHER_HOOK == PLAYBACK_WEATHER_HOOK_WEATHER_TICK
                makeSlot<WeatherTickHook>("Weather::tick"),
#elif PLAYBACK_STRATEGY_WEATHER_HOOK == PLAYBACK_WEATHER_HOOK_DIMENSION_TICK
                makeSlot<DimensionTickHook>("Dimension::$tick"),
#endif
#if (PLAYBACK_STRATEGY_WEATHER_HOOK == PLAYBACK_WEATHER_HOOK_GETTERS) \
    || (PLAYBACK_STRATEGY_WEATHER_HOOK == PLAYBACK_WEATHER_HOOK_WEATHER_TICK && PLAYBACK_SDK_HAS_MC_WEATHER_SHOULD_SNOW)
                makeSlot<WeatherShouldSnowHook>("WeatherHelpers::shouldSnow"),
#endif
                makeSlot<WeatherGetTopSnowBlockPosHook>("WeatherHelpers::getTopSnowBlockPos"),
                makeSlot<BlockSourceGetBiomeHook>("BlockSource::getBiome"),
                makeSlot<BiomeGetTemperatureHook>("Biome::getTemperature"),
                makeSlot<LevelRendererPlayerTickRainHook>("LevelRendererPlayer::$tickRain"),
#if PLAYBACK_STRATEGY_RAIN_UPDATE_HOOK == PLAYBACK_RAIN_UPDATE_CALC_RAIN_STATE
                makeSlot<LevelRendererCameraCalcRainStateHook>("LevelRendererCamera::calcRainState"),
#elif PLAYBACK_STRATEGY_RAIN_UPDATE_HOOK == PLAYBACK_RAIN_UPDATE_DO_RAIN_UPDATE
                makeSlot<LevelRendererCameraDoRainUpdateHook>("LevelRendererCamera::doRainUpdate"),
#endif
                makeSlot<LevelRendererPlayerCreateViewHook>("LevelRendererPlayer::createViewRenderObject"),
#if PLAYBACK_HAS_RENDER_CHUNK_EVICTION_HOOKS
                makeSlot<RenderChunkGeometryEndRebuildHook>("RenderChunkGeometry::endRebuild"),
                makeSlot<RenderChunkInstancedPromoteHook>("RenderChunkInstanced::promoteSortedGeometry"),
#endif
            };
        }
        bool complete = true;
        for (auto& slot : slots) {
            if (!slot.ok) {
                slot.ok = slot.hook();
            }
            complete &= slot.ok;
        }
        if (!complete) {
            std::string missing;
            for (auto const& slot : slots) {
                if (!slot.ok) missing += std::string(" ") + slot.name;
            }
            ports::logWarn("Replay world env hooks incomplete:{}; rolling back", missing);
            bool rolledBack = true;
            for (auto it = slots.rbegin(); it != slots.rend(); ++it) {
                if (it->ok) {
                    if (it->unhook()) it->ok = false;
                    else rolledBack = false;
                }
            }
            if (rolledBack) slots.clear();
            installed = false;
            return false;
        }
        installed = true;
        return true;
    }

    bool anyInstalled = installed;
    for (auto const& slot : slots) {
        anyInstalled |= slot.ok;
    }
    if (!anyInstalled) {
        slots.clear();
        installed = false;
        setReplayWorldEnvActive(false);
        return true;
    }
    bool allUnhooked = true;
    for (auto it = slots.rbegin(); it != slots.rend(); ++it) {
        if (it->ok) {
            if (it->unhook()) it->ok = false;
            else allUnhooked = false;
        }
    }
    if (allUnhooked) slots.clear();
    installed = false;
    setReplayWorldEnvActive(false);
    return allUnhooked;
}

} // namespace playback::visuals
