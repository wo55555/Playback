#pragma once

#include <cstdint>
#include <optional>

namespace playback::core::recording {

class ClientTickDeduplicator {
public:
    void reset() noexcept { mLastGameTick.reset(); }

    [[nodiscard]] bool shouldAccept(
        void const*             level,
        void const*             clientLevel,
        void const*             serverLevel,
        bool                    isGameThread,
        std::optional<uint64_t> gameTick = std::nullopt
    ) noexcept {
        if (level == nullptr) return false;
        if (clientLevel != nullptr) {
            if (level != clientLevel) return false;
        } else if ((serverLevel != nullptr && level == serverLevel) || !isGameThread) {
            return false;
        }
        if (gameTick.has_value()) {
            if (mLastGameTick == gameTick) return false;
            mLastGameTick = *gameTick;
        }
        return true;
    }

private:
    std::optional<uint64_t> mLastGameTick;
};

} // namespace playback::core::recording
