#pragma once

#include "playback/core/ui/AdaptiveLayoutSolver.h"
#include "playback/core/ui/GestureRecognizer.h"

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

struct QueuedKey {
    int      keyCode{};
    uint32_t unicodeChar{};
    bool     down{};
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

struct ScreenRect {
    float minX{};
    float minY{};
    float maxX{};
    float maxY{};
};

struct TouchLookDelta {
    float dx{0.0f};
    float dy{0.0f};
};

class AndroidInputBridge {
public:
    static AndroidInputBridge& instance();

    void install();
    void uninstall();

    [[nodiscard]] bool isInstalled() const noexcept;

    void setOverlayConsumeAll(bool consume) noexcept;
    void setHudPillRect(float minX, float minY, float maxX, float maxY, bool visible) noexcept;
    void setViewportLookRect(float minX, float minY, float maxX, float maxY) noexcept;
    void setSecondaryLookExclusionRects(std::span<core::ui::RectF const> rects);

    [[nodiscard]] bool           overlayConsumeAll() const noexcept;
    [[nodiscard]] ScreenRect     viewportLookRect() const noexcept;
    [[nodiscard]] TouchLookDelta consumeSecondaryLookDelta() noexcept;
    [[nodiscard]] uint64_t       touchEventCount() const noexcept;
    [[nodiscard]] uint64_t       keyEventCount() const noexcept;

    void drainFrameToImGui(ImGuiIO& io, float surfaceWidth, float surfaceHeight, float dpiScale, uint64_t nowMs);

    void releaseAllForPause();
    void enqueueKey(int keyCode, uint32_t unicodeChar, bool down);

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

    bool handleTouchFromUiThread(int action, int pointerId, float x, float y);
    bool handleKeyFromUiThread(int keyCode, uint32_t unicodeChar, bool down);
    bool handleMouseFromUiThread(int button, bool down);

    void               inspectJavaMouseMotionEvent(void* env, void* motionEvent);
    [[nodiscard]] bool ensureMotionEventJni(void* env);
    [[nodiscard]] bool waitForActiveDetours(int timeoutMs = 2000) const noexcept;
    [[nodiscard]] bool hitTestPill(float x, float y) const noexcept;
    [[nodiscard]] bool hitTestViewportLook(float x, float y) const noexcept;
    void               clearQueuesAndPointers();

    std::atomic<bool>     mInstalled{false};
    std::atomic<bool>     mCallbacksRegistered{false};
    std::atomic<bool>     mOverlayConsumeAll{false};
    std::atomic<bool>     mPillVisible{false};
    std::atomic<float>    mPillMinX{0.0f};
    std::atomic<float>    mPillMinY{0.0f};
    std::atomic<float>    mPillMaxX{0.0f};
    std::atomic<float>    mPillMaxY{0.0f};
    std::atomic<float>    mViewportMinX{0.0f};
    std::atomic<float>    mViewportMinY{0.0f};
    std::atomic<float>    mViewportMaxX{0.0f};
    std::atomic<float>    mViewportMaxY{0.0f};
    std::atomic<int>      mActivePillPointerId{-1};
    std::atomic<uint64_t> mTouchEventCount{0};
    std::atomic<uint64_t> mKeyEventCount{0};
    std::atomic<int>      mActiveDetourDepth{0};
    void*                 mOrigMotionEventFromJava{nullptr};

    struct HookOwner;
    std::unique_ptr<HookOwner> mHookOwner;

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
    std::atomic<int>      mActiveMousePillButtons{0};
    std::atomic<int>      mOverlayMouseButtonMask{0};

    std::mutex               mQueueMutex;
    std::vector<QueuedTouch> mTouchQueue;
    std::vector<QueuedKey>   mKeyQueue;
    std::vector<QueuedMouse> mMouseQueue;

    // EGL render thread state for ImGui pointer and gesture tracking.
    core::ui::GestureRecognizer  mGesture;
    std::vector<int>             mActivePointers;
    std::optional<int>           mPrimaryPointerId;
    std::optional<int>           mSecondaryPointerId;
    float                        mSecondaryLastX{0.0f};
    float                        mSecondaryLastY{0.0f};
    mutable std::mutex           mSecondaryLookMutex;
    float                        mSecondaryLookDx{0.0f};
    float                        mSecondaryLookDy{0.0f};
    mutable std::mutex           mSecondaryLookExcludeMutex;
    std::vector<core::ui::RectF> mSecondaryLookExcludeRects;
    std::atomic<bool>            mPendingPointerReset{false};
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

} // namespace playback::platform::android
