#pragma once

#include <cstdint>

namespace playback::ports {

struct DisplayMetrics {
    uint32_t width{};
    uint32_t height{};
    float    dpiScale{1.0f};
    float    safeInsetLeft{0.0f};
    float    safeInsetTop{0.0f};
    float    safeInsetRight{0.0f};
    float    safeInsetBottom{0.0f};
};

enum class CursorShape : uint8_t {
    Arrow,
    TextInput,
    ResizeAll,
    ResizeNS,
    ResizeEW,
    ResizeNESW,
    ResizeNWSE,
    Hand,
    NotAllowed,
};

class IOverlayBackend {
public:
    virtual ~IOverlayBackend() = default;

    virtual void onSurfaceLost()      = 0;
    virtual void onSurfaceRecreated() = 0;

    [[nodiscard]] virtual DisplayMetrics displayMetrics() const = 0;

    virtual void setCursorVisible(bool visible)       = 0;
    virtual void setCursorShape(CursorShape shape)    = 0;
    virtual void setSoftKeyboardVisible(bool visible) = 0;
    virtual void requestFrameCapture()                = 0;
};

void setOverlayBackend(IOverlayBackend* backend) noexcept;

[[nodiscard]] IOverlayBackend* tryOverlayBackend() noexcept;

} // namespace playback::ports
