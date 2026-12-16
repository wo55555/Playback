#pragma once

#include "playback/visuals/ReplayWorldEnvHooks.h"

class Biome;
class Weather;

namespace playback::visuals {

[[nodiscard]] bool              isReplayWorldEnvActive() noexcept;
[[nodiscard]] bool              resolveReplayTimeOfDay(int& outWhole, float& outFrac) noexcept;
[[nodiscard]] ReplayWeatherMode activeWeatherMode() noexcept;
[[nodiscard]] bool              isRainSuppressedMode(ReplayWeatherMode mode) noexcept;
[[nodiscard]] float             targetFogLevelForMode(ReplayWeatherMode mode) noexcept;
void                            pinWeatherLevels(Weather& weather, ReplayWeatherMode mode) noexcept;

[[nodiscard]] bool         isInTickRain() noexcept;
[[nodiscard]] Biome const* rainFallbackBiome() noexcept;

using SolidSkySupportProbe = bool (*)() noexcept;
[[nodiscard]] bool isPcSolidSkyRendererSupported() noexcept;
struct SolidSkyEvalInputs {
    bool    active{false};
    bool    solidSkyEnabled{false};
    bool    rendererSupported{false};
    bool    hasDimension{false};
    int32_t dimensionId{0};
    bool    isEndDimensionView{false};
    bool    cameraUnderLiquid{false};
};

struct SolidSkyEvalResult {
    bool                    apply{false};
    ReplaySkyInactiveReason reason{ReplaySkyInactiveReason::None};
};

[[nodiscard]] SolidSkyEvalResult evaluateReplaySolidSky(SolidSkyEvalInputs const& in) noexcept;
void                             setReplaySolidSkySupportProbe(SolidSkySupportProbe probe) noexcept;

void                   setReplaySolidSkyHooksReady(bool ready) noexcept;
[[nodiscard]] bool     areReplaySolidSkyHooksReady() noexcept;
[[nodiscard]] bool     isReplaySolidSkyEnabled() noexcept;
[[nodiscard]] bool     isReplaySolidSkyApplied() noexcept;
[[nodiscard]] uint32_t solidSkyClearRgba() noexcept;
void                   recordReplaySolidSkyEvaluation(bool applied, ReplaySkyInactiveReason reason) noexcept;

struct RainBiomeScope {
    bool         prevInTickRain;
    Biome const* prevFallback;

    explicit RainBiomeScope(Biome const* fallback) noexcept;
    ~RainBiomeScope() noexcept;

    RainBiomeScope(RainBiomeScope const&)            = delete;
    RainBiomeScope& operator=(RainBiomeScope const&) = delete;
};

} // namespace playback::visuals
