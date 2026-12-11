#include "playback/core/replay/SeekFreezeController.h"

namespace playback::core::replay {

namespace {

[[nodiscard]] std::optional<SeekFreezeEndReason> freezeBlocker(SeekFreezeInputs const& inputs) noexcept {
    if (!inputs.replayActive || !inputs.joinedReplayWorld) return SeekFreezeEndReason::Inactive;
    // Export seeks run under the offline clock, which already decides when graphics update.
    if (inputs.exportActive) return SeekFreezeEndReason::Export;
    if (!inputs.seekPending) return SeekFreezeEndReason::SeekDone;
    // The native dimension loading screen needs graphics to advance.
    if (inputs.dimensionTransitionPending) return SeekFreezeEndReason::Dimension;
    // A native container/trade screen needs graphics/SceneStack to advance so it pops before entities are cleared.
    if (inputs.waitingForScreenClose) return SeekFreezeEndReason::ScreenClose;
    return std::nullopt;
}

} // namespace

std::string_view seekFreezeEndReasonName(SeekFreezeEndReason reason) noexcept {
    switch (reason) {
    case SeekFreezeEndReason::SeekDone:
        return "seekDone";
    case SeekFreezeEndReason::Dimension:
        return "dimension";
    case SeekFreezeEndReason::ScreenClose:
        return "screenClose";
    case SeekFreezeEndReason::Export:
        return "export";
    case SeekFreezeEndReason::Inactive:
        return "inactive";
    case SeekFreezeEndReason::Timeout:
        return "timeout";
    }
    return "unknown";
}

SeekFreezeController::SeekFreezeController(
    std::chrono::milliseconds maxFreezeDuration,
    uint32_t                  resumeGuardFrames
) noexcept
: mMaxFreezeDuration(maxFreezeDuration),
  mResumeGuardFrames(resumeGuardFrames),
  mFramesSinceResume(resumeGuardFrames) {}

SeekFreezeStepResult SeekFreezeController::evaluateGraphicsUpdate(
    SeekFreezeInputs const&               inputs,
    std::chrono::steady_clock::time_point now
) noexcept {
    auto const end = freezeBlocker(inputs);
    if (end == SeekFreezeEndReason::SeekDone || end == SeekFreezeEndReason::Inactive) mTimedOut = false;

    SeekFreezeStepResult result{};
    if (!end && !mTimedOut) {
        if (!mEpisode) {
            mEpisode = FreezeEpisode{now, 0};
            mFrozen.store(true, std::memory_order_release);
            result.beganFreeze = true;
        }
        if (now - mEpisode->startedAt < mMaxFreezeDuration) {
            ++mEpisode->skippedFrames;
            result.skipGraphicsUpdate = true;
            return result;
        }
        mTimedOut          = true;
        result.endedFreeze = endEpisode(SeekFreezeEndReason::Timeout, now);
    } else if (mEpisode) {
        result.endedFreeze = endEpisode(end.value_or(SeekFreezeEndReason::Timeout), now);
    }
    return result;
}

void SeekFreezeController::noteGraphicsUpdatePresented() noexcept {
    auto const resumed = mFramesSinceResume.load(std::memory_order_acquire);
    if (resumed < mResumeGuardFrames) mFramesSinceResume.store(resumed + 1, std::memory_order_release);
}

void SeekFreezeController::reset() noexcept {
    mEpisode.reset();
    mTimedOut = false;
    mFrozen.store(false, std::memory_order_release);
    mFramesSinceResume.store(mResumeGuardFrames, std::memory_order_release);
}

bool SeekFreezeController::isDisplayFrozen() const noexcept {
    return mFrozen.load(std::memory_order_acquire)
        || mFramesSinceResume.load(std::memory_order_acquire) < mResumeGuardFrames;
}

SeekFreezeEndSummary
SeekFreezeController::endEpisode(SeekFreezeEndReason reason, std::chrono::steady_clock::time_point now) noexcept {
    auto const           ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - mEpisode->startedAt).count();
    SeekFreezeEndSummary summary{
        .reason        = reason,
        .skippedFrames = mEpisode->skippedFrames,
        .durationMs    = ms,
    };
    mEpisode.reset();
    mFramesSinceResume.store(0, std::memory_order_release);
    mFrozen.store(false, std::memory_order_release);
    return summary;
}

} // namespace playback::core::replay
