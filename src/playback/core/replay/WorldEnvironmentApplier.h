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

using EnvironmentSample = ports::WorldEnvironmentSample;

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
    [[nodiscard]] EnvironmentApplyInputs
    assemble(EnvironmentSample const& sample, std::optional<int> liveTime) const noexcept;

    ports::IWorldEnvironment& mSink;
    ReplayEnvironmentState    mState;
    ReplayEnvironmentObserver mObserver{mState};
    struct ConfirmedCache {
        using Weather = std::tuple<float, float, std::optional<float>>;

        std::mutex                        mutex;
        uint64_t                          worldGeneration{0}, worldSessionId{0};
        std::optional<int>                appliedLevelTime, pendingLevelTime;
        std::optional<Weather>            writtenWeather, pendingWeather;
        std::optional<bool>               daylightStopped, pendingDaylightStopped;
        std::optional<EnvironmentCommand> pendingWeatherCommitCmd;
        uint64_t                          timeRevision{0}, weatherRevision{0}, daylightRevision{0};
        bool                              supportsFogWrite{true};
        void                              clearWeather() noexcept;
        void                              clear() noexcept;
    };
    std::shared_ptr<ConfirmedCache> mConfirmed{std::make_shared<ConfirmedCache>()};
    void                            commitConfirmedWeather() noexcept;
};

} // namespace playback::core::replay
