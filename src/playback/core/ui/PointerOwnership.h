#pragma once

#include "playback/core/ui/AdaptiveLayoutSolver.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace playback::core::ui {

struct ViewportBounds {
    float left{};
    float top{};
    float right{};
    float bottom{};

    [[nodiscard]] constexpr bool empty() const noexcept { return right <= left || bottom <= top; }

    [[nodiscard]] constexpr bool contains(float x, float y) const noexcept {
        return !empty() && x >= left && x < right && y >= top && y < bottom;
    }
};

struct ViewportRegion {
    ViewportBounds viewport{};
    ViewportBounds exclusion{};

    void setViewport(float l, float t, float r, float b) noexcept {
        if (r <= l || b <= t) {
            viewport = {};
        } else {
            viewport = {l, t, r, b};
        }
    }

    void setExclusion(float l, float t, float r, float b) noexcept {
        if (r <= l || b <= t) {
            exclusion = {};
        } else {
            exclusion = {l, t, r, b};
        }
    }

    [[nodiscard]] constexpr bool contains(float x, float y) const noexcept {
        return viewport.contains(x, y) && !exclusion.contains(x, y);
    }
};

enum class MouseOwner : uint8_t {
    Inactive,
    UiReleased,
    GameCaptured,
};

[[nodiscard]] char const* mouseOwnerName(MouseOwner owner) noexcept;

struct MouseOwnershipInputs {
    bool inputActive{false};
    bool exportActive{false};
    bool focused{false};
    bool touchMode{false};
    bool mouseGrabbed{false};
    bool leftMouseDown{false};
    bool captureRequested{false};
    bool releaseRequested{false};
    bool thirdPersonOrbitMode{false};
    bool blockGameMouseInput{false};
    bool popupOpen{false};
    bool capturePointInViewport{false};
    bool nativeMenuOpen{false};
};

struct MouseOwnershipDecision {
    MouseOwner nextOwner{MouseOwner::Inactive};
    bool       releaseMouse{false};
    bool       grabMouse{false};
    bool       clearCaptureRequest{false};
    bool       clearReleaseRequest{false};
    bool       clearLeftMouseDown{false};
    bool       requestCaptureAttempt{false};
    bool       requestReleaseTransition{false};
};

[[nodiscard]] MouseOwnershipDecision
evaluateMouseOwnership(MouseOwner current, MouseOwnershipInputs const& in) noexcept;

enum class TouchPointerAction : uint8_t {
    Down,
    PointerDown,
    Move,
    Up,
    PointerUp,
    Cancel,
    Other,
};

[[nodiscard]] constexpr bool
overlayOwnsPointerDown(bool consumeAll, bool hitOverlay, bool inPassthroughExclusion) noexcept {
    return !inPassthroughExclusion && (consumeAll || hitOverlay);
}

class TouchPointerTracker {
public:
    void setOverlayHitRects(std::span<RectF const> rects, bool consumeAll);

    void setPassthroughExclusionRects(std::vector<RectF> rects);

    [[nodiscard]] std::vector<RectF> const& passthroughExclusionRects() const noexcept {
        return mPassthroughExclusionRects;
    }

    [[nodiscard]] bool isInPassthroughExclusion(float x, float y) const noexcept;

    [[nodiscard]] bool overlayConsumeAll() const noexcept { return mOverlayConsumeAll; }

    [[nodiscard]] bool hitTestOverlay(float x, float y) const noexcept;

    [[nodiscard]] bool routeTouch(TouchPointerAction action, int pointerId, float x, float y);

    [[nodiscard]] bool isCaptured(int pointerId) const noexcept;

    bool clearCaptured() noexcept;

    [[nodiscard]] std::size_t capturedCount() const noexcept { return mCapturedPointerIds.size(); }

private:
    void capturePointer(int pointerId);
    bool eraseCaptured(int pointerId) noexcept;

    std::vector<RectF> mOverlayHitRects;
    std::vector<RectF> mPassthroughExclusionRects;
    std::vector<int>   mCapturedPointerIds;
    bool               mOverlayConsumeAll{false};
};

} // namespace playback::core::ui
