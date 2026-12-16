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
    mTotalTicks          = std::max(0, totalTicks);
    mCurrentTick         = 0;
    mAppliedTick         = 0;
    mTickAccumulator     = 0.0f;
    mPreviewPartialTick  = 0.0f;
    mPlaybackSpeed       = 1.0f;
    mClipSpeedScale      = 1.0f;
    mPaused               = paused;
    mExportTimelineActive = false;
    mFreezeTrack.present  = false;
    mFreezeTrack.enabled = true;
    mFreezeTrack.locked  = false;
    mFreezeTrack.keysByTick.clear();
}

void ReplayClock::setTotalTicks(int totalTicks) noexcept {
    mTotalTicks       = std::max(0, totalTicks);
    int const maxTick = std::max(0, mTotalTicks - 1);
    mCurrentTick      = std::clamp(mCurrentTick, 0, maxTick);
    mAppliedTick      = std::clamp(mAppliedTick, 0, maxTick);
}

void ReplayClock::setPaused(bool paused) noexcept { mPaused = paused; }

bool ReplayClock::isPaused() const noexcept { return mPaused; }

void ReplayClock::seek(int tick) noexcept {
    int const maxTick   = std::max(0, mTotalTicks - 1);
    mCurrentTick        = std::clamp(tick, 0, maxTick);
    mTickAccumulator    = 0.0f;
    mPreviewPartialTick = 0.0f;
}

void ReplayClock::setCurrentAndAppliedTick(int tick) noexcept {
    int const maxTick   = std::max(0, mTotalTicks - 1);
    int const clamped   = std::clamp(tick, 0, maxTick);
    mCurrentTick        = clamped;
    mAppliedTick        = clamped;
    mTickAccumulator    = 0.0f;
    mPreviewPartialTick = 0.0f;
}

void ReplayClock::setAppliedTick(int tick) noexcept {
    int const maxTick = std::max(0, mTotalTicks - 1);
    mAppliedTick      = std::clamp(tick, 0, maxTick);
}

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
    int const maxTick = std::max(0, mTotalTicks - 1);
    int const clamped = std::clamp(playheadTick, 0, maxTick);
    if (mExportTimelineActive || !keyframe::hasActiveFreezeTrack(mFreezeTrack)) {
        return clamped;
    }
    auto const eval = keyframe::evaluateFreezeAt(mFreezeTrack, static_cast<long double>(clamped));
    if (!eval.frozen) {
        return clamped;
    }
    return static_cast<int>(std::clamp<int64_t>(static_cast<int64_t>(std::floor(eval.clientTick)), 0, maxTick));
}

void ReplayClock::setExportTimelineActive(bool active) noexcept { mExportTimelineActive = active; }

ReplayClock::FrameAdvance ReplayClock::advanceFrame(float dtSeconds, int maxStepsPerFrame) noexcept {
    FrameAdvance result{};
    if (mPaused || mTotalTicks <= 1 || maxStepsPerFrame <= 0) {
        result.partialTick = mPreviewPartialTick;
        return result;
    }

    float const clampedDt = std::isfinite(dtSeconds) ? std::clamp(dtSeconds, 0.0f, 0.25f) : 0.0f;
    if (clampedDt <= 0.0f) {
        result.partialTick = mPreviewPartialTick;
        return result;
    }

    float const effSpeed  = std::clamp(mPlaybackSpeed * mClipSpeedScale, 0.01f, 32.0f);
    mTickAccumulator     += clampedDt * 20.0f * effSpeed;

    bool const hasFreeze     = keyframe::hasActiveFreezeTrack(mFreezeTrack);
    int        playheadSteps = 0;

    while (mTickAccumulator >= 1.0f && playheadSteps < maxStepsPerFrame) {
        mTickAccumulator -= 1.0f;
        ++playheadSteps;

        int const nextTick = mCurrentTick + 1;
        if (nextTick >= mTotalTicks) {
            mCurrentTick        = std::max(0, mTotalTicks - 1);
            mPaused             = true;
            mTickAccumulator    = 0.0f;
            mPreviewPartialTick = 0.0f;
            result.reachedEnd   = true;
            result.partialTick  = 0.0f;
            return result;
        }

        mCurrentTick = nextTick;
        if (hasFreeze) {
            int const targetWorldTick = worldTargetTickForPlayhead(mCurrentTick);
            if (targetWorldTick == mAppliedTick) {
                // World stays frozen (no step).
            } else if (targetWorldTick == mAppliedTick + 1) {
                ++result.steps;
                mAppliedTick = targetWorldTick;
            } else {
                result.worldSeekTarget = targetWorldTick;
                mAppliedTick           = targetWorldTick;
                mPreviewPartialTick    = std::clamp(mTickAccumulator, 0.0f, 0.999f);
                result.partialTick     = mPreviewPartialTick;
                return result;
            }
        } else {
            ++result.steps;
            mAppliedTick = mCurrentTick;
        }
    }

    if (playheadSteps >= maxStepsPerFrame && mTickAccumulator > 1.0f) {
        mTickAccumulator = std::fmod(mTickAccumulator, 1.0f);
    }

    mPreviewPartialTick = std::clamp(mTickAccumulator, 0.0f, 0.999f);
    result.partialTick  = mPreviewPartialTick;
    return result;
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
