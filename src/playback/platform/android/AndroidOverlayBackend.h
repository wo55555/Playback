#pragma once

#include "playback/core/ui/GestureRecognizer.h"
#include "playback/ports/OverlayBackend.h"

#include <atomic>
#include <cstdint>
#include <mutex>

namespace playback::platform::android {

class AndroidOverlayBackend final : public ports::IOverlayBackend {
public:
    AndroidOverlayBackend() = default;
    ~AndroidOverlayBackend() override = default;

    void onSurfaceLost() override;
    void onSurfaceRecreated() override;

    [[nodiscard]] ports::DisplayMetrics displayMetrics() const override;

    void setCursorVisible(bool visible) override;
    void setCursorShape(ports::CursorShape shape) override;
    void setSoftKeyboardVisible(bool visible) override;
    void requestFrameCapture() override;

    void updateDisplayMetrics(ports::DisplayMetrics const& metrics);

    void onTouchDown(int32_t pointerId, float x, float y, uint64_t nowMs);
    void onTouchMove(int32_t pointerId, float x, float y, uint64_t nowMs);
    void onTouchUp(int32_t pointerId, uint64_t nowMs);
    void onTouchCancel();
    void onKeyEvent(uint64_t nowMs);
    void onMouseEvent(float dxDp, float dyDp, bool buttonOrWheel, uint64_t nowMs);

    [[nodiscard]] core::ui::GestureOutput consumeGestureOutput(uint64_t nowMs);

    [[nodiscard]] bool isSurfaceReady() const noexcept;
    [[nodiscard]] bool isSoftKeyboardVisible() const noexcept;
    [[nodiscard]] bool consumeFrameCaptureRequest() noexcept;

private:
    mutable std::mutex          mMutex;
    ports::DisplayMetrics       mDisplayMetrics{};
    std::atomic<bool>           mSurfaceReady{false};
    std::atomic<bool>           mSoftKeyboardVisible{false};
    std::atomic<bool>           mFrameCaptureRequested{false};
    core::ui::GestureRecognizer mGestureRecognizer;
};

} // namespace playback::platform::android
