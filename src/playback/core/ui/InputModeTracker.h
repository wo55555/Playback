#pragma once

#include "playback/core/ui/HostTypes.h"

#include <cstdint>
#include <mutex>
#include <optional>

namespace playback::core::ui {

inline constexpr uint64_t kDefaultDebounceMs   = 250;
inline constexpr float    kMouseMoveDeadzoneDp = 4.0f;

[[nodiscard]] constexpr InputMode defaultPlatformInputMode() noexcept {
#ifdef __ANDROID__
    return InputMode::Touch;
#else
    return InputMode::MouseKeyboard;
#endif
}

class InputModeTracker {
public:
    explicit InputModeTracker(InputMode initialMode = InputMode::MouseKeyboard) noexcept;

    void reset(InputMode initialMode);

    void                                   setSimulatedInputMode(std::optional<InputMode> simulated);
    [[nodiscard]] std::optional<InputMode> simulatedInputMode() const;

    void onTouchEvent(uint64_t nowMs);
    void onPointerMove(float dxDp, float dyDp, uint64_t nowMs);
    void onMouseButtonOrWheel(uint64_t nowMs);
    void onKeyboardKey(uint64_t nowMs);
    void onGamepadInput(uint64_t nowMs);
    void setHasKeyboard(bool hasKeyboard);
    void setHasGamepad(bool hasGamepad);
    void syncEngineInputMode(InputMode engineMode, uint64_t nowMs);

    [[nodiscard]] InputCapabilities capabilities() const;
    [[nodiscard]] InputCapabilities detectedCapabilities() const;
    [[nodiscard]] InputMode         activeMode() const;
    [[nodiscard]] InputMode         detectedMode() const;

private:
    void applyPointerInputLocked(PrimaryPointer targetPointer, uint64_t nowMs) noexcept;
    [[nodiscard]] static InputCapabilities simulatedCapabilitiesFor(InputMode mode) noexcept;

    mutable std::mutex       mMutex;
    PrimaryPointer           mPrimaryPointer{PrimaryPointer::Mouse};
    bool                     mHasKeyboard{true};
    bool                     mHasGamepad{false};
    std::optional<InputMode> mSimulated{};
    uint64_t                 mLastPointerSwitchMs{0};
    uint64_t                 mLastPointerInputMs{0};
    bool                     mHasPointerSwitched{false};
    bool                     mHasPointerInput{false};
};

[[nodiscard]] InputModeTracker& globalInputModeTracker() noexcept;

} // namespace playback::core::ui
