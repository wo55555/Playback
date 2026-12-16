#pragma once

#include "playback/core/replay/ReplayDimensionState.h"
#include "playback/ports/IGameRuntime.h"

namespace playback::core::replay {

enum class DimensionEnsureOutcome : uint8_t { Ready, Pending, Failed };
enum class DimensionPollOutcome : uint8_t { Idle, Pending, Completed, Failed };

class ReplayDimensionCoordinator {
public:
    using Clock     = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;

    struct Config {
        std::chrono::milliseconds timeout{30000};
        std::chrono::milliseconds ackFallbackDelay{1000};
        std::chrono::milliseconds ackRetryInterval{1000};
        int                       settleUpdates{2};
    };

    explicit ReplayDimensionCoordinator(ports::IDimensionRuntime& runtime)
    : ReplayDimensionCoordinator(runtime, Config{}) {}
    ReplayDimensionCoordinator(ports::IDimensionRuntime& runtime, Config config) : mRuntime(runtime), mConfig(config) {}
    ~ReplayDimensionCoordinator() { cancel(); }

    [[nodiscard]] DimensionEnsureOutcome ensure(
        int32_t                        targetDimensionId,
        std::optional<ports::LivePose> targetPose,
        bool                           relocateWithinDimension,
        TimePoint                      now,
        std::function<bool()>          beforeDispatch = {}
    );
    [[nodiscard]] DimensionPollOutcome poll(TimePoint now);
    void cancel() noexcept;
    void reset() noexcept;

    [[nodiscard]] bool isPending() const noexcept { return mTracker.isPending(); }
    [[nodiscard]] std::optional<int32_t> pendingDimensionId() const noexcept { return mTracker.pendingDimensionId(); }
    [[nodiscard]] uint64_t lastCompletedGeneration() const noexcept { return mTracker.completedGeneration(); }
    [[nodiscard]] int32_t lastCompletedDimensionId() const noexcept { return mLastCompletedDimensionId; }
    [[nodiscard]] std::string const& lastFailureReason() const noexcept { return mLastFailureReason; }
    [[nodiscard]] ReplayDimensionTransitionTracker& tracker() noexcept { return mTracker; }
    [[nodiscard]] ReplayDimensionTransitionTracker const& tracker() const noexcept { return mTracker; }

private:
    void clearDispatch() noexcept;

    ports::IDimensionRuntime&          mRuntime;
    Config                             mConfig;
    ReplayDimensionTransitionTracker   mTracker;
    std::shared_ptr<std::atomic<bool>> mCancelFlag;
    std::optional<TimePoint>           mLastAckAttempt;
    bool                               mAckFallbackSent{false};
    int32_t                            mLastCompletedDimensionId{-1};
    std::string                        mLastFailureReason;
};

} // namespace playback::core::replay
