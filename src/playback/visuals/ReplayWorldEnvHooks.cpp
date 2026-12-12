#include "ReplayWorldEnvHooks.h"

#include "playback/Playback.h"

#include "ll/api/memory/Hook.h"
#include "ll/api/memory/Signature.h"
#include "ll/api/service/Bedrock.h"
#include "mc/client/game/ClientInstance.h"
#include "mc/client/game/IClientInstance.h"
#include "mc/client/gui/screens/ScreenContext.h"
#include "mc/client/options/IOptions.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/client/renderer/chunks/RenderChunkBuilder.h"
#include "mc/client/renderer/chunks/RenderChunkCoordinator.h"
#include "mc/client/renderer/chunks/RenderChunkGeometry.h"
#include "mc/client/renderer/game/LevelRenderer.h"
#include "mc/client/renderer/game/LevelRendererCamera.h"
#include "mc/client/renderer/game/LevelRendererPlayer.h"
#include "mc/common/SubClientId.h"
#include "mc/deps/core/math/Vec3.h"
#include "mc/deps/minecraft_renderer/objects/SkyRenderObject.h"
#include "mc/deps/minecraft_renderer/objects/ViewRenderData.h"
#include "mc/deps/minecraft_renderer/objects/ViewRenderObject.h"
#include "mc/deps/minecraft_renderer/objects/WeatherRenderObject.h"
#include "mc/deps/minecraft_renderer/renderer/Mesh.h"
#include "mc/world/level/BlockPos.h"
#include "mc/world/level/BlockSource.h"
#include "mc/world/level/ChunkBlockPos.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/SubChunkPos.h"
#include "mc/world/level/Weather.h"
#include "mc/world/level/WeatherHelpers.h"
#include "mc/world/level/biome/Biome.h"
#include "mc/world/level/biome/registry/BiomeRegistry.h"
#include "mc/world/level/chunk/LevelChunk.h"
#include "mc/world/level/dimension/Dimension.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <variant>
#include <vector>

namespace playback::visuals {

namespace {

std::atomic<bool>    gActive{false};
std::atomic<bool>    gRecordedTimeValid{false};
std::atomic<int>     gRecordedTimeTicks{0};
std::atomic<bool>    gDaylightCycleRunning{false};
std::atomic<float>   gPartialTick{0.0f};
std::atomic<bool>    gTimeOverrideEnabled{false};
std::atomic<double>  gTimeOverrideTicks{0.0};
std::atomic<uint8_t> gWeatherMode{static_cast<uint8_t>(ReplayWeatherMode::Recorded)};
std::atomic<bool>     gSolidSky{false};
std::atomic<uint32_t> gSolidSkyColor{0x00FF00};
std::atomic<bool>     gSolidSkyApplied{false};
std::atomic<uint8_t>  gSolidSkyReason{static_cast<uint8_t>(ReplaySkyInactiveReason::None)};
std::atomic<uint8_t>  gSolidSkyBlocker{static_cast<uint8_t>(ReplaySkyInactiveReason::None)};
std::atomic<bool>          gExportChunkFadeSkip{false};
std::atomic<std::uint64_t> gRenderChunkProgressCounter{0};

thread_local bool         tInTickRain        = false;
thread_local Biome const* tRainFallbackBiome = nullptr;

[[nodiscard]] ReplayWeatherMode activeWeatherMode() noexcept {
    return static_cast<ReplayWeatherMode>(gWeatherMode.load(std::memory_order_acquire));
}

[[nodiscard]] bool isRainSuppressedMode(ReplayWeatherMode mode) noexcept {
    return mode == ReplayWeatherMode::Clear || mode == ReplayWeatherMode::Overcast || mode == ReplayWeatherMode::Snow;
}

[[nodiscard]] float targetFogLevelForMode(ReplayWeatherMode mode) noexcept {
    return mode == ReplayWeatherMode::Clear ? 0.0f : 1.0f;
}

// bgfx packs clear colors as 0xRRGGBBAA.
[[nodiscard]] uint32_t solidSkyClearRgba() noexcept {
    return ((gSolidSkyColor.load(std::memory_order_relaxed) & 0xFFFFFF) << 8) | 0xFF;
}

[[nodiscard]] bool solidSkyApplied() noexcept { return gSolidSkyApplied.load(std::memory_order_acquire); }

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
    if (gActive.load(std::memory_order_acquire)) {
        if (gTimeOverrideEnabled.load(std::memory_order_acquire)) {
            double const val    = gTimeOverrideTicks.load(std::memory_order_relaxed);
            double const wholeD = std::floor(val);
            float const  frac   = std::clamp(static_cast<float>(val - wholeD), 0.0f, 1.0f);
            int const    whole  = static_cast<int>(((static_cast<int64_t>(wholeD) % 24000) + 24000) % 24000);
            return origin(whole, frac);
        }
        if (gRecordedTimeValid.load(std::memory_order_acquire)) {
            int const   whole = gRecordedTimeTicks.load(std::memory_order_relaxed);
            float const frac  = gDaylightCycleRunning.load(std::memory_order_acquire)
                                  ? std::clamp(gPartialTick.load(std::memory_order_relaxed), 0.0f, 1.0f)
                                  : 0.0f;
            return origin(whole, frac);
        }
    }
    return origin(time, a);
}

// Keeps overridden Weather rain, lightning, and fog levels pinned across vanilla Dimension::$tick updates.
LL_TYPE_INSTANCE_HOOK(DimensionTickHook, ll::memory::HookPriority::Normal, Dimension, &Dimension::$tick, void) {
    origin();
    if (!gActive.load(std::memory_order_acquire)) return;
    auto const mode = activeWeatherMode();
    if (mode == ReplayWeatherMode::Recorded) return;
    if (!this->mHasWeather || this->mWeather.get() == nullptr) return;
    float const targetRain        = (mode == ReplayWeatherMode::Clear) ? 0.0f : 1.0f;
    float const targetLightning   = (mode == ReplayWeatherMode::Thunder) ? 1.0f : 0.0f;
    auto&       weather           = *this->mWeather.get();
    weather.mRainLevel            = targetRain;
    weather.mOldRainLevel         = targetRain;
    weather.mTargetRainLevel      = targetRain;
    weather.mLightningLevel       = targetLightning;
    weather.mOldLightningLevel    = targetLightning;
    weather.mTargetLightningLevel = targetLightning;
    weather.mFogLevel             = targetFogLevelForMode(mode);
}

LL_STATIC_HOOK(
    WeatherGetTopSnowBlockPosHook,
    ll::memory::HookPriority::Normal,
    &WeatherHelpers::getTopSnowBlockPos,
    ::BlockPos const,
    ::BlockSource&    region,
    ::BlockPos const& pos
) {
    if (gActive.load(std::memory_order_acquire) && activeWeatherMode() == ReplayWeatherMode::Snow) {
        if (auto* chunk = region.getChunkAt(pos)) {
            return chunk->getTopRainBlockPos(ChunkBlockPos{pos, region.getMinHeight()});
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
    if (!tInTickRain) [[likely]]
        return origin(pos);
    auto const& biome = origin(pos);
    if (!biome.mRain && tRainFallbackBiome != nullptr) {
        return *tRainFallbackBiome;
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
    if (!tInTickRain) [[likely]]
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
    if (!gActive.load(std::memory_order_acquire)) {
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

    struct TickRainScope {
        bool         prevInTickRain;
        Biome const* prevFallback;
        explicit TickRainScope(Biome const* fallback) noexcept
        : prevInTickRain(tInTickRain),
          prevFallback(tRainFallbackBiome) {
            tInTickRain        = true;
            tRainFallbackBiome = fallback;
        }
        ~TickRainScope() noexcept {
            tInTickRain        = prevInTickRain;
            tRainFallbackBiome = prevFallback;
        }
    };

    Biome const* fallback = nullptr;
    if (auto* dim = this->mDimension; dim && dim->mHasWeather) {
        fallback = findRainCapableBiome(this->mLevel);
    }
    {
        TickRainScope scope{fallback};
        origin();
    }
    syncWeatherFog();
}

// Clears rain sample counts and splash particles for Clear, Overcast, and Snow overrides.
LL_TYPE_INSTANCE_HOOK(
    LevelRendererCameraCalcRainStateHook,
    ll::memory::HookPriority::Normal,
    LevelRendererCamera,
    &LevelRendererCamera::calcRainState,
    ::LevelRendererCamera::RainState,
    ::Vec3 const& rainPos
) {
    bool const        active = gActive.load(std::memory_order_acquire);
    ReplayWeatherMode mode   = ReplayWeatherMode::Recorded;
    if (active) {
        mode = activeWeatherMode();
    }
    auto state = [&]() -> ::LevelRendererCamera::RainState {
        if (active && mode != ReplayWeatherMode::Recorded && !tInTickRain) {
            struct RainBiomeScope {
                bool         prevInTickRain;
                Biome const* prevFallback;
                explicit RainBiomeScope(Biome const* fallback) noexcept
                : prevInTickRain(tInTickRain),
                  prevFallback(tRainFallbackBiome) {
                    tInTickRain        = true;
                    tRainFallbackBiome = fallback;
                }
                ~RainBiomeScope() noexcept {
                    tInTickRain        = prevInTickRain;
                    tRainFallbackBiome = prevFallback;
                }
            };
            Biome const* fallback = nullptr;
            if (auto* dim = this->mDimension; dim && dim->mHasWeather) {
                fallback = findRainCapableBiome(this->mLevel);
            }
            RainBiomeScope scope{fallback};
            return origin(rainPos);
        }
        return origin(rainPos);
    }();
    if (active && isRainSuppressedMode(mode)) {
        state.mRainCount      = 0;
        state.mRainPosSamples = 0;
        state.mRainSplashParticles->clear();
        state.mSmokeParticles->clear();
    }
    return state;
}

void applySolidSky(::ViewRenderObject& view, ::Dimension const* dim, bool active) noexcept {
    auto reason = ReplaySkyInactiveReason::None;
    bool apply  = active && gSolidSky.load(std::memory_order_acquire);
    if (active && !isReplaySolidSkyRendererSupported()) {
        reason = ReplaySkyInactiveReason::Renderer;
    } else if (active
               && (dim == nullptr || dim->getDimensionId() != DimensionType{0} || view.mViewData->mIsEndDimension)) {
        reason = ReplaySkyInactiveReason::Dimension;
    } else if (active && view.mViewData->mCameraUnderLiquid) {
        reason = ReplaySkyInactiveReason::UnderLiquid;
    }
    if (reason != ReplaySkyInactiveReason::None) apply = false;
    // Recorded even while the solid sky is off, so an export can tell beforehand whether it would apply.
    gSolidSkyBlocker.store(static_cast<uint8_t>(reason), std::memory_order_relaxed);
    gSolidSkyReason.store(static_cast<uint8_t>(reason), std::memory_order_relaxed);
    gSolidSkyApplied.store(apply, std::memory_order_release);
    if (!apply) return;

    view.mViewData->mSunriseColor->a = 0.0f;
    view.mViewData->mDrawClouds      = false;
    view.mSkyState->mStarBrightness  = 0.0f;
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
    bool const        active = gActive.load(std::memory_order_acquire);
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
            static_assert(
                sizeof(view.mWeatherState->mWeatherOcclusionTexture) == sizeof(void*) + sizeof(std::shared_ptr<void>)
            );
            auto const* occlusionPtr = reinterpret_cast<std::shared_ptr<void> const*>(
                reinterpret_cast<char const*>(&view.mWeatherState->mWeatherOcclusionTexture) + sizeof(void*)
            );
            if (*occlusionPtr) {
                auto* snowTex = &*view.mWeatherState->mWeatherSnowOcclusionTexture;
                snowTex->~ServerTexture();
                new (snowTex) mce::ServerTexture(*view.mWeatherState->mWeatherOcclusionTexture);
            }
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
    applySolidSky(view, this->mDimension, active);
    return view;
}

LL_TYPE_INSTANCE_HOOK(
    LevelRendererCameraRenderSkyHook,
    ll::memory::HookPriority::Normal,
    LevelRendererCamera,
    &LevelRendererCamera::renderSky,
    void,
    ::ScreenContext&                             screenContext,
    ::ViewRenderObject const&                    renderObj,
    ::BaseSceneDirectionalLightRenderData const& sceneDirectionalLightRenderData
) {
    if (solidSkyApplied()) return;
    origin(screenContext, renderObj, sceneDirectionalLightRenderData);
}

LL_TYPE_INSTANCE_HOOK(
    LevelRendererCameraRenderSunAndMoonHook,
    ll::memory::HookPriority::Normal,
    LevelRendererCamera,
    &LevelRendererCamera::renderSunAndMoon,
    void,
    ::ScreenContext&                             screenContext,
    ::ViewRenderData const&                      renderData,
    ::SkyRenderObject const&                     skyData,
    ::BaseSceneDirectionalLightRenderData const& sceneDirectionalLightRenderData
) {
    if (solidSkyApplied()) return;
    origin(screenContext, renderData, skyData, sceneDirectionalLightRenderData);
}

LL_STATIC_HOOK(
    LevelRendererCameraRenderStarsHook,
    ll::memory::HookPriority::Normal,
    &LevelRendererCamera::renderStars,
    void,
    ::ScreenContext&         screenContext,
    ::ViewRenderData const&  renderData,
    ::SkyRenderObject const& skyData
) {
    if (solidSkyApplied()) return;
    origin(screenContext, renderData, skyData);
}

LL_STATIC_HOOK(
    LevelRendererCameraRenderCloudsHook,
    ll::memory::HookPriority::Normal,
    &LevelRendererCamera::renderClouds,
    void,
    ::ScreenContext&          screenContext,
    ::ViewRenderObject const& renderObj,
    float                     levelRenderDistance
) {
    if (solidSkyApplied()) return;
    origin(screenContext, renderObj, levelRenderDistance);
}

[[nodiscard]] bool isBuiltMeshEmptyOrInvalid(::RenderChunkBuilder const& builder, bool isBuilding) {
    if (!isBuilding) return false;
    ::mce::Mesh const* mesh = builder.mBuiltMesh.get();
    return mesh == nullptr || !mesh->isValid();
}

[[nodiscard]] bool isGeometryEmpty(::RenderChunkGeometry const& geometry) {
    return std::holds_alternative<std::monostate>(geometry.mMeshData.get());
}

[[nodiscard]] bool hasRenderableMesh(::RenderChunkGeometry const& geometry) {
    return !isGeometryEmpty(geometry)
        && geometry.mFlags.get().test(static_cast<std::size_t>(::RenderChunkGeometry::Bit::CanRender));
}

// RenderChunkInstanced::clearMeshData is inlined in 26.10; this mirrors its body.
void clearInstancedMeshData(void* instanced) {
    using ll::memory_literals::operator""_sig;
    using ResetIndicesFn                     = void (*)(void*);
    static ResetIndicesFn const resetIndices = [] {
        auto const fn = reinterpret_cast<ResetIndicesFn>(
            "48 89 5C 24 10 48 89 74 24 18 48 89 7C 24 20 41 56 48 83 EC 60 48 8B F1 48 85 C9 74 ? 80 79 10 02"_sig
                .resolve(true)
        );
        if (fn == nullptr) {
            Playback::getInstance().getSelf().getLogger().warn(
                "Replay world env: RenderChunkInstanced::_resetIndices not found"
            );
        }
        return fn;
    }();
    if (instanced == nullptr) return;
    auto* const bytes     = static_cast<std::uint8_t*>(instanced);
    auto const  resetGeom = [](void* geometry) {
        if (geometry != nullptr) static_cast<::RenderChunkGeometry*>(geometry)->reset();
    };
    if (auto* const shared = *reinterpret_cast<std::uint8_t**>(bytes + 0x10); shared != nullptr) {
        resetGeom(*reinterpret_cast<void**>(shared + 0x28));
    }
    resetGeom(*reinterpret_cast<void**>(bytes + 0x20));
    bytes[8] &= static_cast<std::uint8_t>(~0x10u);
    resetGeom(*reinterpret_cast<void**>(bytes + 0x58));
    resetGeom(*reinterpret_cast<void**>(bytes + 0x68));
    if (resetIndices != nullptr) {
        resetIndices(bytes + 0x30);
        resetIndices(bytes + 0x78);
    }
}

bool evictStaleInstancedIfSharedEmpty(void* instanced) {
    if (instanced == nullptr) return false;
    auto const* const     bytes           = static_cast<std::uint8_t const*>(instanced);
    constexpr std::size_t kInstGeomOffset = 0x20;
    auto const* const     shared          = *reinterpret_cast<void* const*>(bytes + 0x10);
    auto const* const     instGeom = *reinterpret_cast<::RenderChunkGeometry const* const*>(bytes + kInstGeomOffset);
    if (instGeom == nullptr) return false;
    auto const* const sharedGeom =
        shared != nullptr
            ? *reinterpret_cast<::RenderChunkGeometry const* const*>(static_cast<std::uint8_t const*>(shared) + 0x28)
            : nullptr;
    if (sharedGeom == nullptr || !hasRenderableMesh(*sharedGeom)) {
        if (instGeom != sharedGeom || !isGeometryEmpty(*instGeom)) {
            clearInstancedMeshData(instanced);
            return true;
        }
    }
    return false;
}

void evictEmptySubChunkInstances(::BlockPos const& worldPos) {
    auto client = ll::service::getClientInstance();
    if (!client) return;
    auto* renderer = client->getLevelRenderer();
    auto* player   = client->getLocalPlayer();
    if (!renderer || !player) return;
    auto coordinator = renderer->getRenderChunkCoordinator(player->getDimensionId());
    if (!coordinator) return;
    SubChunkPos const scPos{worldPos.x >> 4, worldPos.y >> 4, worldPos.z >> 4};
    for (auto* camera : *coordinator->mLevelRendererCameraListenerList) {
        if (!camera) continue;
        auto* inst = camera->getRenderChunkInstancedAt(scPos);
        if (!inst) continue;
        auto const* bytes    = reinterpret_cast<std::uint8_t const*>(inst);
        auto const* instGeom = *reinterpret_cast<::RenderChunkGeometry const* const*>(bytes + 0x20);
        auto const* nextGeom = *reinterpret_cast<::RenderChunkGeometry const* const*>(bytes + 0x68);
        if ((instGeom != nullptr && !isGeometryEmpty(*instGeom))
            || (nextGeom != nullptr && !isGeometryEmpty(*nextGeom))) {
            clearInstancedMeshData(inst);
        }
    }
}

LL_TYPE_INSTANCE_HOOK(
    RenderChunkGeometryEndRebuildHook,
    ll::memory::HookPriority::Normal,
    RenderChunkGeometry,
    &RenderChunkGeometry::endRebuild,
    void,
    ::RenderChunkBuilder&           builder,
    ::mce::BufferResourceService&   bufferResourceService,
    bool                            isBuilding,
    ::dragon::RenderMetadata const& renderMetadata,
    bool                            useSplitStream
) {
    bool const  active       = gActive.load(std::memory_order_acquire);
    bool const  preEmpty     = active && isBuiltMeshEmptyOrInvalid(builder, isBuilding);
    float const preReadyTime = this->mReadyTime;
    origin(builder, bufferResourceService, isBuilding, renderMetadata, useSplitStream);
    gRenderChunkProgressCounter.fetch_add(1, std::memory_order_relaxed);
    if (active && isBuilding && (preEmpty || isGeometryEmpty(*this))) {
        this->reset();
        evictEmptySubChunkInstances(*this->mPosition);
    }
    if (gExportChunkFadeSkip.load(std::memory_order_acquire) && preReadyTime == 0.0f && this->mReadyTime > 0.0f) {
        this->mReadyTime = std::max(0.001f, this->mReadyTime - 60.0f);
    }
}

using ll::memory_literals::operator""_sig;

struct ReplayPromoteHookTag {};

LL_TYPE_STATIC_HOOK(
    RenderChunkInstancedPromoteHook,
    ll::memory::HookPriority::Normal,
    ReplayPromoteHookTag,
    "48 89 5C 24 10 48 89 6C 24 18 56 57 41 56 48 83 EC 30 48 8B D9 0F B6 41 09 90 3C 01"_sig,
    bool,
    void* instanced
) {
    bool const promoted = origin(instanced);
    gRenderChunkProgressCounter.fetch_add(1, std::memory_order_relaxed);
    if (gActive.load(std::memory_order_acquire)) {
        evictStaleInstancedIfSharedEmpty(instanced);
    }
    return promoted;
}

struct ReplaySceneClearHookTag {};

// The scene pass clears to a color copied out during frame extraction; uncovered sky pixels show it.
LL_TYPE_STATIC_HOOK(
    ReplaySceneClearPassHook,
    ll::memory::HookPriority::Normal,
    ReplaySceneClearHookTag,
    "48 89 5C 24 10 55 56 57 41 54 41 55 41 56 41 57 48 8D AC 24 D0 FD FF FF 48 81 EC 30 03 00 00 0F 29 B4 24 20 03 00 00 49 8B D9 48 8B FA 4C 8B E9"_sig,
    void*,
    void*              graph,
    void*              viewRect,
    uint32_t*          clearColor,
    std::string const* name,
    void*              arg4,
    void*              arg5
) {
    if (clearColor != nullptr && name != nullptr && solidSkyApplied() && *name == "[ClearColorDepth][Scene]") {
        clearColor[0] = solidSkyClearRgba();
    }
    return origin(graph, viewRect, clearColor, name, arg4, arg5);
}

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
    static bool                  complete  = false;
    static std::vector<HookSlot> slots;

    if (enable) {
        if (installed) return complete;
        slots = {
            makeSlot<DimensionGetTimeOfDayHook>("Dimension::$getTimeOfDay"),
            makeSlot<DimensionTickHook>("Dimension::$tick"),
            makeSlot<WeatherGetTopSnowBlockPosHook>("WeatherHelpers::getTopSnowBlockPos"),
            makeSlot<BlockSourceGetBiomeHook>("BlockSource::getBiome"),
            makeSlot<BiomeGetTemperatureHook>("Biome::getTemperature"),
            makeSlot<LevelRendererPlayerTickRainHook>("LevelRendererPlayer::$tickRain"),
            makeSlot<LevelRendererCameraCalcRainStateHook>("LevelRendererCamera::calcRainState"),
            makeSlot<LevelRendererPlayerCreateViewHook>("LevelRendererPlayer::createViewRenderObject"),
            makeSlot<LevelRendererCameraRenderSkyHook>("LevelRendererCamera::renderSky"),
            makeSlot<LevelRendererCameraRenderSunAndMoonHook>("LevelRendererCamera::renderSunAndMoon"),
            makeSlot<LevelRendererCameraRenderStarsHook>("LevelRendererCamera::renderStars"),
            makeSlot<LevelRendererCameraRenderCloudsHook>("LevelRendererCamera::renderClouds"),
            makeSlot<RenderChunkGeometryEndRebuildHook>("RenderChunkGeometry::endRebuild"),
            makeSlot<RenderChunkInstancedPromoteHook>("RenderChunkInstanced::promoteSortedGeometry"),
            makeSlot<ReplaySceneClearPassHook>("scene clear pass"),
        };
        complete = true;
        for (auto& slot : slots) {
            slot.ok   = slot.hook();
            complete &= slot.ok;
        }
        installed = true;
        if (!complete) {
            std::string missing;
            for (auto const& slot : slots) {
                if (!slot.ok) missing += std::string(" ") + slot.name;
            }
            Playback::getInstance().getSelf().getLogger().warn("Replay world env hooks incomplete:{}", missing);
        }
        return complete;
    }

    if (!installed) return true;
    bool allUnhooked = true;
    for (auto& slot : slots) {
        if (slot.ok) {
            if (slot.unhook()) slot.ok = false;
            else allUnhooked = false;
        }
    }
    if (allUnhooked) slots.clear();
    installed = !allUnhooked;
    complete  = false;
    setReplayWorldEnvActive(false);
    return allUnhooked;
}

void setReplayWorldEnvActive(bool active) noexcept {
    if (!active) {
        gActive.store(false, std::memory_order_release);
        gRecordedTimeValid.store(false, std::memory_order_release);
        gTimeOverrideEnabled.store(false, std::memory_order_release);
        gWeatherMode.store(static_cast<uint8_t>(ReplayWeatherMode::Recorded), std::memory_order_release);
        gSolidSky.store(false, std::memory_order_release);
        gSolidSkyApplied.store(false, std::memory_order_release);
        gSolidSkyReason.store(static_cast<uint8_t>(ReplaySkyInactiveReason::None), std::memory_order_release);
        gSolidSkyBlocker.store(static_cast<uint8_t>(ReplaySkyInactiveReason::None), std::memory_order_release);
        return;
    }
    gActive.store(true, std::memory_order_release);
}

void setReplayWorldTimeState(int recordedTimeTicks, bool daylightCycleRunning, float partialTick) noexcept {
    gRecordedTimeTicks.store(recordedTimeTicks, std::memory_order_relaxed);
    gDaylightCycleRunning.store(daylightCycleRunning, std::memory_order_relaxed);
    gPartialTick.store(partialTick, std::memory_order_relaxed);
    gRecordedTimeValid.store(true, std::memory_order_release);
}

void setReplayWorldTimeOverride(std::optional<double> overrideTimeTicks) noexcept {
    if (overrideTimeTicks.has_value()) {
        gTimeOverrideTicks.store(*overrideTimeTicks, std::memory_order_relaxed);
        gTimeOverrideEnabled.store(true, std::memory_order_release);
    } else {
        gTimeOverrideEnabled.store(false, std::memory_order_release);
    }
}

void setReplayWeatherOverride(ReplayWeatherMode mode) noexcept {
    gWeatherMode.store(static_cast<uint8_t>(mode), std::memory_order_release);
}

ReplayWeatherMode getReplayWeatherOverride() noexcept {
    return static_cast<ReplayWeatherMode>(gWeatherMode.load(std::memory_order_acquire));
}

void setReplaySolidSky(bool enabled, uint32_t color) noexcept {
    gSolidSkyColor.store(color & 0xFFFFFF, std::memory_order_relaxed);
    gSolidSky.store(enabled, std::memory_order_release);
    if (!enabled) gSolidSkyApplied.store(false, std::memory_order_release);
}

bool isReplaySolidSkyRendererSupported() noexcept {
    auto client = ll::service::getClientInstance();
    if (!client) return true;
    auto const& options = client->getOptions();
    return !options.getDeferred() && !options.getRayTracing();
}

ReplaySkyStatus getReplaySkyStatus() noexcept {
    ReplaySkyStatus status;
    status.solid  = gSolidSky.load(std::memory_order_acquire);
    status.color  = gSolidSkyColor.load(std::memory_order_relaxed);
    status.active = status.solid && gSolidSkyApplied.load(std::memory_order_acquire);
    if (status.solid && !status.active) {
        status.reason = isReplaySolidSkyRendererSupported()
                          ? static_cast<ReplaySkyInactiveReason>(gSolidSkyReason.load(std::memory_order_relaxed))
                          : ReplaySkyInactiveReason::Renderer;
    }
    return status;
}

ReplaySkyInactiveReason getReplaySolidSkyBlocker() noexcept {
    if (!isReplaySolidSkyRendererSupported()) return ReplaySkyInactiveReason::Renderer;
    return static_cast<ReplaySkyInactiveReason>(gSolidSkyBlocker.load(std::memory_order_relaxed));
}

void setExportChunkFadeSkip(bool enabled) noexcept { gExportChunkFadeSkip.store(enabled, std::memory_order_release); }

template <typename T>
static T const& chunkField(::RenderChunkShared const& chunk, std::size_t offset) noexcept {
    return *reinterpret_cast<T const*>(reinterpret_cast<std::byte const*>(&chunk) + offset);
}

static bool isChunkBuilding(::RenderChunkShared const& chunk) noexcept {
    // +0x04: mBuildState (0 = building).
    return chunkField<std::atomic<int>>(chunk, 0x04).load(std::memory_order_acquire) == 0;
}

static bool isVisibilityBuilding(::RenderChunkShared const& chunk) noexcept {
    // +0x20: mVisibilityBuildState (1 = building, 2 = building but dirty).
    auto const state = chunkField<std::atomic<int>>(chunk, 0x20).load(std::memory_order_acquire);
    return state == 1 || state == 2;
}

static auto const& currentChunkGeometry(::RenderChunkShared const& chunk) noexcept {
    // +0x28: mCurrentRenderChunkGeometry.
    return chunkField<std::shared_ptr<::RenderChunkGeometry>>(chunk, 0x28);
}

static bool hasBuildingGeometry(::RenderChunkShared const& chunk) noexcept {
    // +0x40: mBuildingRenderChunkGeometry.
    return chunkField<std::shared_ptr<::RenderChunkGeometry>>(chunk, 0x40) != nullptr;
}

void snapLoadedRenderChunkFade(::IClientInstance* client, int dimensionId) noexcept {
    if (!client) return;
    auto* lr = client->getLevelRenderer();
    if (!lr) return;
    auto coord = lr->getRenderChunkCoordinator(DimensionType{dimensionId});
    if (!coord) return;
    for (auto const& [_, weak] : *coord->mRenderChunkSharedMap) {
        auto sp = weak.lock();
        if (!sp) continue;
        if (isChunkBuilding(*sp)) continue;
        auto const& geo = currentChunkGeometry(*sp);
        if (geo && geo->mFlags->test(static_cast<std::size_t>(::RenderChunkGeometry::Bit::Built))
            && geo->mReadyTime > 0.0f) {
            geo->mReadyTime = std::max(0.001f, geo->mReadyTime - 60.0f);
        }
    }
}

static uint64_t terrainQueueSize(::LevelRendererCamera const& camera) noexcept {
    uint64_t total = 0;
    for (auto const& row : camera.mTerrainChunkQueueSize) {
        for (auto size : row) total += size;
    }
    return total;
}

ExportRenderChunkSettleSnapshot sampleExportRenderChunkSettle(::IClientInstance* client, int dimensionId) noexcept {
    if (!client) return {};
    auto* lr = client->getLevelRenderer();
    if (!lr) return {};
    auto coord = lr->getRenderChunkCoordinator(DimensionType{dimensionId});
    if (!coord) return {};
    ExportRenderChunkSettleSnapshot snap{};
    snap.inFlight = coord->mVisibilityDirtyRenderChunkMap->size();
    if (auto const& cam = lr->mLevelRendererPlayer; cam) {
        if (cam->mViewAreaChanged) ++snap.inFlight;
        snap.chunkQueueSize        = cam->mChunkQueueSize;
        snap.terrainChunkQueueSize = terrainQueueSize(*cam);
        snap.cullPending           = cam->mForceCulling || cam->mRecullWhenNotBusy || cam->mViewAreaChanged;
    }
    for (auto const& [_, weak] : *coord->mRenderChunkSharedMap) {
        auto sp = weak.lock();
        if (!sp) continue;
        if (isChunkBuilding(*sp) || hasBuildingGeometry(*sp) || isVisibilityBuilding(*sp)) {
            ++snap.inFlight;
        }
        auto const& geo = currentChunkGeometry(*sp);
        if (geo && geo->mFlags->test(static_cast<std::size_t>(::RenderChunkGeometry::Bit::Built))) {
            ++snap.builtChunks;
        }
    }
    return snap;
}

size_t countInFlightRenderChunks(::IClientInstance* client, int dimensionId) noexcept {
    return sampleExportRenderChunkSettle(client, dimensionId).inFlight;
}

std::uint64_t getRenderChunkProgressCounter() noexcept {
    return gRenderChunkProgressCounter.load(std::memory_order_relaxed);
}

} // namespace playback::visuals
