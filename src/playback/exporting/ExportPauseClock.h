#pragma once

#include <algorithm>
#include <chrono>
#include <optional>

namespace playback::exporting {

// Wall time of an export with its paused spans left out, so elapsed time, speed and the estimate ignore pauses.
class ExportPauseClock {
public:
    using Clock     = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;
    using Duration  = Clock::duration;

    explicit ExportPauseClock(TimePoint startedAt = {}) noexcept : mStartedAt(startedAt) {}

    void reset(TimePoint now) noexcept {
        mStartedAt   = now;
        mPausedTotal = {};
        mPausedAt.reset();
    }

    // Repeating the current state is a no-op, so callers can mirror the export state every frame.
    void setPaused(bool paused, TimePoint now) noexcept {
        if (paused == isPaused()) return;
        if (paused) {
            mPausedAt = now;
            return;
        }
        mPausedTotal += std::max(now - *mPausedAt, Duration::zero());
        mPausedAt.reset();
    }

    [[nodiscard]] bool isPaused() const noexcept { return mPausedAt.has_value(); }

    // Stands still while paused.
    [[nodiscard]] Duration activeElapsed(TimePoint now) const noexcept {
        TimePoint const end = mPausedAt ? *mPausedAt : now;
        return std::max(end - mStartedAt - mPausedTotal, Duration::zero());
    }

private:
    TimePoint                mStartedAt{};
    Duration                 mPausedTotal{};
    std::optional<TimePoint> mPausedAt;
};

} // namespace playback::exporting
