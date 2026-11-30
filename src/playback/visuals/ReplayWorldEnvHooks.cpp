#include "ReplayWorldEnvHooks.h"

#include "playback/Playback.h"

#include "ll/api/memory/Hook.h"
#include "ll/api/memory/Signature.h"
#include "ll/api/service/Bedrock.h"
#include "mc/client/game/ClientInstance.h"
#include "mc/client/gui/screens/ScreenContext.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/client/renderer/chunks/RenderChunkBuilder.h"
#include "mc/client/renderer/chunks/RenderChunkCoordinator.h"
#include "mc/client/renderer/chunks/RenderChunkGeometry.h"
#include "mc/client/renderer/chunks/RenderChunkInstanced.h"
#include "mc/client/renderer/chunks/RenderChunkShared.h"
#include "mc/client/renderer/game/LevelRenderer.h"
#include "mc/client/renderer/game/LevelRendererCamera.h"
#include "mc/client/renderer/game/LevelRendererPlayer.h"
#include "mc/common/SubClientId.h"
#include "mc/deps/core/math/Vec3.h"
#include "mc/deps/minecraft_renderer/objects/SkyRenderObject.h"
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
#include <new>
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

// Keeps overridden Weather rain, lightning, and fog levels pinned across vanilla Weather::tick updates.
LL_TYPE_INSTANCE_HOOK(
    WeatherTickHook,
    ll::memory::HookPriority::Normal,
    Weather,
    &Weather::tick,
    void
) {
    origin();
    if (!gActive.load(std::memory_order_acquire)) return;
    auto const mode = activeWeatherMode();
    if (mode == ReplayWeatherMode::Recorded) return;
    float const targetRain      = (mode == ReplayWeatherMode::Clear) ? 0.0f : 1.0f;
    float const targetLightning = (mode == ReplayWeatherMode::Thunder) ? 1.0f : 0.0f;
    this->mRainLevel            = targetRain;
    this->mOldRainLevel         = targetRain;
    this->mTargetRainLevel      = targetRain;
    this->mLightningLevel       = targetLightning;
    this->mOldLightningLevel    = targetLightning;
    this->mTargetLightningLevel = targetLightning;
    this->mFogLevel             = targetFogLevelForMode(mode);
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
    LevelRendererCameraDoRainUpdateHook,
    ll::memory::HookPriority::Normal,
    LevelRendererCamera,
    &LevelRendererCamera::doRainUpdate,
    ::LevelRendererCamera::RainState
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
            return origin();
        }
        return origin();
    }();
    if (active && isRainSuppressedMode(mode)) {
        state.mRainCount      = 0;
        state.mRainPosSamples = 0;
        state.mRainSplashParticles->clear();
        state.mSmokeParticles->clear();
    }
    return state;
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
            if (view.mWeatherState->mWeatherOcclusionTexture->mResourcePointerBlock) {
                view.mWeatherState->mWeatherSnowOcclusionTexture->mResourcePointerBlock =
                    view.mWeatherState->mWeatherOcclusionTexture->mResourcePointerBlock;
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
    return view;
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

void clearInstancedMeshDataBySig(::RenderChunkInstanced* instanced) {
    using ll::memory_literals::operator""_sig;
    using ClearMeshDataFn           = void (*)(::RenderChunkInstanced*);
    static ClearMeshDataFn const fn = reinterpret_cast<ClearMeshDataFn>(
        "56 48 83 EC 20 48 89 CE 48 8B 41 10 48 85 C0 74 ? 48 8B 48 28"_sig.resolve(true)
    );
    if (fn != nullptr && instanced != nullptr) {
        fn(instanced);
    }
}

[[nodiscard]] std::shared_ptr<::RenderChunkInstanced>
getRenderChunkInstancedAtSharedBySig(::LevelRendererCamera const& camera, ::SubChunkPos const& scPos) {
    using ll::memory_literals::operator""_sig;
    using GetRenderChunkInstancedAtSharedFn =
        std::shared_ptr<::RenderChunkInstanced>* (*)(::LevelRendererCamera const*,
                                                     std::shared_ptr<::RenderChunkInstanced>*,
                                                     ::SubChunkPos const&);
    static GetRenderChunkInstancedAtSharedFn const fn = reinterpret_cast<GetRenderChunkInstancedAtSharedFn>(
        "41 57 41 56 41 55 41 54 56 57 55 53 48 89 D0 4C 8B 89 E8 05 00 00"_sig.resolve(true)
    );
    if (fn == nullptr) return {};
    alignas(std::shared_ptr<::RenderChunkInstanced>) std::byte storage[sizeof(std::shared_ptr<::RenderChunkInstanced>)];
    auto* rawOut = reinterpret_cast<std::shared_ptr<::RenderChunkInstanced>*>(storage);
    fn(&camera, rawOut, scPos);
    auto*                                   constructed = std::launder(rawOut);
    std::shared_ptr<::RenderChunkInstanced> instanced   = std::move(*constructed);
    std::destroy_at(constructed);
    return instanced;
}

bool evictStaleInstancedIfSharedEmpty(::RenderChunkInstanced& instanced) {
    auto const& shared   = instanced.mRenderChunkShared;
    auto const& instGeom = instanced.mCurrentRenderChunkGeometry;
    if (!instGeom) return false;
    auto const* const sharedGeom = shared ? shared->mCurrentRenderChunkGeometry.get() : nullptr;
    if (sharedGeom == nullptr || !hasRenderableMesh(*sharedGeom)) {
        if (instGeom.get() != sharedGeom || !isGeometryEmpty(*instGeom)) {
            clearInstancedMeshDataBySig(&instanced);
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
        auto inst = getRenderChunkInstancedAtSharedBySig(*camera, scPos);
        if (!inst) continue;
        auto const& instGeom = inst->mCurrentRenderChunkGeometry;
        auto const& nextGeom = inst->mNextRenderChunkGeometry;
        if ((instGeom != nullptr && !isGeometryEmpty(*instGeom))
            || (nextGeom != nullptr && !isGeometryEmpty(*nextGeom))) {
            clearInstancedMeshDataBySig(inst.get());
        }
    }
}

LL_TYPE_INSTANCE_HOOK(
    RenderChunkGeometryEndRebuildHook,
    ll::memory::HookPriority::Normal,
    RenderChunkGeometry,
    &RenderChunkGeometry::endRebuild,
    void,
    ::RenderChunkBuilder&                                                    builder,
    ::mce::BufferResourceService&                                            bufferResourceService,
    ::RenderChunkVertexStreaming::RenderChunkVertexStreamPlanRegistry const& renderChunkVertexStreamPlanRegistry,
    bool                                                                     isBuilding,
    bool                                                                     alreadyHadGeometry,
    ::dragon::RenderMetadata const&                                          renderMetadata,
    bool                                                                     useSplitStream
) {
    bool const active   = gActive.load(std::memory_order_acquire);
    bool const preEmpty = active && isBuiltMeshEmptyOrInvalid(builder, isBuilding);
    origin(
        builder,
        bufferResourceService,
        renderChunkVertexStreamPlanRegistry,
        isBuilding,
        alreadyHadGeometry,
        renderMetadata,
        useSplitStream
    );
    if (active && isBuilding && (preEmpty || isGeometryEmpty(*this))) {
        this->reset();
        evictEmptySubChunkInstances(*this->mPosition);
    }
}

LL_TYPE_INSTANCE_HOOK(
    RenderChunkInstancedPromoteHook,
    ll::memory::HookPriority::Normal,
    RenderChunkInstanced,
    &RenderChunkInstanced::promoteSortedGeometry,
    void
) {
    origin();
    if (gActive.load(std::memory_order_acquire)) {
        evictStaleInstancedIfSharedEmpty(*this);
    }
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
            makeSlot<WeatherTickHook>("Weather::tick"),
            makeSlot<WeatherGetTopSnowBlockPosHook>("WeatherHelpers::getTopSnowBlockPos"),
            makeSlot<BlockSourceGetBiomeHook>("BlockSource::getBiome"),
            makeSlot<BiomeGetTemperatureHook>("Biome::getTemperature"),
            makeSlot<LevelRendererPlayerTickRainHook>("LevelRendererPlayer::$tickRain"),
            makeSlot<LevelRendererCameraDoRainUpdateHook>("LevelRendererCamera::doRainUpdate"),
            makeSlot<LevelRendererPlayerCreateViewHook>("LevelRendererPlayer::createViewRenderObject"),
            makeSlot<RenderChunkGeometryEndRebuildHook>("RenderChunkGeometry::endRebuild"),
            makeSlot<RenderChunkInstancedPromoteHook>("RenderChunkInstanced::promoteSortedGeometry"),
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

} // namespace playback::visuals
