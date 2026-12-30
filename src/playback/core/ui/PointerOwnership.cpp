#include "playback/core/ui/PointerOwnership.h"

#include <algorithm>

namespace playback::core::ui {

char const* mouseOwnerName(MouseOwner owner) noexcept {
    switch (owner) {
    case MouseOwner::Inactive:
        return "inactive";
    case MouseOwner::UiReleased:
        return "uiReleased";
    case MouseOwner::GameCaptured:
        return "gameCaptured";
    }
    return "unknown";
}

MouseOwnershipDecision evaluateMouseOwnership(MouseOwner current, MouseOwnershipInputs const& in) noexcept {
    MouseOwnershipDecision out{};

    if (!in.inputActive) {
        out.nextOwner           = MouseOwner::Inactive;
        out.clearCaptureRequest = true;
        out.clearReleaseRequest = true;
        out.clearLeftMouseDown  = true;
        return out;
    }

    if (in.exportActive) {
        out.nextOwner           = MouseOwner::UiReleased;
        out.releaseMouse        = in.mouseGrabbed;
        out.clearCaptureRequest = true;
        out.clearReleaseRequest = true;
        out.clearLeftMouseDown  = true;
        return out;
    }

    if (in.nativeMenuOpen) {
        out.nextOwner                = MouseOwner::UiReleased;
        out.releaseMouse             = in.mouseGrabbed;
        out.clearCaptureRequest      = true;
        out.clearReleaseRequest      = true;
        out.clearLeftMouseDown       = true;
        out.requestReleaseTransition = (current == MouseOwner::GameCaptured);
        return out;
    }

    MouseOwner owner            = current;
    bool       effectiveGrabbed = in.mouseGrabbed;
    bool       leftMouseDown    = in.leftMouseDown;
    bool       captureRequested = in.captureRequested;
    bool       releaseRequested = in.releaseRequested;

    if (owner == MouseOwner::Inactive) {
        owner                   = MouseOwner::UiReleased;
        out.clearReleaseRequest = true;
        releaseRequested        = false;
        if (effectiveGrabbed) {
            out.releaseMouse = true;
            effectiveGrabbed = false;
        }
    } else if (owner == MouseOwner::UiReleased && effectiveGrabbed) {
        out.releaseMouse = true;
        effectiveGrabbed = false;
    }

    if (!in.focused) {
        out.clearCaptureRequest = true;
        out.clearLeftMouseDown  = true;
        captureRequested        = false;
        leftMouseDown           = false;
    }

    if (in.touchMode) {
        out.clearCaptureRequest = true;
        captureRequested        = false;
    }

    if (!in.touchMode && owner == MouseOwner::UiReleased && in.focused && leftMouseDown) {
        out.clearCaptureRequest = true;
        if (captureRequested && !in.thirdPersonOrbitMode && !in.blockGameMouseInput && !in.popupOpen
            && in.capturePointInViewport) {
            out.clearReleaseRequest   = true;
            out.nextOwner             = MouseOwner::GameCaptured;
            out.grabMouse             = !effectiveGrabbed;
            out.requestCaptureAttempt = true;
            return out;
        }
    }

    if (owner == MouseOwner::GameCaptured) {
        out.clearReleaseRequest  = true;
        bool const shouldRelease = in.touchMode || releaseRequested || !leftMouseDown || !in.focused
                                || in.thirdPersonOrbitMode || in.blockGameMouseInput || in.popupOpen
                                || !effectiveGrabbed;
        if (shouldRelease) {
            out.nextOwner                = MouseOwner::UiReleased;
            out.releaseMouse             = out.releaseMouse || effectiveGrabbed;
            out.requestReleaseTransition = true;
            return out;
        }
    }

    out.nextOwner = owner;
    return out;
}

void TouchPointerTracker::setOverlayHitRects(std::span<RectF const> rects, bool consumeAll) {
    mOverlayHitRects.assign(rects.begin(), rects.end());
    mOverlayConsumeAll = consumeAll;
}

void TouchPointerTracker::setPassthroughExclusionRects(std::vector<RectF> rects) {
    mPassthroughExclusionRects = std::move(rects);
}

bool TouchPointerTracker::isInPassthroughExclusion(float x, float y) const noexcept {
    for (RectF const& rect : mPassthroughExclusionRects) {
        if (rect.contains(x, y)) {
            return true;
        }
    }
    return false;
}

bool TouchPointerTracker::hitTestOverlay(float x, float y) const noexcept {
    for (RectF const& rect : mOverlayHitRects) {
        if (rect.contains(x, y)) {
            return true;
        }
    }
    return false;
}

bool TouchPointerTracker::routeTouch(TouchPointerAction action, int pointerId, float x, float y) {
    switch (action) {
    case TouchPointerAction::Down:
    case TouchPointerAction::PointerDown: {
        bool const excluded   = isInPassthroughExclusion(x, y);
        bool const hitOverlay = !excluded && !mOverlayConsumeAll && hitTestOverlay(x, y);
        if (overlayOwnsPointerDown(mOverlayConsumeAll, hitOverlay, excluded)) {
            capturePointer(pointerId);
            return true;
        }
        (void)eraseCaptured(pointerId);
        return false;
    }
    case TouchPointerAction::Move:
        return isCaptured(pointerId);
    case TouchPointerAction::Up:
    case TouchPointerAction::PointerUp:
        return eraseCaptured(pointerId);
    case TouchPointerAction::Cancel:
        return clearCaptured();
    case TouchPointerAction::Other:
        return false;
    }
    return false;
}

bool TouchPointerTracker::isCaptured(int pointerId) const noexcept {
    return std::find(mCapturedPointerIds.begin(), mCapturedPointerIds.end(), pointerId) != mCapturedPointerIds.end();
}

bool TouchPointerTracker::clearCaptured() noexcept {
    bool const had = !mCapturedPointerIds.empty();
    mCapturedPointerIds.clear();
    return had;
}

void TouchPointerTracker::capturePointer(int pointerId) {
    if (!isCaptured(pointerId)) {
        mCapturedPointerIds.push_back(pointerId);
    }
}

bool TouchPointerTracker::eraseCaptured(int pointerId) noexcept {
    auto const it = std::find(mCapturedPointerIds.begin(), mCapturedPointerIds.end(), pointerId);
    if (it == mCapturedPointerIds.end()) {
        return false;
    }
    mCapturedPointerIds.erase(it);
    return true;
}

} // namespace playback::core::ui
