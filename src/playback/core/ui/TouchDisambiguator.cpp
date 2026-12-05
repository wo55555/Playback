#include "playback/core/ui/TouchDisambiguator.h"

#include <cmath>

namespace playback::core::ui {

namespace {

[[nodiscard]] float sanitizeCoord(float value) noexcept { return std::isfinite(value) ? value : 0.0f; }

} // namespace

void TouchDisambiguator::reset() noexcept {
    mState              = TouchDisambiguationState::Idle;
    mStartX             = 0.0f;
    mStartY             = 0.0f;
    mPrevX              = 0.0f;
    mPrevY              = 0.0f;
    mCurrentX           = 0.0f;
    mCurrentY           = 0.0f;
    mDownMs             = 0;
    mInScrollableRegion = false;
    mHoldReady          = false;
}

TouchDisambiguationEvent TouchDisambiguator::onDown(
    float    x,
    float    y,
    uint64_t nowMs,
    bool     inScrollableRegion
) noexcept {
    float const sx      = sanitizeCoord(x);
    float const sy      = sanitizeCoord(y);
    mState              = TouchDisambiguationState::Pending;
    mStartX             = sx;
    mStartY             = sy;
    mPrevX              = sx;
    mPrevY              = sy;
    mCurrentX           = sx;
    mCurrentY           = sy;
    mDownMs             = nowMs;
    mInScrollableRegion = inScrollableRegion;
    mHoldReady          = false;
    return TouchDisambiguationEvent::None;
}

TouchDisambiguationEvent TouchDisambiguator::onMove(float x, float y, uint64_t nowMs, float dpiScale) noexcept {
    if (mState == TouchDisambiguationState::Idle) {
        return TouchDisambiguationEvent::None;
    }

    float const sx = sanitizeCoord(x);
    float const sy = sanitizeCoord(y);
    mPrevX         = mCurrentX;
    mPrevY         = mCurrentY;
    mCurrentX      = sx;
    mCurrentY      = sy;

    if (mState == TouchDisambiguationState::Scrolling) {
        return TouchDisambiguationEvent::ScrollMove;
    }
    if (mState == TouchDisambiguationState::HoldDragging) {
        return TouchDisambiguationEvent::HoldDragMove;
    }
    if (mState == TouchDisambiguationState::LongPressed) {
        return TouchDisambiguationEvent::None;
    }

    uint64_t const elapsed      = (nowMs >= mDownMs) ? (nowMs - mDownMs) : 0;
    float const    dp           = (std::isfinite(dpiScale) && dpiScale > 0.25f) ? dpiScale : 1.0f;
    float const    slopPx       = kDragSlopDp * dp;
    float const    dx           = sx - mStartX;
    float const    dy           = sy - mStartY;
    bool const     exceededSlop = (dx * dx + dy * dy) > (slopPx * slopPx);

    if (!exceededSlop) {
        if (elapsed >= kLongPressMs) {
            mState = TouchDisambiguationState::LongPressed;
            return TouchDisambiguationEvent::LongPress;
        }
        if (elapsed >= kHoldDragMs) {
            mHoldReady = true;
        }
        return TouchDisambiguationEvent::None;
    }

    if (mInScrollableRegion && !mHoldReady && elapsed < kHoldDragMs) {
        mState = TouchDisambiguationState::Scrolling;
        return TouchDisambiguationEvent::ScrollBegin;
    }

    mState = TouchDisambiguationState::HoldDragging;
    return TouchDisambiguationEvent::HoldDragBegin;
}

TouchDisambiguationEvent TouchDisambiguator::onUp(uint64_t /*nowMs*/) noexcept {
    if (mState == TouchDisambiguationState::Idle) {
        return TouchDisambiguationEvent::None;
    }

    TouchDisambiguationState const prev = mState;
    mState                              = TouchDisambiguationState::Idle;
    mHoldReady                          = false;

    if (prev == TouchDisambiguationState::Pending) {
        return TouchDisambiguationEvent::Tap;
    }
    return TouchDisambiguationEvent::Ended;
}

TouchDisambiguationEvent TouchDisambiguator::update(uint64_t nowMs) noexcept {
    if (mState != TouchDisambiguationState::Pending) {
        return TouchDisambiguationEvent::None;
    }

    uint64_t const elapsed = (nowMs >= mDownMs) ? (nowMs - mDownMs) : 0;
    if (elapsed >= kLongPressMs) {
        mState = TouchDisambiguationState::LongPressed;
        return TouchDisambiguationEvent::LongPress;
    }
    if (elapsed >= kHoldDragMs) {
        mHoldReady = true;
    }
    return TouchDisambiguationEvent::None;
}

} // namespace playback::core::ui
