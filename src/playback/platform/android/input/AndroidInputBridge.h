#pragma once

#include "playback/core/ui/AdaptiveLayoutSolver.h"
#include "playback/core/ui/GestureRecognizer.h"
#include "playback/core/ui/KeyInputRouter.h"
#include "playback/core/ui/PointerOwnership.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

struct ImGuiIO;

namespace playback::platform::android {

struct QueuedTouch {
    int      action{};
    int      pointerId{};
    float    x{};
    float    y{};
    uint64_t timeMs{};
};

struct QueuedMouse {
    bool     hasPos{false};
    float    x{};
    float    y{};
    bool     hasButton{false};
    int      button{};
    bool     down{};
    float    scrollX{};
    float    scrollY{};
    uint64_t timeMs{};
};

class AndroidInputBridge {
public:
    static AndroidInputBridge& instance();

    void               install();
    [[nodiscard]] bool uninstall();

    [[nodiscard]] bool isInstalled() const noexcept;
    [[nodiscard]] bool hasRetainedState() const noexcept;

    void setOverlayHitRects(std::span<core::ui::RectF const> rects, bool consumeAll);
    void setOverlayPassthroughExclusions(std::span<core::ui::RectF const> rects);
    void setCoordinateScale(float scaleX, float scaleY) noexcept;
    void setSoftKeyboardActive(bool active) noexcept;

    [[nodiscard]] bool     overlayConsumeAll() const noexcept;
    [[nodiscard]] uint64_t touchEventCount() const noexcept;
    [[nodiscard]] uint64_t keyEventCount() const noexcept;

    [[nodiscard]] bool
    drainFrameToImGui(ImGuiIO& io, float surfaceWidth, float surfaceHeight, float dpiScale, uint64_t nowMs);

    void               releaseAllForPause();
    void               enqueueKey(int keyCode, uint32_t unicodeChar, bool down);
    [[nodiscard]] bool routeKeyEvent(uint32_t keyCode, bool down, uint32_t unicodeChar, bool forceUi);
    void               onUiVisibleChanged(bool visible);
    void               onGameInputCapturedChanged(bool captured);

    [[nodiscard]] bool onGameActivityMotionEventFromJava(
        void*   env,
        void*   motionEvent,
        void*   outEvent,
        int32_t pointerCount,
        int32_t historySize
    );

private:
    AndroidInputBridge();
    ~AndroidInputBridge();
    [[nodiscard]] bool uninstallLocked();

    bool handleTouchFromUiThread(int action, int pointerId, float x, float y);
    bool handleKeyFromUiThread(int keyCode, uint32_t unicodeChar, bool down);
    bool handleMouseFromUiThread(int button, bool down);

    void               inspectJavaMouseMotionEvent(void* env, void* motionEvent);
    [[nodiscard]] bool ensureMotionEventJni(void* env);
    [[nodiscard]] bool hitTestOverlay(float x, float y) const noexcept;
    [[nodiscard]] bool isInPassthroughExclusion(float x, float y) const noexcept;
    bool               clearCapturedPointers() noexcept;
    void               clearQueuesAndPointers();

    std::mutex            mInstallMutex;
    std::atomic<bool>     mUninstallPending{false};
    std::atomic<bool>     mInstalled{false};
    std::atomic<bool>     mCallbacksRegistered{false};
    std::atomic<bool>     mOverlayConsumeAll{false};
    std::atomic<bool>     mUiVisible{false};
    std::atomic<float>    mCoordScaleX{1.0f};
    std::atomic<float>    mCoordScaleY{1.0f};
    std::atomic<uint64_t> mTouchEventCount{0};
    std::atomic<uint64_t> mKeyEventCount{0};

    struct HookOwner;
    std::unique_ptr<HookOwner> mHookOwner;

    mutable std::mutex            mPointerMutex;
    core::ui::TouchPointerTracker mPointerTracker;

    // Cross-thread mouse position, button state, and deduplication state.
    std::atomic<bool>     mHasMousePos{false};
    std::atomic<float>    mLastMouseX{0.0f};
    std::atomic<float>    mLastMouseY{0.0f};
    std::atomic<uint64_t> mLastJavaMouseEventMs{0};
    std::atomic<bool>     mLastJavaMouseConsumed{false};
    std::atomic<bool>     mSawJavaMouseButtons{false};
    std::atomic<uint64_t> mLastJavaMouseButtonMs{0};
    std::atomic<int>      mLastJavaMouseButtonMask{0};
    std::atomic<uint64_t> mLastFallbackMouseButtonMs{0};
    std::atomic<int>      mLastFallbackMouseButtonMask{0};
    std::atomic<int>      mActiveMouseOverlayButtons{0};
    std::atomic<int>      mOverlayMouseButtonMask{0};
    std::atomic<bool>     mSoftKeyboardActive{false};
    std::atomic<uint64_t> mSoftKeyboardLastActiveMs{0};

    std::mutex               mQueueMutex;
    std::vector<QueuedTouch> mTouchQueue;
    std::vector<QueuedTouch> mPassthroughTouchQueue;
    std::vector<int>         mActivePassthroughPointers;
    core::ui::KeyInputRouter mKeyRouter;
    std::vector<QueuedMouse> mMouseQueue;

    // EGL render thread state for ImGui pointer and gesture tracking.
    core::ui::GestureRecognizer mGesture;
    core::ui::GestureRecognizer mPassthroughGesture;
    std::vector<int>            mActivePointers;
    std::optional<int>          mPrimaryPointerId;
    std::atomic<bool>           mPendingPointerReset{false};
    bool                         mParkCursorNextFrame{false};
    bool                         mHasDrainedMousePos{false};
    float                        mLastDrainedMouseX{0.0f};
    float                        mLastDrainedMouseY{0.0f};
    bool                         mCtrlLeftDown{false};
    bool                         mCtrlRightDown{false};
    bool                         mShiftLeftDown{false};
    bool                         mShiftRightDown{false};
    bool                         mAltLeftDown{false};
    bool                         mAltRightDown{false};
};

void setKeyRouteFlags(bool editorConsumesEscape, bool blockNativePause, bool nativeMenuOpen) noexcept;

} // namespace playback::platform::android
