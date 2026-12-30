#include "playback/visuals/ReplayWorldEnvHooks.h"

#include "playback/platform/windows/game/HookGroup.h"
#include "playback/platform/windows/game/sym/GameSymbols.h"
#include "playback/platform/windows/game/AdaptiveHook.h"
#include "playback/platform/windows/game/compat/DimensionCompat.h"
#include "playback/platform/windows/game/sym/SignatureResolve.h"
#include "playback/platform/windows/mc/Context.h"
#include "playback/platform/windows/visuals/RenderChunkEvictionHooks.h"
#include "playback/utils/Log.h"
#include "playback/profiles/ActiveProfile.h"
#include "playback/visuals/ReplayWorldEnvState.h"

#include "ll/api/memory/Hook.h"
#include "mc/client/gui/screens/ScreenContext.h"
#include "mc/client/renderer/game/LevelRendererCamera.h"
#include "mc/client/renderer/game/LevelRendererPlayer.h"
#include "mc/common/SubClientId.h"
#include "mc/deps/core/math/Vec3.h"
#include "mc/deps/minecraft_renderer/objects/SkyRenderObject.h"
#include "mc/deps/minecraft_renderer/objects/ViewRenderData.h"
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
#include <atomic>
#include <concepts>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace playback::visuals {

namespace {

game::HookGroup& envHooks();
game::HookGroup& solidSkyHooks();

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
    auto lease = envHooks().tryEnter();
    if (!lease) return origin(time, a);
    int   whole = time;
    float frac  = a;
    if (resolveReplayTimeOfDay(whole, frac)) {
        return origin(whole, frac);
    }
    return origin(time, a);
}

bool fogDisabled() noexcept {
    auto const presentation = game::activeContext().presentation.load();
    return presentation && presentation->environment.disableFog;
}

// Tick hooks may see several dimensions. Only restore through the live receiver, never a cached pointer.
void syncWeatherFog(::Weather& weather, ReplayWeatherMode mode, bool pinLevels = false) {
    static std::atomic<bool> pendingRestore{};
    if (mode == ReplayWeatherMode::Recorded && !isReplayWorldEnvActive() && !pendingRestore.load()) return;
    static game::WorldGuard guard{};
    static std::unordered_map<::Weather*, float> saved;
    auto& ctx = game::activeContext();
    std::lock_guard lock(ctx.mutex);
    if (ctx.session.guard != guard) {
        saved.clear();
        pendingRestore = false;
        guard = ctx.session.guard;
    }
    bool const disable = fogDisabled();
    if (mode == ReplayWeatherMode::Recorded) {
        if (disable) weather.mFogLevel = 0.f;
        else if (auto it = saved.find(&weather); it != saved.end()) {
            weather.mFogLevel = it->second;
            saved.erase(it);
            pendingRestore = !saved.empty();
        }
        return;
    }
    // ViewDriver owns the baseline when disableFog was enabled first and already wrote zero.
    if (!disable) {
        saved.try_emplace(&weather, static_cast<float>(weather.mFogLevel));
        pendingRestore = true;
        if (pinLevels) {
            pinWeatherLevels(weather, mode);
            return;
        }
    }
    if (pinLevels) {
        if (auto const levels = core::replay::resolveWeatherOverride(mode)) {
            weather.mRainLevel = levels->rain;
            weather.mOldRainLevel = levels->rain;
            weather.mTargetRainLevel = levels->rain;
            weather.mLightningLevel = levels->lightning;
            weather.mOldLightningLevel = levels->lightning;
            weather.mTargetLightningLevel = levels->lightning;
        }
    }
    weather.mFogLevel = disable ? 0.f : targetFogLevelForMode(mode);
}

void syncDimensionFog(::Dimension* dim, ReplayWeatherMode mode) {
    if (dim && dim->mHasWeather && dim->mWeather.get()) syncWeatherFog(*dim->mWeather.get(), mode);
}

// Keeps overridden Weather rain, lightning, and fog levels pinned across vanilla Weather::tick updates (26.40+).
template <typename T = ::Weather>
struct WeatherTickHook : game::MemberHookBase<WeatherTickHook<T>, T, ll::memory::HookPriority::Normal, void()> {
    static auto identifier() { return &T::tick; }

    void detour() {
        auto lease = envHooks().tryEnter();
        this->origin();
        if (!lease) return;
        syncWeatherFog(*this, isReplayWorldEnvActive() ? activeWeatherMode() : ReplayWeatherMode::Recorded, true);
    }
};

// Keeps overridden Weather rain, lightning, and fog levels pinned across Dimension::$tick updates (26.10).
template <typename T = ::Dimension>
struct DimensionTickHook : game::MemberHookBase<DimensionTickHook<T>, T, ll::memory::HookPriority::Normal, void()> {
    static auto identifier() { return &T::$tick; }

    void detour() {
        auto lease = envHooks().tryEnter();
        this->origin();
        if (!lease) return;
        auto const mode = isReplayWorldEnvActive() ? activeWeatherMode() : ReplayWeatherMode::Recorded;
        if (!this->mHasWeather || this->mWeather.get() == nullptr) return;
        syncWeatherFog(*this->mWeather.get(), mode, true);
    }
};

// Weather getter hooks for 26.20 where Weather exposes exported getters and Biome::canHaveSnowfall.
template <typename T = ::Weather>
struct WeatherRainLevelHook
: game::MemberHookBase<WeatherRainLevelHook<T>, T, ll::memory::HookPriority::Normal, float(float) const> {
    static auto identifier() { return &T::getRainLevel; }

    float detour(float a) const {
        auto lease = envHooks().tryEnter();
        if (!lease) return this->origin(a);
        if (isReplayWorldEnvActive()) {
            if (auto const levels = core::replay::resolveWeatherOverride(activeWeatherMode())) {
                return levels->rain;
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
        auto lease = envHooks().tryEnter();
        if (!lease) return this->origin(a);
        if (isReplayWorldEnvActive()) {
            if (auto const levels = core::replay::resolveWeatherOverride(activeWeatherMode())) {
                return levels->lightning;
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
        auto lease = envHooks().tryEnter();
        if (!lease) return this->origin();
        if (isReplayWorldEnvActive()) {
            if (auto const levels = core::replay::resolveWeatherOverride(activeWeatherMode())) {
                return levels->isRaining;
            }
        }
        return this->origin();
    }
};

template <typename T = ::Weather>
struct WeatherIsLightningHook
: game::MemberHookBase<WeatherIsLightningHook<T>, T, ll::memory::HookPriority::Normal, bool() const> {
    static auto identifier() { return &T::isLightning; }

    bool detour() const {
        auto lease = envHooks().tryEnter();
        if (!lease) return this->origin();
        if (isReplayWorldEnvActive()) {
            if (auto const levels = core::replay::resolveWeatherOverride(activeWeatherMode())) {
                return levels->isLightning;
            }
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
        auto lease = envHooks().tryEnter();
        if (!lease) return this->origin(region, pos);
        if (isReplayWorldEnvActive()) {
            if (auto const levels = core::replay::resolveWeatherOverride(activeWeatherMode());
                levels && levels->forceSnow) {
                return *levels->forceSnow;
            }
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
        auto lease = envHooks().tryEnter();
        if (!lease) return WeatherShouldSnowHook::origin(region, pos);
        if (isReplayWorldEnvActive()) {
            if (auto const levels = core::replay::resolveWeatherOverride(activeWeatherMode());
                levels && levels->forceSnow) {
                return *levels->forceSnow;
            }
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
        auto lease = envHooks().tryEnter();
        if (!lease) return this->origin();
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
        auto lease = envHooks().tryEnter();
        if (!lease) return this->origin(rainPos);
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
    auto lease = envHooks().tryEnter();
    if (!lease) return origin(region, pos);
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
    auto lease = envHooks().tryEnter();
    if (!lease || !isInTickRain()) [[likely]]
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
    auto lease = envHooks().tryEnter();
    if (!lease || !isInTickRain()) [[likely]]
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
    auto lease = envHooks().tryEnter();
    if (!lease) {
        origin();
        return;
    }
    auto const mode = isReplayWorldEnvActive() ? activeWeatherMode() : ReplayWeatherMode::Recorded;
    syncDimensionFog(this->mDimension, mode);
    if (mode == ReplayWeatherMode::Recorded) {
        origin();
        return;
    }
    if (mode == ReplayWeatherMode::Clear || mode == ReplayWeatherMode::Overcast) return;

    Biome const* fallback = nullptr;
    if (auto* dim = this->mDimension; dim && dim->mHasWeather) {
        fallback = findRainCapableBiome(this->mLevel);
    }
    {
        RainBiomeScope scope{fallback};
        origin();
    }
    syncDimensionFog(this->mDimension, isReplayWorldEnvActive() ? activeWeatherMode() : ReplayWeatherMode::Recorded);
}

void applyReplayViewWeather(::ViewRenderObject& view, ReplayWeatherMode mode) {
    view.mSkyState->mFogLevel = fogDisabled() ? 0.f : targetFogLevelForMode(mode);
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

template <typename StorageT>
[[nodiscard]] bool isEndDimensionViewData(StorageT const& viewData) noexcept {
    if constexpr (requires { static_cast<bool>(viewData->mIsEndDimension); }) {
        return static_cast<bool>(viewData->mIsEndDimension);
    } else if constexpr (requires { static_cast<bool>(viewData.mIsEndDimension); }) {
        return static_cast<bool>(viewData.mIsEndDimension);
    } else {
        return false;
    }
}

template <typename StorageT>
[[nodiscard]] bool isCameraUnderLiquidViewData(StorageT const& viewData) noexcept {
    if constexpr (requires { static_cast<bool>(viewData->mCameraUnderLiquid); }) {
        return static_cast<bool>(viewData->mCameraUnderLiquid);
    } else if constexpr (requires { static_cast<bool>(viewData.mCameraUnderLiquid); }) {
        return static_cast<bool>(viewData.mCameraUnderLiquid);
    } else {
        return false;
    }
}

template <typename StorageT>
void suppressSolidSkyViewData(StorageT& viewData) noexcept {
    if constexpr (requires { viewData->mSunriseColor->a = 0.0f; }) {
        viewData->mSunriseColor->a = 0.0f;
    } else if constexpr (requires { viewData->mSunriseColor.a = 0.0f; }) {
        viewData->mSunriseColor.a = 0.0f;
    } else if constexpr (requires { viewData.mSunriseColor->a = 0.0f; }) {
        viewData.mSunriseColor->a = 0.0f;
    } else if constexpr (requires { viewData.mSunriseColor.a = 0.0f; }) {
        viewData.mSunriseColor.a = 0.0f;
    }

    if constexpr (requires { viewData->mDrawClouds = false; }) {
        viewData->mDrawClouds = false;
    } else if constexpr (requires { viewData.mDrawClouds = false; }) {
        viewData.mDrawClouds = false;
    }
}

template <typename StorageT>
void suppressSolidSkyStarBrightness(StorageT& skyState) noexcept {
    if constexpr (requires { skyState->mStarBrightness = 0.0f; }) {
        skyState->mStarBrightness = 0.0f;
    } else if constexpr (requires { skyState.mStarBrightness = 0.0f; }) {
        skyState.mStarBrightness = 0.0f;
    }
}

void applySolidSky(::ViewRenderObject& view, ::Dimension const* dim, bool active) noexcept {
    auto const res = evaluateReplaySolidSky({
        .active             = active,
        .solidSkyEnabled    = isReplaySolidSkyEnabled(),
        .rendererSupported  = active && isReplaySolidSkyRendererSupported(),
        .hasDimension       = dim != nullptr,
        .dimensionId        = active && dim ? game::compat::dimensionIdValue(dim->getDimensionId()) : 0,
        .isEndDimensionView = active && isEndDimensionViewData(view.mViewData),
        .cameraUnderLiquid  = active && isCameraUnderLiquidViewData(view.mViewData),
    });
    // Recorded even while the solid sky is off, so an export can tell beforehand whether it would apply.
    recordReplaySolidSkyEvaluation(res.apply, res.reason);
    if (!res.apply) return;

    suppressSolidSkyViewData(view.mViewData);
    suppressSolidSkyStarBrightness(view.mSkyState);
}

template <typename T>
inline constexpr bool kIsVoidFnPtr = false;

template <typename C, typename... Args>
inline constexpr bool kIsVoidFnPtr<void (C::*)(Args...)> = true;

template <typename C, typename... Args>
inline constexpr bool kIsVoidFnPtr<void (C::*)(Args...) const> = true;

template <typename... Args>
inline constexpr bool kIsVoidFnPtr<void (*)(Args...)> = true;

template <typename CamT, typename FnPtr, typename Tag>
struct SolidSkySkipHook;

template <typename CamT, typename Tag, typename... Args>
struct SolidSkySkipHook<CamT, void (CamT::*)(Args...), Tag> : game::MemberHookBase<
                                                                  SolidSkySkipHook<CamT, void (CamT::*)(Args...), Tag>,
                                                                  CamT,
                                                                  ll::memory::HookPriority::Normal,
                                                                  void(Args...)> {
    static auto identifier() { return Tag::fnPtr(); }

    void detour(Args... args) {
        auto lease = solidSkyHooks().tryEnter();
        if (lease && isReplaySolidSkyApplied()) return;
        this->origin(std::forward<Args>(args)...);
    }
};

template <typename CamT, typename Tag, typename... Args>
struct SolidSkySkipHook<CamT, void (CamT::*)(Args...) const, Tag>
: game::MemberHookBase<
      SolidSkySkipHook<CamT, void (CamT::*)(Args...) const, Tag>,
      CamT,
      ll::memory::HookPriority::Normal,
      void(Args...) const> {
    static auto identifier() { return Tag::fnPtr(); }

    void detour(Args... args) const {
        auto lease = solidSkyHooks().tryEnter();
        if (lease && isReplaySolidSkyApplied()) return;
        this->origin(std::forward<Args>(args)...);
    }
};

template <typename CamT, typename Tag, typename... Args>
struct SolidSkySkipHook<CamT, void (*)(Args...), Tag>
: game::
      StaticHookBase<SolidSkySkipHook<CamT, void (*)(Args...), Tag>, ll::memory::HookPriority::Normal, void(Args...)> {
    static auto identifier() { return Tag::fnPtr(); }

    static void detour(Args... args) {
        auto lease = solidSkyHooks().tryEnter();
        if (lease && isReplaySolidSkyApplied()) return;
        SolidSkySkipHook::origin(std::forward<Args>(args)...);
    }
};

template <typename CamT>
struct RenderSkyTag {
    static auto fnPtr() { return &CamT::renderSky; }
};

template <typename CamT>
struct RenderSunAndMoonTag {
    static auto fnPtr() { return &CamT::renderSunAndMoon; }
};

template <typename CamT>
struct RenderStarsTag {
    static auto fnPtr() { return &CamT::renderStars; }
};

template <typename CamT>
struct RenderCloudsTag {
    static auto fnPtr() { return &CamT::renderClouds; }
};

template <typename CamT>
concept HasVoidRenderSky = requires {
    &CamT::renderSky;
    requires kIsVoidFnPtr<decltype(&CamT::renderSky)>;
};

template <typename CamT>
concept HasVoidRenderSunAndMoon = requires {
    &CamT::renderSunAndMoon;
    requires kIsVoidFnPtr<decltype(&CamT::renderSunAndMoon)>;
};

template <typename CamT>
concept HasVoidRenderStars = requires {
    &CamT::renderStars;
    requires kIsVoidFnPtr<decltype(&CamT::renderStars)>;
};

template <typename CamT>
concept HasVoidRenderClouds = requires {
    &CamT::renderClouds;
    requires kIsVoidFnPtr<decltype(&CamT::renderClouds)>;
};

// The scene pass clears to a color copied out during frame extraction; uncovered sky pixels show it.
template <typename Tag = void>
struct ReplaySceneClearPassHook : game::StaticHookBase<
                                      ReplaySceneClearPassHook<Tag>,
                                      ll::memory::HookPriority::Normal,
                                      void(void*, void*, uint32_t*, std::string const*, void*, void*)> {
    static uintptr_t identifier() { return game::sig::resolveSignature(game::sig::keys::SceneClearPass); }

    static void detour(
        void*              graph,
        void*              taskContext,
        uint32_t*          clearColor,
        std::string const* name,
        void*              arg4,
        void*              arg5
    ) {
        auto lease = solidSkyHooks().tryEnter();
        if (lease && name != nullptr && isReplaySolidSkyApplied()
            && *name == "[ClearColorDepth][Scene]") {
            if constexpr (profiles::kActiveProfile.quirks.sceneClearColorInTaskContext) {
                if (taskContext != nullptr) {
                    *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(taskContext) + 4) = solidSkyClearRgba();
                }
            } else {
                if (clearColor != nullptr) clearColor[0] = solidSkyClearRgba();
            }
        }
        ReplaySceneClearPassHook::origin(graph, taskContext, clearColor, name, arg4, arg5);
    }
};

// The 26.40+ scene clear pass takes 5 arguments; colorClear has handle at +0x00 and uint32_t clearColor at +0x08.
template <typename Tag = void>
struct ReplaySceneClearPassFiveArgHook : game::StaticHookBase<
                                             ReplaySceneClearPassFiveArgHook<Tag>,
                                             ll::memory::HookPriority::Normal,
                                             void(void*, std::string const*, void*, void*, void*)> {
    static uintptr_t identifier() { return game::sig::resolveSignature(game::sig::keys::SceneClearPass); }

    static void
    detour(void* graph, std::string const* name, void* resource, void* colorClear, void* depthStencilClear) {
        auto lease = solidSkyHooks().tryEnter();
        if (lease && colorClear != nullptr && name != nullptr && isReplaySolidSkyApplied()
            && *name == "[ClearColorDepth][Scene]") {
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(colorClear) + 8) = solidSkyClearRgba();
        }
        ReplaySceneClearPassFiveArgHook::origin(graph, name, resource, colorClear, depthStencilClear);
    }
};

template <typename Tag = void>
struct ReplayRenderCloudsSigHook : game::StaticHookBase<
                                       ReplayRenderCloudsSigHook<Tag>,
                                       ll::memory::HookPriority::Normal,
                                       void(void*, void*, void*, void*, void*, void*, float)> {
    static uintptr_t identifier() {
        return game::sig::resolveSignature(game::sig::keys::LevelRendererCameraRenderClouds);
    }

    static void detour(void* self, void* arg1, void* arg2, void* arg3, void* arg4, void* arg5, float arg6) {
        auto lease = solidSkyHooks().tryEnter();
        if (lease && isReplaySolidSkyApplied()) {
            return;
        }
        ReplayRenderCloudsSigHook::origin(self, arg1, arg2, arg3, arg4, arg5, arg6);
    }
};

template <typename CamT = ::LevelRendererCamera>
[[nodiscard]] bool appendSolidSkyHookSlots(std::vector<game::HookSlot>& slots) {
    if constexpr (HasVoidRenderSky<CamT>
                  && (HasVoidRenderClouds<CamT>
                      || profiles::kActiveProfile.hasSignature(game::sig::keys::LevelRendererCameraRenderClouds))
                  && profiles::kActiveProfile.hasSignature(game::sig::keys::SceneClearPass)) {
        using RenderSkyHook = SolidSkySkipHook<CamT, decltype(&CamT::renderSky), RenderSkyTag<CamT>>;
        slots.push_back(game::makeHookSlot<RenderSkyHook>("LevelRendererCamera::renderSky"));
        if constexpr (HasVoidRenderSunAndMoon<CamT>) {
            using RenderSunAndMoonHook =
                SolidSkySkipHook<CamT, decltype(&CamT::renderSunAndMoon), RenderSunAndMoonTag<CamT>>;
            slots.push_back(game::makeHookSlot<RenderSunAndMoonHook>("LevelRendererCamera::renderSunAndMoon"));
        }
        if constexpr (HasVoidRenderStars<CamT>) {
            using RenderStarsHook = SolidSkySkipHook<CamT, decltype(&CamT::renderStars), RenderStarsTag<CamT>>;
            slots.push_back(game::makeHookSlot<RenderStarsHook>("LevelRendererCamera::renderStars"));
        }
        if constexpr (HasVoidRenderClouds<CamT>) {
            using RenderCloudsHook = SolidSkySkipHook<CamT, decltype(&CamT::renderClouds), RenderCloudsTag<CamT>>;
            slots.push_back(game::makeHookSlot<RenderCloudsHook>("LevelRendererCamera::renderClouds"));
        } else {
            slots.push_back(game::makeHookSlot<ReplayRenderCloudsSigHook<>>("LevelRendererCamera::renderClouds (sig)"));
        }
        if constexpr (profiles::kActiveProfile.quirks.sceneClearPassFiveArg) {
            slots.push_back(game::makeHookSlot<ReplaySceneClearPassFiveArgHook<>>("scene clear pass (5-arg)"));
        } else {
            slots.push_back(game::makeHookSlot<ReplaySceneClearPassHook<>>("scene clear pass"));
        }
        return true;
    } else {
        (void)slots;
        return false;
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
    auto lease = envHooks().tryEnter();
    if (!lease) return origin(renderObject, screenContext, clientSubId);
    bool const        active = isReplayWorldEnvActive();
    auto const mode = active ? activeWeatherMode() : ReplayWeatherMode::Recorded;
    syncDimensionFog(this->mDimension, mode);
    auto* view = origin(renderObject, screenContext, clientSubId);
    if (view != nullptr) {
        if (active && mode != ReplayWeatherMode::Recorded) {
            applyReplayViewWeather(*view, mode);
        }
        applySolidSky(*view, this->mDimension, active);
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
    auto lease = envHooks().tryEnter();
    if (!lease) return origin(screenContext, clientSubId);
    bool const        active = isReplayWorldEnvActive();
    auto const mode = active ? activeWeatherMode() : ReplayWeatherMode::Recorded;
    syncDimensionFog(this->mDimension, mode);
    auto view = origin(screenContext, clientSubId);
    if (active && mode != ReplayWeatherMode::Recorded) {
        applyReplayViewWeather(view, mode);
    }
    applySolidSky(view, this->mDimension, active);
    return view;
}
#endif

game::HookGroup& envHooks() {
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

    return hooks;
}

game::HookGroup& solidSkyHooks() {
    static game::HookGroup hooks = [] {
        std::vector<game::HookSlot> slots;
        if (!appendSolidSkyHookSlots(slots)) return game::HookGroup{};
        return game::HookGroup{std::move(slots)};
    }();
    return hooks;
}

} // namespace

game::HookGroup& renderChunkEvictionGroup() { return envHooks(); }

bool hookReplayWorldEnv(bool enable) {
    static std::mutex mutex;
    auto& hooks = envHooks();
    auto& skyHooks = solidSkyHooks();

    std::lock_guard lock(mutex);
    if (enable) {
        if (!hooks.install("Replay world env") || !hooks.allInstalled()) {
            setReplaySolidSkyHooksReady(false);
            return false;
        }
        bool const skyReady = !skyHooks.empty() && skyHooks.install("Replay solid sky") && skyHooks.allInstalled();
        setReplaySolidSkyHooksReady(skyReady);
        return true;
    }

    // Invalidate before the first removal. Each group retains only slots whose unhook failed for a later retry.
    setReplaySolidSkyHooksReady(false);
    setReplayWorldEnvActive(false);
    bool const skyRemoved   = skyHooks.uninstall();
    bool const worldRemoved = hooks.uninstall();
    return skyRemoved && worldRemoved;
}

} // namespace playback::visuals
