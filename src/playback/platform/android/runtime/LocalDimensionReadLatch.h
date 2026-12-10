#pragma once

#include <cstdint>

namespace playback::platform::android {

// A local dimension is readable only after a real id (>= 0) has been observed for the current
// world session. Anchors resolving is not enough: until the first successful read the id stays
// unknown, and a replay must accept the recorded dimension instead of waiting on it. Leaving or
// resetting the world clears the latch so the next session starts unread again.
class LocalDimensionReadLatch {
public:
    void observe(int32_t dimensionId) noexcept {
        if (dimensionId >= 0) {
            mObserved = true;
        }
    }

    void reset() noexcept { mObserved = false; }

    [[nodiscard]] bool hasObserved() const noexcept { return mObserved; }

private:
    bool mObserved{false};
};

} // namespace playback::platform::android
