#pragma once

#include "playback/core/replay/ReplaySampleTime.h"

#include <atomic>
#include <chrono>
#include <cstdint>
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

    // Supply the change time during playback. Untimed changes apply from the current preview anchor.
    void setClipSpeedScale(float scale, TimePoint now = TimePoint::min()) noexcept;

    // A nonzero direction is handled even at a ladder limit. Only actual changes clear the accumulator.
    [[nodiscard]] bool adjustPlaybackSpeed(int direction, TimePoint now = TimePoint::min()) noexcept;

    // Returns false when speed is non-finite or already on the snapped ladder step.
    [[nodiscard]] bool setPlaybackSpeed(float speed, TimePoint now = TimePoint::min()) noexcept;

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

    // Continue from the frozen fraction at the current effective speed.
    void resume(TimePoint now) noexcept;

    struct PreviewProgress {
        float partial{};      // Existing one-tick alpha for committed poses.
        float cameraOffset{}; // Replay ticks past the playhead, including the client tick remainder.
    };

    [[nodiscard]] PreviewProgress previewProgress(TimePoint now) const noexcept;
    [[nodiscard]] float           previewPartialTick(TimePoint now) const noexcept;

    [[nodiscard]] static std::optional<ReplaySampleTime> cameraSample(int playhead, float partial) noexcept;

    // Pose history spans [appliedTick - 1, appliedTick], so entity sampling trails the camera by one tick.
    [[nodiscard]] static std::optional<ReplaySampleTime> entitySample(int appliedTick, float partial) noexcept;

    [[nodiscard]] float playbackSpeed() const noexcept { return mPlaybackSpeed.load(std::memory_order_relaxed); }
    [[nodiscard]] float clipSpeedScale() const noexcept { return mClipSpeedScale.load(std::memory_order_relaxed); }
    [[nodiscard]] float accumulator() const noexcept { return mTickAccumulator; }

private:
    struct PreviewAnchor {
        TimePoint       at{};
        PreviewProgress start{};
        float           speed{}; // Zero holds both samples, including before the first tick.
        float           cameraLimit{};

        [[nodiscard]] PreviewProgress sample(TimePoint now) const noexcept;
    };

    // An odd revision publishes the fraction to use while the writer changes the time and rate.
    struct alignas(8) PreviewStamp {
        std::uint32_t revision{};
        float         partial{};
    };

    static_assert(std::atomic<PreviewStamp>::is_always_lock_free);
    static_assert(std::atomic<TimePoint>::is_always_lock_free);
    static_assert(std::atomic<float>::is_always_lock_free);

    [[nodiscard]] PreviewAnchor readPreview() const noexcept;
    void                        publishPreview(PreviewAnchor anchor) noexcept;
    void                        startPreview(TimePoint now, PreviewProgress start) noexcept;
    void                        updatePreviewSpeed(TimePoint now) noexcept;

    std::atomic<float>        mPlaybackSpeed{1.0f};
    std::atomic<float>        mClipSpeedScale{1.0f};
    float                     mTickAccumulator{0.0f};
    std::atomic<PreviewStamp> mPreviewStamp{};
    std::atomic<TimePoint>    mPreviewAt{};
    std::atomic<float>        mPreviewSpeed{};
    std::atomic<float>        mCameraOffset{};
    std::atomic<float>        mCameraLimit{};
};

} // namespace playback::core::replay
