#include "ReplayWorldEnvHooks.h"

#include "RenderChunkEvictionHooks.h"
#include "ReplayWorldEnvState.h"
#include "playback/game/AdaptiveHook.h"
#include "playback/game/HookGroup.h"
#include "playback/profiles/ActiveProfile.h"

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
#include <concepts>
#include <utility>
#include <vector>

namespace playback::visuals {

namespace {

namespace weather_helpers_fallback {

template <typename... Args>
void shouldSnow(Args&&...) = delete;

template <typename... Args>
void getTopRainBlockPos(Args&&...) = delete;

} // namespace weather_helpers_fallback

namespace weather_helpers_lookup {

using namespace ::WeatherHelpers;
using namespace weather_helpers_fallback;

} // namespace weather_helpers_lookup

namespace weather_helpers_probe {

template <typename RegionT, typename PosT>
constexpr auto resolveShouldSnowFn() {
    return static_cast<bool (*)(RegionT&, PosT const&)>(&weather_helpers_lookup::shouldSnow);
}

template <typename ChunkT, typename PosT>
inline constexpr bool kHasGetTopRainBlockPos = requires(ChunkT* chunk, PosT const& pos) {
    { weather_helpers_lookup::getTopRainBlockPos(chunk, pos) } -> std::convertible_to<::BlockPos>;
};

template <typename ChunkT, typename PosT>
[[nodiscard]] ::BlockPos callGetTopRainBlockPos(ChunkT* chunk, PosT const& pos) {
    return weather_helpers_lookup::getTopRainBlockPos(chunk, pos);
}

} // namespace weather_helpers_probe

[[nodiscard]] ::Biome const* findRainCapableBiome(::Level const& level) noexcept {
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

template <typename ChunkT = ::LevelChunk>
[[nodiscard]] ::BlockPos resolveTopRainBlockPos(::BlockSource& region, ChunkT& chunk, ::BlockPos const& pos) {
    if constexpr (weather_helpers_probe::kHasGetTopRainBlockPos<ChunkT, ::BlockPos>) {
        return weather_helpers_probe::callGetTopRainBlockPos(&chunk, pos);
    } else {
        return chunk.getTopRainBlockPos(::ChunkBlockPos{pos, region.getMinHeight()});
    }
}

template <typename OriginFn>
[[nodiscard]] ::LevelRendererCamera::RainState
runRainUpdateWithOverride(::LevelRendererCamera const& camera, OriginFn&& callOrigin) {
    bool const        active = isReplayWorldEnvActive();
    ReplayWeatherMode mode   = active ? activeWeatherMode() : ReplayWeatherMode::Recorded;
    auto              state  = [&]() -> ::LevelRendererCamera::RainState {
        if (active && mode != ReplayWeatherMode::Recorded && !isInTickRain()) {
            ::Biome const* fallback = nullptr;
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

template <typename T>
inline constexpr bool kHasWeatherGetters = requires(T const& w) { w.getRainLevel(0.0f); };

template <typename T>
inline constexpr bool kHasWeatherTick = requires(T& w) { w.tick(); };

template <typename T>
inline constexpr bool kHasCalcRainState = requires(T const& c, ::Vec3 const& pos) { c.calcRainState(pos); };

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

// Keeps overridden Weather rain, lightning, and fog levels pinned across vanilla Weather::tick updates (26.40+).
template <typename T = ::Weather>
struct WeatherTickHook : game::MemberHookBase<WeatherTickHook<T>, T, ll::memory::HookPriority::Normal, void()> {
    static auto identifier() { return &T::tick; }

    void detour() {
        this->origin();
        if (!isReplayWorldEnvActive()) return;
        auto const mode = activeWeatherMode();
        if (mode == ReplayWeatherMode::Recorded) return;
        pinWeatherLevels(*this, mode);
    }
};

// Keeps overridden Weather rain, lightning, and fog levels pinned across Dimension::$tick updates (26.10).
template <typename T = ::Dimension>
struct DimensionTickHook : game::MemberHookBase<DimensionTickHook<T>, T, ll::memory::HookPriority::Normal, void()> {
    static auto identifier() { return &T::$tick; }

    void detour() {
        this->origin();
        if (!isReplayWorldEnvActive()) return;
        auto const mode = activeWeatherMode();
        if (mode == ReplayWeatherMode::Recorded) return;
        if (!this->mHasWeather || this->mWeather.get() == nullptr) return;
        pinWeatherLevels(*this->mWeather.get(), mode);
    }
};

// Weather getter hooks for 26.20 where Weather exposes exported getters and Biome::canHaveSnowfall.
template <typename T = ::Weather>
struct WeatherRainLevelHook
: game::MemberHookBase<WeatherRainLevelHook<T>, T, ll::memory::HookPriority::Normal, float(float) const> {
    static auto identifier() { return &T::getRainLevel; }

    float detour(float a) const {
        if (isReplayWorldEnvActive()) {
            auto const mode = activeWeatherMode();
            if (mode != ReplayWeatherMode::Recorded) {
                return mode == ReplayWeatherMode::Clear ? 0.0f : 1.0f;
            }
        }
        return this->origin(a);
    }
};

template <typename T = ::Weather>
struct WeatherLightningLevelHook
: game::MemberHookBase<WeatherLightningLevelHook<T>, T, ll::memory::HookPriority::Normal, float(float) const> {
    static auto identifier() { return &T::getLightningLevel; }

    float detour(float a) const {
        if (isReplayWorldEnvActive()) {
            auto const mode = activeWeatherMode();
            if (mode != ReplayWeatherMode::Recorded) {
                return mode == ReplayWeatherMode::Thunder ? 1.0f : 0.0f;
            }
        }
        return this->origin(a);
    }
};

template <typename T = ::Weather>
struct WeatherIsRainingHook
: game::MemberHookBase<WeatherIsRainingHook<T>, T, ll::memory::HookPriority::Normal, bool() const> {
    static auto identifier() { return &T::isRaining; }

    bool detour() const {
        if (isReplayWorldEnvActive()) {
            auto const mode = activeWeatherMode();
            if (mode != ReplayWeatherMode::Recorded) return mode != ReplayWeatherMode::Clear;
        }
        return this->origin();
    }
};

template <typename T = ::Weather>
struct WeatherIsLightningHook
: game::MemberHookBase<WeatherIsLightningHook<T>, T, ll::memory::HookPriority::Normal, bool() const> {
    static auto identifier() { return &T::isLightning; }

    bool detour() const {
        if (isReplayWorldEnvActive()) {
            auto const mode = activeWeatherMode();
            if (mode != ReplayWeatherMode::Recorded) return mode == ReplayWeatherMode::Thunder;
        }
        return this->origin();
    }
};

template <typename T = ::Biome>
struct BiomeCanHaveSnowfallHook : game::MemberHookBase<
                                      BiomeCanHaveSnowfallHook<T>,
                                      T,
                                      ll::memory::HookPriority::Normal,
                                      bool(::BlockSource const&, ::BlockPos const&) const> {
    static auto identifier() { return &T::canHaveSnowfall; }

    bool detour(::BlockSource const& region, ::BlockPos const& pos) const {
        if (isReplayWorldEnvActive()) {
            auto const mode = activeWeatherMode();
            if (mode == ReplayWeatherMode::Snow) return true;
            if (mode == ReplayWeatherMode::Rain || mode == ReplayWeatherMode::Thunder) return false;
        }
        return this->origin(region, pos);
    }
};

template <typename RegionT = ::BlockSource, typename PosT = ::BlockPos>
struct WeatherShouldSnowHook : game::StaticHookBase<
                                   WeatherShouldSnowHook<RegionT, PosT>,
                                   ll::memory::HookPriority::Normal,
                                   bool(RegionT&, PosT const&)> {
    static auto identifier() { return weather_helpers_probe::resolveShouldSnowFn<RegionT, PosT>(); }

    static bool detour(RegionT& region, PosT const& pos) {
        if (isReplayWorldEnvActive()) {
            auto const mode = activeWeatherMode();
            if (mode == ReplayWeatherMode::Snow) return true;
            if (mode == ReplayWeatherMode::Rain || mode == ReplayWeatherMode::Thunder) return false;
        }
        return WeatherShouldSnowHook::origin(region, pos);
    }
};

// Clears rain sample counts and splash particles for Clear, Overcast, and Snow overrides.
template <typename T = ::LevelRendererCamera>
struct LevelRendererCameraDoRainUpdateHook : game::MemberHookBase<
                                                 LevelRendererCameraDoRainUpdateHook<T>,
                                                 T,
                                                 ll::memory::HookPriority::Normal,
                                                 ::LevelRendererCamera::RainState()> {
    static auto identifier() { return &T::doRainUpdate; }

    ::LevelRendererCamera::RainState detour() {
        return runRainUpdateWithOverride(*this, [&] { return this->origin(); });
    }
};

template <typename T = ::LevelRendererCamera>
struct LevelRendererCameraCalcRainStateHook : game::MemberHookBase<
                                                  LevelRendererCameraCalcRainStateHook<T>,
                                                  T,
                                                  ll::memory::HookPriority::Normal,
                                                  ::LevelRendererCamera::RainState(::Vec3 const&) const> {
    static auto identifier() { return &T::calcRainState; }

    ::LevelRendererCamera::RainState detour(::Vec3 const& rainPos) const {
        return runRainUpdateWithOverride(*this, [&] { return this->origin(rainPos); });
    }
};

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
            return resolveTopRainBlockPos(region, *chunk, pos);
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

void applyReplayViewWeather(::ViewRenderObject& view, ReplayWeatherMode mode) {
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

// Adjusts extracted view weather densities, occlusion texture, and sky fog level for the active override mode.
// On Win64, forward the hidden return-slot pointer directly to avoid invoking ViewRenderObject(ViewRenderObject&&),
// which is MCNAPI (unexported) in 26.60+.
#if defined(_WIN32)
LL_TYPE_INSTANCE_HOOK(
    LevelRendererPlayerCreateViewHook,
    ll::memory::HookPriority::Normal,
    LevelRendererPlayer,
    ll::memory::unchecked(&LevelRendererPlayer::createViewRenderObject),
    ::ViewRenderObject*,
    ::ViewRenderObject* renderObject,
    ::ScreenContext&    screenContext,
    ::SubClientId       clientSubId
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
    auto* view = origin(renderObject, screenContext, clientSubId);
    if (view != nullptr && active && mode != ReplayWeatherMode::Recorded) {
        applyReplayViewWeather(*view, mode);
    }
    return view;
}
#else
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
        applyReplayViewWeather(view, mode);
    }
    return view;
}
#endif

} // namespace

bool hookReplayWorldEnv(bool enable) {
    static game::HookGroup hooks = [] {
        std::vector<game::HookSlot> slots;
        slots.push_back(game::makeHookSlot<DimensionGetTimeOfDayHook>("Dimension::$getTimeOfDay"));
        if constexpr (kHasWeatherGetters<::Weather>) {
            slots.push_back(game::makeHookSlot<WeatherRainLevelHook<>>("Weather::getRainLevel"));
            slots.push_back(game::makeHookSlot<WeatherLightningLevelHook<>>("Weather::getLightningLevel"));
            slots.push_back(game::makeHookSlot<WeatherIsRainingHook<>>("Weather::isRaining"));
            slots.push_back(game::makeHookSlot<WeatherIsLightningHook<>>("Weather::isLightning"));
            slots.push_back(game::makeHookSlot<BiomeCanHaveSnowfallHook<>>("Biome::canHaveSnowfall"));
            if constexpr (profiles::kActiveProfile.quirks.weatherShouldSnowExported) {
                slots.push_back(game::makeHookSlot<WeatherShouldSnowHook<>>("WeatherHelpers::shouldSnow"));
            }
        } else if constexpr (kHasWeatherTick<::Weather>) {
            slots.push_back(game::makeHookSlot<WeatherTickHook<>>("Weather::tick"));
            if constexpr (profiles::kActiveProfile.quirks.weatherShouldSnowExported) {
                slots.push_back(game::makeHookSlot<WeatherShouldSnowHook<>>("WeatherHelpers::shouldSnow"));
            }
        } else {
            slots.push_back(game::makeHookSlot<DimensionTickHook<>>("Dimension::$tick"));
        }
        slots.push_back(game::makeHookSlot<WeatherGetTopSnowBlockPosHook>("WeatherHelpers::getTopSnowBlockPos"));
        slots.push_back(game::makeHookSlot<BlockSourceGetBiomeHook>("BlockSource::getBiome"));
        slots.push_back(game::makeHookSlot<BiomeGetTemperatureHook>("Biome::getTemperature"));
        slots.push_back(game::makeHookSlot<LevelRendererPlayerTickRainHook>("LevelRendererPlayer::$tickRain"));
        if constexpr (kHasCalcRainState<::LevelRendererCamera>) {
            slots.push_back(
                game::makeHookSlot<LevelRendererCameraCalcRainStateHook<>>("LevelRendererCamera::calcRainState")
            );
        } else {
            slots.push_back(
                game::makeHookSlot<LevelRendererCameraDoRainUpdateHook<>>("LevelRendererCamera::doRainUpdate")
            );
        }
        slots.push_back(
            game::makeHookSlot<LevelRendererPlayerCreateViewHook>("LevelRendererPlayer::createViewRenderObject")
        );
        appendRenderChunkEvictionHookSlots(slots);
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
