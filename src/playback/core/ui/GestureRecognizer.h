#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace playback::core::ui {

struct TouchPoint {
    int32_t id{};
    float   x{};
    float   y{};
};

struct GestureOutput {
    bool  longPressTriggered{false};
    bool  longPressPassthrough{false};
    float longPressX{0.0f};
    float longPressY{0.0f};
    bool  pinchActive{false};
    float pinchScaleDelta{1.0f};
    float pinchCenterX{0.0f};
    float pinchCenterY{0.0f};
    bool  twoFingerPanActive{false};
    float panDeltaX{0.0f};
    float panDeltaY{0.0f};
    bool  suppressSinglePointer{false};
    bool  passthroughTouchActive{false};
    bool  passthroughDirectionalActive{false};
};

[[nodiscard]] inline constexpr bool shouldTriggerViewportLongPress(
    GestureOutput const& gesture,
    bool                 itemHoveredOrActive,
    bool                 overlayPassthrough,
    bool                 anyPopupOpen,
    float                videoMinX,
    float                videoMinY,
    float                videoMaxX,
    float                videoMaxY
) noexcept {
    if (!gesture.longPressTriggered) {
        return false;
    }
    if (gesture.longPressX < videoMinX || gesture.longPressX > videoMaxX || gesture.longPressY < videoMinY
        || gesture.longPressY > videoMaxY) {
        return false;
    }
    return itemHoveredOrActive || (overlayPassthrough && gesture.longPressPassthrough && !anyPopupOpen);
}

class GestureRecognizer {
public:
    static constexpr uint64_t kLongPressMs     = 400;
    static constexpr float    kLongPressSlopDp = 8.0f;

    void reset() noexcept;

    void onTouchDown(int32_t id, float x, float y, uint64_t nowMs) noexcept;
    void onTouchMove(int32_t id, float x, float y, uint64_t nowMs) noexcept;
    void onTouchUp(int32_t id, uint64_t nowMs) noexcept;
    void onTouchCancel() noexcept;

    [[nodiscard]] GestureOutput endFrame(uint64_t nowMs, float dpiScale) noexcept;
    [[nodiscard]] std::size_t   activeTouchCount() const noexcept;
    [[nodiscard]] bool          hasTouchInDirectionalZone(
                 float surfaceW,
                 float surfaceH,
                 float topExclMinX,
                 float topExclMinY,
                 float topExclMaxX,
                 float topExclMaxY
             ) const noexcept;

private:
    struct TrackedTouch {
        int32_t  id{};
        float    x{};
        float    y{};
        float    startX{};
        float    startY{};
        float    maxDistSqPx{0.0f};
        uint64_t downMs{0};
    };

    void beginTwoFingerBaseline() noexcept;

    std::vector<TrackedTouch> mTouches;
    bool                      mLongPressEligible{false};
    bool                      mLongPressFired{false};
    bool                      mSuppressSinglePointer{false};
    bool                      mHadMultiTouchThisFrame{false};
    bool                      mHasPrevTwoFinger{false};
    float                     mPrevPinchDist{0.0f};
    float                     mPrevCenterX{0.0f};
    float                     mPrevCenterY{0.0f};
    float                     mFramePinchScaleDelta{1.0f};
    float                     mFramePanDeltaX{0.0f};
    float                     mFramePanDeltaY{0.0f};
};

} // namespace playback::core::ui
