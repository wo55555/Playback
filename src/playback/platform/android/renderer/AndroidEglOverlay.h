#pragma once

#include "playback/editor/graphics/OverlayRenderer.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

struct ImGuiContext;

namespace playback::platform::android {

class AndroidEglOverlay final : public editor::graphics::IOverlayRenderer {
public:
    using FrameRenderCallback = std::function<void(int surfaceW, int surfaceH, float dpiScale)>;

    static AndroidEglOverlay& instance();

    void setContext(state::EditorContext* context) override;
    void requestReplayThumbnailCapture() override;
    [[nodiscard]] bool  saveReplayThumbnail(std::filesystem::path const& output) override;
    [[nodiscard]] void* acquireReplayThumbnailTexture(std::filesystem::path const& path) override;

    void setFrameRenderCallback(FrameRenderCallback cb);

    bool installHook();
    void uninstallHook();

    [[nodiscard]] bool     isHooked() const noexcept;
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

    void ensureImGuiInitialized();
    void renderImGuiFrame(int width, int height);
    void serviceCaptureRequest(int width, int height, bool beforeUiStage);
    void servicePendingThumbnail(int width, int height);
    void evictOldestThumbnailIfNeeded();
    void clearThumbnailTextures(bool deleteGlObjects);

    std::atomic<bool>     mHooked{false};
    std::atomic<bool>     mPaused{false};
    std::atomic<uint64_t> mFrameCount{0};
    std::atomic<int>      mSurfaceWidth{0};
    std::atomic<int>      mSurfaceHeight{0};
    std::atomic<int>      mActiveDetourDepth{0};
    std::atomic<void*>    mOrigEglSwapBuffers{nullptr};

    struct HookOwner;
    std::unique_ptr<HookOwner> mHookOwner;

    std::mutex            mCallbackMutex;
    FrameRenderCallback   mFrameRenderCallback;
    state::EditorContext* mEditorContext{nullptr};

    // EGL render-thread ImGui & GL state.
    ImGuiContext*                         mImguiContext{nullptr};
    void*                                 mBoundContext{nullptr};
    bool                                  mGlBackendInitialized{false};
    bool                                  mSoftKeyboardShown{false};
    std::chrono::steady_clock::time_point mLastFrameTime{};

    // Framebuffer capture synchronization.
    std::mutex              mCaptureRequestMutex;
    std::mutex              mCaptureMutex;
    std::condition_variable mCaptureCv;
    CaptureRequest          mCapture;

    // One-shot world thumbnail capture for Recorder.
    std::mutex              mThumbnailCaptureMutex;
    std::condition_variable mThumbnailCaptureCv;
    bool                    mThumbnailCapturePending{false};
    bool                    mThumbnailCaptureReady{false};
    int                     mThumbnailCaptureW{};
    int                     mThumbnailCaptureH{};
    std::vector<uint8_t>    mThumbnailCaptureRgba;

    // Decoded replay browser thumbnails & GL texture cache.
    visuals::ReplayThumbnailLoader                  mThumbnailLoader;
    std::unordered_map<std::string, GlThumbnailTexture> mThumbnailTextures;
    unsigned int                                    mThumbnailUploadsThisFrame{0};
};

} // namespace playback::platform::android
