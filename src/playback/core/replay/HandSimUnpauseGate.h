#pragma once

#include <cstdint>

namespace playback::core::replay {

struct HandSimUnpauseKey {
    std::uint64_t  session{};
    std::uint64_t  resetToken{};
    std::uintptr_t player{};
    std::uintptr_t subject{};
    std::uintptr_t skin{};
    std::uint8_t   swinging{};
    std::uint8_t   hand{};
    std::int32_t   swingTime{};
    float          attack{};
    bool           bareHand{};
    bool           usingItem{};
    bool           blocking{};
    bool           transitionBlocking{};
    bool           paused{};
    bool           levelPaused{};
    bool           seekPending{};

    [[nodiscard]] bool operator==(HandSimUnpauseKey const&) const noexcept = default;
};

// Detects when a first-person pass needs a scoped Level::isSimPaused() clear so newly rebound
// skins, mid-swing poses, and active item-use/shield-block states evaluate while paused.
class HandSimUnpauseGate {
public:
    [[nodiscard]] bool shouldUnpause(HandSimUnpauseKey const& key) noexcept {
        if (!key.bareHand && !key.usingItem && !key.blocking && !key.transitionBlocking) {
            mLast = {};
            return false;
        }
        if (key == mLast) return false;
        mLast = key;
        return true;
    }

    void reset() noexcept { mLast = {}; }

    [[nodiscard]] HandSimUnpauseKey const& lastKey() const noexcept { return mLast; }

private:
    HandSimUnpauseKey mLast{};
};

} // namespace playback::core::replay
