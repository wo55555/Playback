#include "playback/core/ui/GestureRecognizer.h"

#include <algorithm>
#include <cmath>

namespace playback::core::ui {

void GestureRecognizer::reset() noexcept {
    mTouches.clear();
    mLongPressEligible      = false;
    mLongPressFired         = false;
    mSuppressSinglePointer  = false;
    mHadMultiTouchThisFrame = false;
    mHasPrevTwoFinger       = false;
    mPrevPinchDist          = 0.0f;
    mPrevCenterX            = 0.0f;
    mPrevCenterY            = 0.0f;
    mFramePinchScaleDelta   = 1.0f;
    mFramePanDeltaX         = 0.0f;
    mFramePanDeltaY         = 0.0f;
}

void GestureRecognizer::onTouchDown(int32_t id, float x, float y, uint64_t nowMs) noexcept {
    auto it = std::find_if(mTouches.begin(), mTouches.end(), [id](TrackedTouch const& t) { return t.id == id; });
    if (it != mTouches.end()) {
        it->x           = x;
        it->y           = y;
        it->startX      = x;
        it->startY      = y;
        it->maxDistSqPx = 0.0f;
        it->downMs      = nowMs;
    } else {
        mTouches.push_back(
            TrackedTouch{
                .id          = id,
                .x           = x,
                .y           = y,
                .startX      = x,
                .startY      = y,
                .maxDistSqPx = 0.0f,
                .downMs      = nowMs,
            }
        );
    }

    if (mTouches.size() == 1 && !mSuppressSinglePointer) {
        mLongPressEligible = true;
        mLongPressFired    = false;
    } else if (mTouches.size() >= 2) {
        mLongPressEligible      = false;
        mSuppressSinglePointer  = true;
        mHadMultiTouchThisFrame = true;
        if (mTouches.size() == 2) {
            beginTwoFingerBaseline();
        }
    }
}

void GestureRecognizer::onTouchMove(int32_t id, float x, float y, uint64_t /*nowMs*/) noexcept {
    auto it = std::find_if(mTouches.begin(), mTouches.end(), [id](TrackedTouch const& t) { return t.id == id; });
    if (it == mTouches.end()) {
        return;
    }

    it->x = x;
    it->y = y;

    float const dxStart = x - it->startX;
    float const dyStart = y - it->startY;
    it->maxDistSqPx     = std::max(it->maxDistSqPx, dxStart * dxStart + dyStart * dyStart);

    if (mTouches.size() >= 2 && (it == mTouches.begin() || it == mTouches.begin() + 1)) {
        TrackedTouch const& p0   = mTouches[0];
        TrackedTouch const& p1   = mTouches[1];
        float const         dx   = p1.x - p0.x;
        float const         dy   = p1.y - p0.y;
        float const         dist = std::sqrt(dx * dx + dy * dy);
        float const         cx   = 0.5f * (p0.x + p1.x);
        float const         cy   = 0.5f * (p0.y + p1.y);

        if (mHasPrevTwoFinger) {
            mFramePanDeltaX += (cx - mPrevCenterX);
            mFramePanDeltaY += (cy - mPrevCenterY);
            if (mPrevPinchDist > 1.0f && dist > 1.0f) {
                mFramePinchScaleDelta *= (dist / mPrevPinchDist);
            }
        } else {
            mHasPrevTwoFinger = true;
        }

        mPrevPinchDist = dist;
        mPrevCenterX   = cx;
        mPrevCenterY   = cy;
    }
}

void GestureRecognizer::onTouchUp(int32_t id, uint64_t /*nowMs*/) noexcept {
    auto it = std::find_if(mTouches.begin(), mTouches.end(), [id](TrackedTouch const& t) { return t.id == id; });
    if (it == mTouches.end()) {
        return;
    }

    mTouches.erase(it);

    if (mTouches.size() < 2) {
        mHasPrevTwoFinger = false;
    } else {
        beginTwoFingerBaseline();
    }

    if (mTouches.empty()) {
        mLongPressEligible     = false;
        mLongPressFired        = false;
        mSuppressSinglePointer = false;
    }
}

void GestureRecognizer::onTouchCancel() noexcept { reset(); }

GestureOutput GestureRecognizer::endFrame(uint64_t nowMs, float dpiScale) noexcept {
    float const   dp = dpiScale > 0.25f ? dpiScale : 1.0f;
    GestureOutput out{};

    if (mTouches.size() == 1 && mLongPressEligible && !mLongPressFired && !mSuppressSinglePointer) {
        TrackedTouch const& t      = mTouches[0];
        float const         slopPx = kLongPressSlopDp * dp;
        if (t.maxDistSqPx > slopPx * slopPx) {
            mLongPressEligible = false;
        } else if (nowMs >= t.downMs && (nowMs - t.downMs) >= kLongPressMs) {
            out.longPressTriggered = true;
            out.longPressX         = t.x;
            out.longPressY         = t.y;
            mLongPressFired        = true;
        }
    }

    if (mTouches.size() >= 2) {
        TrackedTouch const& p0    = mTouches[0];
        TrackedTouch const& p1    = mTouches[1];
        out.pinchActive           = true;
        out.pinchScaleDelta       = mFramePinchScaleDelta;
        out.pinchCenterX          = 0.5f * (p0.x + p1.x);
        out.pinchCenterY          = 0.5f * (p0.y + p1.y);
        out.twoFingerPanActive    = true;
        out.panDeltaX             = mFramePanDeltaX;
        out.panDeltaY             = mFramePanDeltaY;
        out.suppressSinglePointer = true;
    } else if (mSuppressSinglePointer || mHadMultiTouchThisFrame) {
        out.suppressSinglePointer = true;
    }

    mFramePinchScaleDelta   = 1.0f;
    mFramePanDeltaX         = 0.0f;
    mFramePanDeltaY         = 0.0f;
    mHadMultiTouchThisFrame = false;
    return out;
}

std::size_t GestureRecognizer::activeTouchCount() const noexcept { return mTouches.size(); }

bool GestureRecognizer::hasTouchInDirectionalZone(
    float surfaceW,
    float surfaceH,
    float topExclMinX,
    float topExclMinY,
    float topExclMaxX,
    float topExclMaxY
) const noexcept {
    if (surfaceW <= 0.0f || surfaceH <= 0.0f) {
        return false;
    }

    auto const inTopExcl = [&](float px, float py) noexcept {
        return topExclMaxX > topExclMinX && topExclMaxY > topExclMinY && px >= topExclMinX && px <= topExclMaxX
            && py >= topExclMinY && py <= topExclMaxY;
    };
    auto const inDirectionalZone = [&](float px, float py) noexcept {
        if (inTopExcl(px, py)) {
            return false;
        }
        bool const inLeft  = (px <= 0.36f * surfaceW && py >= 0.22f * surfaceH);
        bool const inRight = (px >= 0.70f * surfaceW && py >= 0.22f * surfaceH);
        return inLeft || inRight;
    };

    for (TrackedTouch const& t : mTouches) {
        if (inDirectionalZone(t.x, t.y) || inDirectionalZone(t.startX, t.startY)) {
            return true;
        }
    }
    return false;
}

void GestureRecognizer::beginTwoFingerBaseline() noexcept {
    if (mTouches.size() < 2) {
        mHasPrevTwoFinger = false;
        return;
    }
    TrackedTouch const& p0 = mTouches[0];
    TrackedTouch const& p1 = mTouches[1];
    float const         dx = p1.x - p0.x;
    float const         dy = p1.y - p0.y;
    mPrevPinchDist         = std::sqrt(dx * dx + dy * dy);
    mPrevCenterX           = 0.5f * (p0.x + p1.x);
    mPrevCenterY           = 0.5f * (p0.y + p1.y);
    mHasPrevTwoFinger      = true;
}

} // namespace playback::core::ui
