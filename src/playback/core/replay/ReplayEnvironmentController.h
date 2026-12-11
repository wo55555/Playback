#pragma once

#include "playback/core/replay/ReplayEnvironmentObserver.h"
#include "playback/core/replay/ReplayEnvironmentState.h"
#include "playback/ports/IReplayEnvironmentSink.h"

#include <cstdint>
#include <optional>
#include <string_view>

namespace playback::core::replay {

// Platform facts sampled at the moment world time and weather are applied. No Level or Dimension.
struct EnvironmentSample {
    bool                 sessionActive{false};
    bool                 hasPlayer{false};
    bool                 hasWeather{false};
    bool                 paused{false};
    int                  seekTargetTick{-1};
    bool                 partialTickOverridePresent{false};
    float                partialTickOverride{0.0f};
    std::optional<float> entityPartialTick;
};

// Owns recorded environment state and turns an EnvironmentSample into sink writes.
// Callers still note packets and advance the recorded clock on state(); enforce is the apply.
class ReplayEnvironmentController {
public:
    explicit ReplayEnvironmentController(ports::IReplayEnvironmentSink& sink) noexcept;

    [[nodiscard]] ReplayEnvironmentState&       state() noexcept;
    [[nodiscard]] ReplayEnvironmentState const& state() const noexcept;

    [[nodiscard]] ObserveResult observe(
        uint16_t         packetId,
        std::string_view payload,
        bool             processingSnapshot      = false,
        bool             chunkInjectionPending   = false,
        bool             timelineChunksStreaming = false
    );

    void enforce(EnvironmentSample const& sample) noexcept;

    void reset() noexcept;

    void setTimeOfDayOverride(std::optional<double> ticks) noexcept;
    void setWeatherOverride(ReplayWeatherMode mode) noexcept;

private:
    [[nodiscard]] EnvironmentApplyInputs assemble(EnvironmentSample const& sample) const noexcept;

    ports::IReplayEnvironmentSink& mSink;
    ReplayEnvironmentState         mState;
    ReplayEnvironmentObserver      mObserver{mState};
    // Last level time written. Stands in for currentLevelTime when the sink cannot read the clock,
    // and skips a second applyLevelTime of the same value (Android has no live read).
    std::optional<int> mLastAppliedLevelTime;
    // Last rain/lightning/fog triple written. Skips a second writeWeather of the same triple when
    // the sink cannot read the clock (Android pinWeather). A live read republishes every enforce.
    std::optional<std::tuple<float, float, float>> mLastWrittenWeather;
    // Last stopped flag passed to setDaylightCycleStopped. nullopt until a time is published.
    // PC's sink no-ops the call; Android skips it when the flag is unchanged.
    std::optional<bool> mLastDaylightStopped;
};

} // namespace playback::core::replay
