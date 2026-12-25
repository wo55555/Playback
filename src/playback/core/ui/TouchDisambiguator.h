#pragma once

#include <cstdint>

namespace playback::core::ui {

enum class TouchDisambiguationState : uint8_t {
    Idle,
    Pending,
    Scrolling,
    HoldDragging,
    LongPressed,
};

enum class TouchDisambiguationEvent : uint8_t {
    None,
    Tap,
    ScrollBegin,
    ScrollMove,
    HoldDragBegin,
    HoldDragMove,
    LongPress,
    Ended,
};

class TouchDisambiguator {
public:
    static constexpr uint64_t kHoldDragMs  = 140;
    static constexpr uint64_t kLongPressMs = 400;
    static constexpr float    kDragSlopDp  = 8.0f;

    void reset() noexcept;

    [[nodiscard]] TouchDisambiguationEvent onDown(float x, float y, uint64_t nowMs, bool inScrollableRegion) noexcept;
    [[nodiscard]] TouchDisambiguationEvent onMove(float x, float y, uint64_t nowMs, float dpiScale) noexcept;
    [[nodiscard]] TouchDisambiguationEvent onUp(uint64_t nowMs) noexcept;
    [[nodiscard]] TouchDisambiguationEvent update(uint64_t nowMs) noexcept;

    [[nodiscard]] TouchDisambiguationState state() const noexcept { return mState; }
    [[nodiscard]] float                    startX() const noexcept { return mStartX; }
    [[nodiscard]] float                    startY() const noexcept { return mStartY; }
    [[nodiscard]] float                    currentX() const noexcept { return mCurrentX; }
    [[nodiscard]] float                    currentY() const noexcept { return mCurrentY; }
    [[nodiscard]] float                    deltaX() const noexcept { return mCurrentX - mPrevX; }
    [[nodiscard]] float                    deltaY() const noexcept { return mCurrentY - mPrevY; }
    [[nodiscard]] float                    totalDeltaX() const noexcept { return mCurrentX - mStartX; }
    [[nodiscard]] float                    totalDeltaY() const noexcept { return mCurrentY - mStartY; }

private:
    TouchDisambiguationState mState{TouchDisambiguationState::Idle};
    float                    mStartX{0.0f};
    float                    mStartY{0.0f};
    float                    mPrevX{0.0f};
    float                    mPrevY{0.0f};
    float                    mCurrentX{0.0f};
    float                    mCurrentY{0.0f};
    uint64_t                 mDownMs{0};
    bool                     mInScrollableRegion{false};
    bool                     mHoldReady{false};
};

} // namespace playback::core::ui
