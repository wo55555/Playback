#pragma once

#include <cstddef>
#include <cstdint>
#include <unordered_set>
#include <utility>
#include <vector>

namespace playback::core::ui {

inline constexpr size_t kMaxQueuedKeyEvents = 256;

struct QueuedKeyEvent {
    uint32_t keyCode{};
    bool     down{};
    uint32_t unicodeChar{};
};

struct KeyRouteContext {
    bool uiVisible{false};
    bool gameInputCaptured{false};
    bool uiKeyboardCaptured{false};
    bool forceUi{false};
    bool isEditorOwnedEscape{false};
    bool allowPassthroughKeys{false};
    bool editorConsumesEscape{false};
    bool blockNativePause{false};
    bool nativeMenuOpen{false};
    bool isChatOrCommandKey{false};
};

struct KeyRouteOutcome {
    bool deliverToGame{false};
    bool queuedForUi{false};
};

struct DrainedKeyFrame {
    std::vector<uint32_t>       pendingReleases;
    std::vector<QueuedKeyEvent> events;
};

class KeyInputRouter {
public:
    [[nodiscard]] KeyRouteOutcome
    routeKey(uint32_t keyCode, bool down, uint32_t unicodeChar, KeyRouteContext const& ctx);

    void releaseEditorKeys();
    void onFocusLost();
    void reset();

    [[nodiscard]] bool   isPhysicalKeyDown(uint32_t keyCode) const noexcept;
    [[nodiscard]] bool   hasGamePressedKey(uint32_t keyCode) const noexcept;
    [[nodiscard]] bool   hasUiPressedKey(uint32_t keyCode) const noexcept;
    [[nodiscard]] size_t queuedCount() const noexcept;

    template <class IsMappedFn>
    [[nodiscard]] DrainedKeyFrame takeFrame(IsMappedFn&& isMapped) {
        DrainedKeyFrame out;
        out.pendingReleases = std::move(mPendingUiReleases);
        mPendingUiReleases.clear();
        out.events = std::move(mKeyQueue);
        mKeyQueue.clear();
        for (auto const& ev : out.events) {
            if (isMapped(ev.keyCode)) {
                if (ev.down) {
                    mUiPressedKeys.insert(ev.keyCode);
                } else {
                    mUiPressedKeys.erase(ev.keyCode);
                }
            }
        }
        return out;
    }

private:
    void enqueueUiEvent(uint32_t keyCode, bool down, uint32_t unicodeChar);

    std::vector<QueuedKeyEvent>  mKeyQueue;
    std::vector<uint32_t>        mPendingUiReleases;
    std::unordered_set<uint32_t> mPhysicalPressedKeys;
    std::unordered_set<uint32_t> mGamePressedKeys;
    std::unordered_set<uint32_t> mRoutedPressedKeys;
    std::unordered_set<uint32_t> mUiPressedKeys;
};

} // namespace playback::core::ui
