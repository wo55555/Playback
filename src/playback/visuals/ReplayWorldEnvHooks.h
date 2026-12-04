#pragma once

#include <cstdint>
#include <optional>

namespace playback::visuals {

enum class ReplayWeatherMode : uint8_t {
    Recorded = 0,
    Clear    = 1,
    Overcast = 2,
    Rain     = 3,
    Snow     = 4,
    Thunder  = 5,
};

enum class ReplaySkyInactiveReason : uint8_t {
    None        = 0,
    UnderLiquid = 1,
    Dimension   = 2,
    Renderer    = 3,
};

struct ReplaySkyStatus {
    bool                    solid{false};
    uint32_t                color{0x00FF00};
    bool                    active{false};
    ReplaySkyInactiveReason reason{ReplaySkyInactiveReason::None};
};

bool hookReplayWorldEnv(bool enable);
void setReplayWorldEnvActive(bool active) noexcept;
void setReplayWorldTimeState(int recordedTimeTicks, bool daylightCycleRunning, float partialTick) noexcept;
void setReplayWorldTimeOverride(std::optional<double> overrideTimeTicks) noexcept;
void setReplayWeatherOverride(ReplayWeatherMode mode) noexcept;
[[nodiscard]] ReplayWeatherMode getReplayWeatherOverride() noexcept;
// color is 0xRRGGBB.
void setReplaySolidSky(bool enabled, uint32_t color) noexcept;
// Solid sky only replaces the vanilla renderer's sky; Vibrant Visuals and ray tracing are left alone.
[[nodiscard]] bool            isReplaySolidSkyRendererSupported() noexcept;
[[nodiscard]] ReplaySkyStatus getReplaySkyStatus() noexcept;
// Why the solid sky would be inactive for the last rendered view, whether or not it is currently enabled.
[[nodiscard]] ReplaySkyInactiveReason getReplaySolidSkyBlocker() noexcept;

} // namespace playback::visuals
