#include "ReplayWorldEnvState.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>

namespace playback::visuals {

namespace {

std::atomic<bool>                 gActive{false};
std::atomic<bool>                 gRecordedTimeValid{false};
std::atomic<int>                  gRecordedTimeTicks{0};
std::atomic<bool>                 gDaylightCycleRunning{false};
std::atomic<float>                gPartialTick{0.0f};
std::atomic<bool>                 gTimeOverrideEnabled{false};
std::atomic<double>               gTimeOverrideTicks{0.0};
std::atomic<uint8_t>              gWeatherMode{static_cast<uint8_t>(ReplayWeatherMode::Recorded)};
std::atomic<bool>                 gSolidSkyHooksReady{false};
std::atomic<bool>                 gSolidSky{false};
std::atomic<uint32_t>             gSolidSkyColor{0x00FF00};
std::atomic<bool>                 gSolidSkyApplied{false};
std::atomic<uint8_t>              gSolidSkyReason{static_cast<uint8_t>(ReplaySkyInactiveReason::None)};
std::atomic<uint8_t>              gSolidSkyBlocker{static_cast<uint8_t>(ReplaySkyInactiveReason::None)};
std::atomic<SolidSkySupportProbe> gSolidSkySupportProbe{nullptr};

thread_local bool         tInTickRain        = false;
thread_local Biome const* tRainFallbackBiome = nullptr;

} // namespace

bool isReplayWorldEnvActive() noexcept { return gActive.load(std::memory_order_acquire); }

bool resolveReplayTimeOfDay(int& outWhole, float& outFrac) noexcept {
    if (!gActive.load(std::memory_order_acquire)) return false;

    if (gTimeOverrideEnabled.load(std::memory_order_acquire)) {
        double const val    = gTimeOverrideTicks.load(std::memory_order_relaxed);
        double const wholeD = std::floor(val);
        outFrac             = std::clamp(static_cast<float>(val - wholeD), 0.0f, 1.0f);
        outWhole            = static_cast<int>(((static_cast<int64_t>(wholeD) % 24000) + 24000) % 24000);
        return true;
    }

    if (gRecordedTimeValid.load(std::memory_order_acquire)) {
        outWhole = gRecordedTimeTicks.load(std::memory_order_relaxed);
        outFrac  = gDaylightCycleRunning.load(std::memory_order_acquire)
                     ? std::clamp(gPartialTick.load(std::memory_order_relaxed), 0.0f, 1.0f)
                     : 0.0f;
        return true;
    }

    return false;
}

ReplayWeatherMode activeWeatherMode() noexcept {
    return static_cast<ReplayWeatherMode>(gWeatherMode.load(std::memory_order_acquire));
}

bool isRainSuppressedMode(ReplayWeatherMode mode) noexcept {
    auto const levels = core::replay::resolveWeatherOverride(mode);
    return levels && levels->rainSuppressed;
}

float targetFogLevelForMode(ReplayWeatherMode mode) noexcept {
    auto const levels = core::replay::resolveWeatherOverride(mode);
    return levels ? levels->fog : 1.0f;
}

bool isInTickRain() noexcept { return tInTickRain; }

Biome const* rainFallbackBiome() noexcept { return tRainFallbackBiome; }

void setReplaySolidSkyHooksReady(bool ready) noexcept {
    gSolidSkyHooksReady.store(ready, std::memory_order_release);
    if (!ready) {
        gSolidSkyApplied.store(false, std::memory_order_release);
    }
}

bool areReplaySolidSkyHooksReady() noexcept { return gSolidSkyHooksReady.load(std::memory_order_acquire); }

bool isReplaySolidSkyEnabled() noexcept { return gSolidSky.load(std::memory_order_acquire); }

bool isReplaySolidSkyApplied() noexcept {
    return gSolidSkyHooksReady.load(std::memory_order_acquire) && gSolidSkyApplied.load(std::memory_order_acquire);
}

// bgfx packs clear colors as 0xRRGGBBAA.
uint32_t solidSkyClearRgba() noexcept {
    return ((gSolidSkyColor.load(std::memory_order_relaxed) & 0xFFFFFFu) << 8) | 0xFFu;
}

SolidSkyEvalResult evaluateReplaySolidSky(SolidSkyEvalInputs const& in) noexcept {
    SolidSkyEvalResult res{.apply = in.active && in.solidSkyEnabled};
    if (in.active && !in.rendererSupported) {
        res.reason = ReplaySkyInactiveReason::Renderer;
    } else if (in.active && (!in.hasDimension || in.dimensionId != 0 || in.isEndDimensionView)) {
        res.reason = ReplaySkyInactiveReason::Dimension;
    } else if (in.active && in.cameraUnderLiquid) {
        res.reason = ReplaySkyInactiveReason::UnderLiquid;
    }
    if (res.reason != ReplaySkyInactiveReason::None) res.apply = false;
    return res;
}

void recordReplaySolidSkyEvaluation(bool applied, ReplaySkyInactiveReason reason) noexcept {
    gSolidSkyBlocker.store(static_cast<uint8_t>(reason), std::memory_order_relaxed);
    gSolidSkyReason.store(static_cast<uint8_t>(reason), std::memory_order_relaxed);
    gSolidSkyApplied.store(applied, std::memory_order_release);
}

RainBiomeScope::RainBiomeScope(Biome const* fallback) noexcept
: prevInTickRain(tInTickRain),
  prevFallback(tRainFallbackBiome) {
    tInTickRain        = true;
    tRainFallbackBiome = fallback;
}

RainBiomeScope::~RainBiomeScope() noexcept {
    tInTickRain        = prevInTickRain;
    tRainFallbackBiome = prevFallback;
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
    gSolidSkyColor.store(color & 0xFFFFFFu, std::memory_order_relaxed);
    gSolidSky.store(enabled, std::memory_order_release);
    if (!enabled) gSolidSkyApplied.store(false, std::memory_order_release);
}

void setReplaySolidSkySupportProbe(SolidSkySupportProbe probe) noexcept {
    gSolidSkySupportProbe.store(probe, std::memory_order_release);
}

bool isReplaySolidSkyRendererSupported() noexcept {
    if (auto const probe = gSolidSkySupportProbe.load(std::memory_order_acquire)) {
        return probe();
    }
    return false;
}

ReplaySkyStatus getReplaySkyStatus() noexcept {
    ReplaySkyStatus status;
    status.solid  = gSolidSky.load(std::memory_order_acquire);
    status.color  = gSolidSkyColor.load(std::memory_order_relaxed);
    status.active = status.solid && isReplaySolidSkyApplied();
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

} // namespace playback::visuals
