#include "playback/core/replay/ReplayClock.h"

#include "playback/core/replay/ReplayPlaybackClock.h"
#include "playback/keyframe/FreezeTimelineEvaluator.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace playback::core::replay {

namespace {

[[nodiscard]] size_t nearestSpeedIndex(float speed) noexcept {
    float const clamped = std::clamp(speed, PlaybackSpeeds.front(), PlaybackSpeeds.back());
    size_t      nearest = 0;
    for (size_t i = 1; i < PlaybackSpeeds.size(); ++i) {
        if (std::abs(PlaybackSpeeds[i] - clamped) < std::abs(PlaybackSpeeds[nearest] - clamped)) {
            nearest = i;
        }
    }
    return nearest;
}

} // namespace

float ReplayClock::snapPlaybackSpeed(float speed) noexcept {
    if (!std::isfinite(speed)) {
        return 1.0f;
    }
    return PlaybackSpeeds[nearestSpeedIndex(speed)];
}

float ReplayClock::stepPlaybackSpeed(float currentSpeed, int direction) noexcept {
    float const snapped = snapPlaybackSpeed(currentSpeed);
    if (direction == 0) {
        return snapped;
    }
    size_t const nearest = nearestSpeedIndex(snapped);
    int const    delta   = direction < 0 ? -1 : 1;
    int const    next = std::clamp(static_cast<int>(nearest) + delta, 0, static_cast<int>(PlaybackSpeeds.size()) - 1);
    return PlaybackSpeeds[static_cast<size_t>(next)];
}

void ReplayClock::reset(int totalTicks, bool paused) noexcept {
    mTotalTicks           = std::max(0, totalTicks);
    mCurrentTick          = 0;
    mAppliedTick          = 0;
    mTickAccumulator      = 0.0f;
    mPreviewPartialTick   = 0.0f;
    mPlaybackSpeed        = 1.0f;
    mClipSpeedScale       = 1.0f;
    mPaused               = paused;
    mExportTimelineActive = false;
    mFreezeTrack.present  = false;
    mFreezeTrack.enabled  = true;
    mFreezeTrack.locked   = false;
    mFreezeTrack.keysByTick.clear();
}

void ReplayClock::setTotalTicks(int totalTicks) noexcept {
    mTotalTicks  = std::max(0, totalTicks);
    mCurrentTick = std::clamp(mCurrentTick, 0, mTotalTicks);
    mAppliedTick = std::clamp(mAppliedTick, 0, mTotalTicks);
}

void ReplayClock::setPaused(bool paused) noexcept { mPaused = paused; }

bool ReplayClock::isPaused() const noexcept { return mPaused; }

void ReplayClock::seek(int tick) noexcept {
    mCurrentTick        = std::clamp(tick, 0, mTotalTicks);
    mTickAccumulator    = 0.0f;
    mPreviewPartialTick = 0.0f;
}

void ReplayClock::setCurrentAndAppliedTick(int tick) noexcept {
    seek(tick);
    mAppliedTick = mCurrentTick;
}

void ReplayClock::setAppliedTick(int tick) noexcept { mAppliedTick = std::clamp(tick, 0, mTotalTicks); }

int ReplayClock::currentTick() const noexcept { return mCurrentTick; }

int ReplayClock::appliedTick() const noexcept { return mAppliedTick; }

int ReplayClock::totalTicks() const noexcept { return mTotalTicks; }

float ReplayClock::previewPartialTick() const noexcept { return mPreviewPartialTick; }

float ReplayClock::playbackSpeed() const noexcept { return mPlaybackSpeed; }

void ReplayClock::adjustPlaybackSpeed(int direction) noexcept {
    mPlaybackSpeed = stepPlaybackSpeed(mPlaybackSpeed, direction);
}

void ReplayClock::setPlaybackSpeed(float speed) noexcept {
    if (!std::isfinite(speed)) {
        return;
    }
    mPlaybackSpeed = snapPlaybackSpeed(speed);
}

void ReplayClock::setClipSpeedScale(float scale) noexcept {
    if (!std::isfinite(scale) || scale <= 0.0f) {
        mClipSpeedScale = 1.0f;
        return;
    }
    mClipSpeedScale = std::clamp(scale, 0.01f, 32.0f);
}

void ReplayClock::setFreezeTrack(state::editing::model::FreezeTrack const& track) { mFreezeTrack = track; }

state::editing::model::FreezeTrack const& ReplayClock::freezeTrack() const noexcept { return mFreezeTrack; }

int ReplayClock::worldTargetTickForPlayhead(int playheadTick) const noexcept {
    int const clamped = std::clamp(playheadTick, 0, mTotalTicks);
    if (mExportTimelineActive || !keyframe::hasActiveFreezeTrack(mFreezeTrack)) {
        return clamped;
    }
    auto const eval = keyframe::evaluateFreezeAt(mFreezeTrack, static_cast<long double>(clamped));
    if (!eval.frozen) {
        return clamped;
    }
    return static_cast<int>(std::clamp<int64_t>(static_cast<int64_t>(std::floor(eval.clientTick)), 0, mTotalTicks));
}

void ReplayClock::setExportTimelineActive(bool active) noexcept { mExportTimelineActive = active; }

ReplayClock::FrameSimulation
ReplayClock::simulateFrameAdvance(float dtSeconds, int maxStepsPerFrame, int worldBudget) const noexcept {
    FrameSimulation frame{{}, mCurrentTick, mAppliedTick, mTickAccumulator};
    auto&           plan      = frame.plan;
    float const     clampedDt = std::isfinite(dtSeconds) ? std::clamp(dtSeconds, 0.0f, 0.25f) : 0.0f;
    if (mPaused || mTotalTicks <= 0 || maxStepsPerFrame <= 0 || clampedDt <= 0.0f) {
        plan.partialTick = mPreviewPartialTick;
        return frame;
    }

    float const effSpeed   = std::clamp(mPlaybackSpeed * mClipSpeedScale, 0.01f, 32.0f);
    bool const  hasFreeze  = !mExportTimelineActive && keyframe::hasActiveFreezeTrack(mFreezeTrack);
    frame.accumulator     += clampedDt * 20.0f * effSpeed;

    while (frame.accumulator >= 1.0f && plan.playheadSteps < maxStepsPerFrame) {
        if (frame.currentTick >= mTotalTicks) {
            frame.currentTick = mTotalTicks;
            plan.reachedEnd   = true;
            break;
        }

        int const nextTick   = frame.currentTick + 1;
        int const worldDelta = hasFreeze ? worldTargetTickForPlayhead(nextTick) - frame.appliedTick : 1;
        if (worldDelta == 1) {
            if (plan.worldSteps >= worldBudget) {
                // Discard deferred time before moving either cursor past an uncommitted step.
                frame.accumulator = 0.0f;
                break;
            }
            ++plan.worldSteps;
            if (frame.appliedTick < mTotalTicks) ++frame.appliedTick;
        } else if (worldDelta != 0) {
            // A seek only changes the applied cursor once the caller lands it.
            plan.worldSeekTarget = frame.appliedTick + worldDelta;
        }

        ++plan.playheadSteps;
        frame.currentTick  = nextTick;
        frame.accumulator -= 1.0f;
        plan.reachedEnd    = nextTick == mTotalTicks;
        if (plan.reachedEnd || plan.worldSeekTarget) break;
    }

    if (plan.reachedEnd) {
        frame.accumulator = 0.0f;
    } else if (!plan.worldSeekTarget && plan.playheadSteps >= maxStepsPerFrame && frame.accumulator > 1.0f) {
        frame.accumulator = std::fmod(frame.accumulator, 1.0f);
    }
    plan.partialTick = std::clamp(frame.accumulator, 0.0f, 0.999f);
    return frame;
}

ReplayClock::FrameStepPlan ReplayClock::planFrameAdvance(float dtSeconds, int maxStepsPerFrame) const noexcept {
    return simulateFrameAdvance(dtSeconds, maxStepsPerFrame, maxStepsPerFrame).plan;
}

ReplayClock::FrameAdvance ReplayClock::commitFrameAdvance(
    float dtSeconds,
    int   maxStepsPerFrame,
    int   committedWorldSteps,
    bool  dispatchReachedEnd
) noexcept {
    auto const  frame      = simulateFrameAdvance(dtSeconds, maxStepsPerFrame, committedWorldSteps);
    auto const& plan       = frame.plan;
    bool const  reachedEnd = plan.reachedEnd || dispatchReachedEnd;
    mCurrentTick           = frame.currentTick;
    mAppliedTick           = frame.appliedTick;
    mTickAccumulator       = reachedEnd ? 0.0f : frame.accumulator;
    mPreviewPartialTick    = reachedEnd ? 0.0f : plan.partialTick;
    if (reachedEnd) mPaused = true;
    return {plan.worldSteps, reachedEnd, plan.worldSeekTarget, mPreviewPartialTick};
}

ReplayClock::FrameAdvance ReplayClock::advanceFrame(float dtSeconds, int maxStepsPerFrame) noexcept {
    auto const plan = planFrameAdvance(dtSeconds, maxStepsPerFrame);
    return commitFrameAdvance(dtSeconds, maxStepsPerFrame, plan.worldSteps);
}

std::optional<ReplaySampleTime> ReplayClock::entityRenderSampleTime(bool sessionActive) const noexcept {
    if (!sessionActive) {
        return std::nullopt;
    }

    // ReplaySession.cpp:920 reads mCurrentTick, not the freeze-advanced applied tick.
    // Export timelines skip the freeze track and sample that tick minus one.
    auto const appliedTick = std::max(0, mCurrentTick);
    if (appliedTick == 0) {
        return std::nullopt;
    }
    float const partial = mPreviewPartialTick;
    if (!mExportTimelineActive && keyframe::hasActiveFreezeTrack(mFreezeTrack)) {
        long double const playhead =
            static_cast<long double>(std::max(0, mCurrentTick)) + static_cast<long double>(partial);
        auto const eval = keyframe::evaluateFreezeAt(mFreezeTrack, playhead);
        if (eval.frozen) {
            long double const entityTime = eval.clientTick - 1.0L;
            if (entityTime < 0.0L) {
                return std::nullopt;
            }
            auto const whole = static_cast<int64_t>(std::floor(entityTime));
            auto const frac  = static_cast<float>(entityTime - static_cast<long double>(whole));
            return ReplaySampleTime::fromPreview(whole, frac);
        }
    }
    return ReplayPlaybackClock::entitySample(appliedTick, partial);
}

std::optional<ReplaySampleTime> ReplayClock::cameraRenderSampleTime(bool sessionActive) const noexcept {
    if (!sessionActive) {
        return std::nullopt;
    }

    // ReplaySession.cpp:909-914. Camera samples the playhead plus the same partial, including tick 0.
    return ReplayPlaybackClock::cameraSample(std::max(0, mCurrentTick), mPreviewPartialTick);
}

} // namespace playback::core::replay
