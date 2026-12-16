#pragma once

#include "playback/core/replay/ReplayEnvironmentObserver.h"
#include "playback/core/replay/ReplayEnvironmentState.h"
#include "playback/ports/IWorldEnvironment.h"

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <tuple>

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
class WorldEnvironmentApplier {
public:
    explicit WorldEnvironmentApplier(ports::IWorldEnvironment& sink) noexcept;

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

    void                   reset() noexcept;
    void                   advanceWorldGeneration() noexcept;
    void                   invalidateAppliedTime() noexcept;
    void                   invalidateAppliedWeather() noexcept;
    void                   invalidateAppliedDaylight() noexcept;
    void                   invalidateAppliedCache() noexcept;
    [[nodiscard]] uint64_t worldGeneration() const noexcept;

    void setTimeOfDayOverride(std::optional<double> ticks) noexcept;
    void setWeatherOverride(ReplayWeatherMode mode) noexcept;

private:
    [[nodiscard]] EnvironmentApplyInputs assemble(EnvironmentSample const& sample) const noexcept;

    ports::IWorldEnvironment& mSink;
    ReplayEnvironmentState    mState;
    ReplayEnvironmentObserver mObserver{mState};
    struct ConfirmedCache {
        std::mutex                                     mutex;
        uint64_t                                       worldGeneration{0};
        std::optional<int>                             appliedLevelTime, pendingLevelTime;
        std::optional<std::tuple<float, float, float>> writtenWeather, pendingWeather;
        std::optional<bool>                            daylightStopped, pendingDaylightStopped;
        std::optional<EnvironmentCommand>              pendingWeatherCommitCmd;
        uint64_t                                       timeRevision{0}, weatherRevision{0}, daylightRevision{0};
        void                                           clear() noexcept;
    };
    std::shared_ptr<ConfirmedCache> mConfirmed{std::make_shared<ConfirmedCache>()};
    void                            commitConfirmedWeather() noexcept;
};

} // namespace playback::core::replay
