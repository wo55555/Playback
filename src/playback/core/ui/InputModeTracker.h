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
    void syncEngineInputMode(ports::InputMode engineMode, uint64_t nowMs);

    [[nodiscard]] ports::InputMode activeMode() const;
    [[nodiscard]] ports::InputMode detectedMode() const;

private:
    void applyLocalInputLocked(ports::InputMode targetMode, uint64_t nowMs) noexcept;

    mutable std::mutex              mMutex;
    ports::InputMode                mActiveMode{ports::InputMode::MouseKeyboard};
    std::optional<ports::InputMode> mSimulated{};
    uint64_t                        mLastSwitchMs{0};
    uint64_t                        mLastLocalInputMs{0};
    bool                            mHasSwitched{false};
    bool                            mHasLocalInput{false};
};

[[nodiscard]] InputModeTracker& globalInputModeTracker() noexcept;

} // namespace playback::core::ui
