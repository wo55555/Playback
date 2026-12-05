#pragma once

#include "playback/ports/PlatformHost.h"

#include <cstdint>
#include <mutex>
#include <optional>

namespace playback::core::ui {

inline constexpr uint64_t kDefaultDebounceMs   = 250;
inline constexpr float    kMouseMoveDeadzoneDp = 4.0f;

class InputModeTracker {
public:
    explicit InputModeTracker(ports::InputMode initialMode = ports::InputMode::MouseKeyboard) noexcept;

    void reset(ports::InputMode initialMode);

    void                                            setSimulatedInputMode(std::optional<ports::InputMode> simulated);
    [[nodiscard]] std::optional<ports::InputMode> simulatedInputMode() const;

    void onTouchEvent(uint64_t nowMs);
    void onPointerMove(float dxDp, float dyDp, uint64_t nowMs);
    void onMouseButtonOrWheel(uint64_t nowMs);
    void onKeyboardKey(uint64_t nowMs);
    void onGamepadInput(uint64_t nowMs);
    void setHasKeyboard(bool hasKeyboard);
    void setHasGamepad(bool hasGamepad);
    void syncEngineInputMode(ports::InputMode engineMode, uint64_t nowMs);

    [[nodiscard]] ports::InputCapabilities capabilities() const;
    [[nodiscard]] ports::InputCapabilities detectedCapabilities() const;
    [[nodiscard]] ports::InputMode         activeMode() const;
    [[nodiscard]] ports::InputMode         detectedMode() const;

private:
    void applyPointerInputLocked(ports::PrimaryPointer targetPointer, uint64_t nowMs) noexcept;
    [[nodiscard]] static ports::InputCapabilities simulatedCapabilitiesFor(ports::InputMode mode) noexcept;

    mutable std::mutex              mMutex;
    ports::PrimaryPointer           mPrimaryPointer{ports::PrimaryPointer::Mouse};
    bool                            mHasKeyboard{true};
    bool                            mHasGamepad{false};
    std::optional<ports::InputMode> mSimulated{};
    uint64_t                        mLastPointerSwitchMs{0};
    uint64_t                        mLastPointerInputMs{0};
    bool                            mHasPointerSwitched{false};
    bool                            mHasPointerInput{false};
};

[[nodiscard]] InputModeTracker& globalInputModeTracker() noexcept;

} // namespace playback::core::ui
