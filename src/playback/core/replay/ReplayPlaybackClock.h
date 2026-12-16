#pragma once

#include "playback/core/replay/ReplaySampleTime.h"

#include <atomic>
#include <chrono>
#include <optional>

namespace playback::core::replay {

// Wall-clock preview partial and client-tick accumulator copied from the PC replay session.
// Time is injected; the class never reads a clock. Atomics are read by the render thread.
class ReplayPlaybackClock {
public:
    using TimePoint = std::chrono::steady_clock::time_point;

    ReplayPlaybackClock() noexcept                             = default;
    ReplayPlaybackClock(ReplayPlaybackClock const&)            = delete;
    ReplayPlaybackClock& operator=(ReplayPlaybackClock const&) = delete;
    ReplayPlaybackClock(ReplayPlaybackClock&& other) noexcept;
    ReplayPlaybackClock& operator=(ReplayPlaybackClock&& other) noexcept;
    ~ReplayPlaybackClock() = default;

    [[nodiscard]] float effectiveSpeed() const noexcept;

    void setClipSpeedScale(float scale) noexcept;

    // Returns false when direction is zero. Otherwise steps the speed ladder and clears the accumulator.
    [[nodiscard]] bool adjustPlaybackSpeed(int direction) noexcept;

    // Returns false when speed is non-finite or already on the snapped ladder step.
    [[nodiscard]] bool setPlaybackSpeed(float speed) noexcept;

    void reset() noexcept;

    // Adds one client tick of speed and returns how many whole replay ticks that completes.
    [[nodiscard]] int accumulateClientTick() noexcept;

    // True when the next client tick's leftover plus speed reaches a whole replay tick.
    [[nodiscard]] bool nextClientTickWillAdvance() const noexcept;

    void resetAccumulator() noexcept;

    void markTickAdvanced(TimePoint now) noexcept;

    void freezePartial(float partial) noexcept;

    // Stores the partial the preview stopped at so resume continues from the same pose.
    void pause(TimePoint now) noexcept;

    // Backdates the tick start by the frozen fraction so the first resumed frame keeps the paused pose.
    void resume(TimePoint now) noexcept;

    [[nodiscard]] float previewPartialTick(TimePoint now) const noexcept;

    [[nodiscard]] static std::optional<ReplaySampleTime> cameraSample(int playhead, float partial) noexcept;

    // Pose history spans [appliedTick - 1, appliedTick], so entity sampling trails the camera by one tick.
    [[nodiscard]] static std::optional<ReplaySampleTime> entitySample(int appliedTick, float partial) noexcept;

    [[nodiscard]] float playbackSpeed() const noexcept { return mPlaybackSpeed.load(std::memory_order_relaxed); }
    [[nodiscard]] float clipSpeedScale() const noexcept { return mClipSpeedScale.load(std::memory_order_relaxed); }
    [[nodiscard]] float accumulator() const noexcept { return mTickAccumulator; }

private:
    std::atomic<float>     mPlaybackSpeed{1.0f};
    std::atomic<float>     mClipSpeedScale{1.0f};
    float                  mTickAccumulator{0.0f};
    std::atomic<TimePoint> mTickAdvancedAt{};
    std::atomic<float>     mFrozenPartial{-1.0f};
};

} // namespace playback::core::replay
