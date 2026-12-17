#pragma once

#include "playback/core/ui/DisplayMetrics.h"
#include "playback/editor/graphics/OverlayRenderer.h"
#include "playback/visuals/CaptureArbitrator.h"
#include "playback/visuals/ThumbnailCacheIndex.h"

#include "imgui.h"

#if defined(__ANDROID__)
#include <EGL/egl.h>
#endif

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace playback::platform::android {

class AndroidExportFrameCapture;

class AndroidEglOverlay final : public editor::graphics::IOverlayRenderer {
public:
    using FrameRenderCallback = std::function<void(int surfaceW, int surfaceH, float dpiScale)>;

    static AndroidEglOverlay& instance();

    void                setContext(state::EditorContext* context) override;
    void                requestReplayThumbnailCapture() override;
    void                requestReplayThumbnailCapture(uint64_t sessionId) override;
    void                cancelReplayThumbnailCapture(uint64_t sessionId) override;
    [[nodiscard]] bool  saveReplayThumbnail(std::filesystem::path const& output) override;
    [[nodiscard]] bool  saveReplayThumbnail(uint64_t sessionId, std::filesystem::path const& output) override;
    [[nodiscard]] void* acquireReplayThumbnailTexture(std::filesystem::path const& path) override;

    void setFrameRenderCallback(FrameRenderCallback cb);
    void setExportFrameCapture(AndroidExportFrameCapture* capture) noexcept;
    void setExportRenderSizeActive(bool active) noexcept;
    void setSeekFreezeCaptureArmed(bool armed) noexcept;
    void setNumericSoftKeyboardRequested(bool numeric) noexcept;
    void setJavaVm(void* javaVm) noexcept;

    [[nodiscard]] int softKeyboardHeightPx() const noexcept;

    void                                   setSafeAreaInsets(float left, float top, float right, float bottom) noexcept;
    [[nodiscard]] core::ui::SafeAreaInsets safeAreaInsets() const noexcept;
    void                                   setFontScale(float scale) noexcept;
    [[nodiscard]] float                    fontScale() const noexcept;

    bool               installHook();
    [[nodiscard]] bool uninstallHook();

    [[nodiscard]] bool     isHooked() const noexcept;
    [[nodiscard]] bool     isEglReady() const noexcept;
    [[nodiscard]] uint64_t frameCount() const noexcept;
    [[nodiscard]] int      surfaceWidth() const noexcept;
    [[nodiscard]] int      surfaceHeight() const noexcept;

    bool captureNextFrameRgba(
        std::vector<uint8_t>& outRgba,
        int&                  outW,
        int&                  outH,
        int                   timeoutMs       = 2000,
        bool                  captureBeforeUi = true
    );
    // Swap-detour only: the EGL context must already be current. Reads the default framebuffer before overlay UI.
    bool readFramebufferForExport(uint32_t& w, uint32_t& h, std::vector<uint8_t>& rgba);

    // Render-thread helpers for offscreen export rendering.
    [[nodiscard]] uint32_t acquireExportOffscreenFbo(int width, int height);
    void                   presentExportOffscreenFboToDefault();
    void                   releaseExportOffscreenFbo();
    [[nodiscard]] int      maxRenderTargetSize() const noexcept;

    void onActivityPause();
    void onActivityResume();

    [[nodiscard]] bool waitForActiveDetours(int timeoutMs = 2000) const noexcept;

    unsigned int onEglSwapBuffers(void* dpy, void* surface);

private:
    AndroidEglOverlay();
    ~AndroidEglOverlay() override;

    struct GlThumbnailTexture {
        unsigned int texId{};
        uint64_t     lastUsedFrame{};
        uint64_t     bytes{};
    };

    struct CaptureRequest {
        bool                 pending{false};
        bool                 done{false};
        bool                 ok{false};
        bool                 beforeUi{true};
        int                  width{};
        int                  height{};
        std::vector<uint8_t> rgba;
    };

    void                ensureImGuiInitialized();
    [[nodiscard]] bool  onOwningContext() const noexcept;
    void                serviceBackendTeardown(std::unique_lock<std::mutex>& lock);
    void                shutdownImGui();
    void                invalidateEglReadiness() noexcept;
    void                renderImGuiFrame(int width, int height, bool seekFrozen, uint64_t generation);
    void                resetSoftKeyboard();
    void                updateSoftKeyboard(bool wantText, bool autoShow, int height, uint64_t generation);
    void                captureFrozenGameFrame(int width, int height);
    void                clearFrozenGameFrame(bool deleteGlObject);
    void                clearExportOffscreenFbo(bool deleteGlObjects);
    [[nodiscard]] float resolveDisplayDensity(int width, int height) noexcept;
    void                refreshAndroidWindowMetrics(int width, int height) noexcept;
    void                serviceCaptureRequest(int width, int height, bool beforeUiStage);
    void                servicePendingThumbnail(int width, int height);
    [[nodiscard]] bool  makeThumbnailCacheRoom(uint64_t bytesNeeded);
    void                clearThumbnailTextures(bool deleteGlObjects);

    std::atomic<bool> mHooked{false};
    std::atomic<bool> mPaused{false};
    // A swap already in flight at pause/teardown cannot publish readiness for the next generation.
    std::atomic<uint64_t>                   mEglGeneration{1};
    std::atomic<uint64_t>                   mReadyEglGeneration{0};
    std::atomic<uint64_t>                   mFrameCount{0};
    std::atomic<AndroidExportFrameCapture*> mExportCapture{nullptr};
    std::atomic<bool>                       mExportRenderSizeActive{false};
    std::atomic<bool>                       mSeekFreezeCaptureArmed{false};
    std::atomic<void*>                      mJavaVm{nullptr};
    std::atomic<int>                        mNativeWindowWidth{0};
    std::atomic<int>                        mNativeWindowHeight{0};
    std::atomic<int>                        mSurfaceWidth{0};
    std::atomic<int>                        mSurfaceHeight{0};
    std::atomic<int>                        mMaxRenderTargetSize{0};
    void*                                   mOrigEglSwapBuffers{nullptr};

    // Admission and the final zero-depth check share a lock. Never hold it during GL work or the real swap.
    std::mutex                      mLifecycleMutex;
    mutable std::mutex              mSwapMutex;
    mutable std::condition_variable mSwapCv;
    int                             mActiveDetourDepth{0};
    bool                            mBackendBusy{false};
    bool                            mTeardownPending{false};

    struct HookOwner;
    std::unique_ptr<HookOwner> mHookOwner;

    std::mutex            mCallbackMutex;
    FrameRenderCallback   mFrameRenderCallback;
    state::EditorContext* mEditorContext{nullptr};

    // Leaf lock: never hold across JNI, platform keyboard calls or swap admission.
    mutable std::mutex                    mKeyboardMutex;
    bool                                  mNumericSoftKeyboardRequested{false};
    int                                   mSoftKeyboardHeightPx{0};
    bool                                  mSoftKeyboardShown{false};
    bool                                  mSoftKeyboardNumericMode{false};
    std::chrono::steady_clock::time_point mLastImeHeightPollTime{};

    // EGL render-thread ImGui & GL state.
    std::thread::id mBackendThread{};
    ImGuiContext*   mImguiContext{nullptr};
#if defined(__ANDROID__)
    EGLContext mBoundEglContext{EGL_NO_CONTEXT};
#else
    void* mBoundEglContext{nullptr};
#endif
    bool                                  mImguiInitialized{false};
    unsigned int                          mFrozenGameTex{};
    int                                   mFrozenGameW{};
    int                                   mFrozenGameH{};
    bool                                  mHasFrozenGameFrame{false};
    unsigned int                          mExportOffscreenFbo{0};
    unsigned int                          mExportOffscreenColorTex{0};
    unsigned int                          mExportOffscreenDepthRbo{0};
    int                                   mExportOffscreenW{0};
    int                                   mExportOffscreenH{0};
    std::chrono::steady_clock::time_point mLastFrameTime{};
    ImGuiStyle                            mBaseStyle{};
    bool                                  mHasBaseStyle{false};
    bool                                  mHasAppliedStyleScale{false};
    float                                 mLastStyledDpiScale{0.0f};
    float                                 mLastStyledUiScale{0.0f};
    bool                                  mLastStyledIsTouch{true};
    float                                 mCachedNativeDensity{0.0f};
    int                                   mCachedDensityWidth{0};
    int                                   mCachedDensityHeight{0};
    int                                   mDensityRetryCountdown{0};

    // Display cutout / gesture-bar safe-area insets & font scale.
    mutable std::mutex       mSafeAreaMutex;
    core::ui::SafeAreaInsets mSafeAreaInsets{};
    std::atomic<float>       mFontScale{1.0f};
    std::atomic<bool>        mMetricsDirty{true};
    int                      mLastMetricsSurfaceW{0};
    int                      mLastMetricsSurfaceH{0};
    uint64_t                 mLastMetricsQueryFrame{0};

    // Framebuffer capture synchronization.
    std::mutex              mCaptureRequestMutex;
    std::mutex              mCaptureMutex;
    std::condition_variable mCaptureCv;
    CaptureRequest          mCapture;

    // One-shot world thumbnail capture for Recorder.
    std::mutex              mThumbnailCaptureMutex;
    uint64_t                mThumbnailRequestedSessionId{0};
    uint64_t                mThumbnailCapturedSessionId{0};
    std::condition_variable mThumbnailCaptureCv;
    bool                    mThumbnailCapturePending{false};
    bool                    mThumbnailCaptureReady{false};
    int                     mThumbnailCaptureW{};
    int                     mThumbnailCaptureH{};
    std::vector<uint8_t>    mThumbnailCaptureRgba;

    // Decoded replay browser thumbnails & GL texture cache.
    visuals::ReplayThumbnailLoader                      mThumbnailLoader;
    std::unordered_map<std::string, GlThumbnailTexture> mThumbnailTextures;
    visuals::ThumbnailFrameBudget                       mThumbnailBudget;
    visuals::CaptureArbitrator                          mCaptureArbitrator;
};

} // namespace playback::platform::android
