#include "playback/platform/android/renderer/AndroidEglOverlay.h"

#include "playback/core/ui/DisplayMetrics.h"
#include "playback/core/ui/InputModeTracker.h"
#include "playback/core/ui/UiTokens.h"
#include "playback/core/util/PathUtf8.h"
#include "playback/editor/graphics/RendererLifecycle.h"
#include "playback/editor/graphics/ReplayUILayout.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/ReplayEditor.h"
#include "playback/platform/android/input/AndroidInputBridge.h"
#include "playback/ports/PlatformHost.h"
#include "playback/visuals/ReplayThumbnail.h"

#include "imgui.h"
#if defined(IMGUI_ENABLE_FREETYPE)
#include "misc/freetype/imgui_freetype.h"
#endif
#if __has_include("imgui_impl_opengl3.h")
#include "imgui_impl_opengl3.h"
#elif __has_include("backends/imgui_impl_opengl3.h")
#include "backends/imgui_impl_opengl3.h"
#else
#error "imgui_impl_opengl3.h not found in include paths"
#endif

#if defined(__ANDROID__)
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <dlfcn.h>
#endif

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
#include <pl/Input.hpp>
#include <pl/memory/Hook.hpp>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <system_error>
#include <thread>
#include <utility>

namespace playback::platform::android {

namespace {

constexpr size_t   kMaxThumbnailTextures    = 64;
constexpr unsigned kMaxThumbnailsPerFrame   = 2;

using EglSwapBuffersFn = unsigned int (*)(void*, void*);

inline void* loadOrigPtr(void* const& slot) noexcept {
#if defined(__clang__) || defined(__GNUC__)
    return __atomic_load_n(&slot, __ATOMIC_ACQUIRE);
#else
    return slot;
#endif
}

inline void clearOrigPtr(void*& slot) noexcept {
#if defined(__clang__) || defined(__GNUC__)
    __atomic_store_n(&slot, nullptr, __ATOMIC_RELEASE);
#else
    slot = nullptr;
#endif
}

#if defined(__ANDROID__)
void* resolveSymbol(char const* name, std::initializer_list<char const*> fallbackLibs) {
    if (void* sym = ::dlsym(RTLD_DEFAULT, name)) {
        return sym;
    }
    for (char const* libName : fallbackLibs) {
        if (void* handle = ::dlopen(libName, RTLD_NOLOAD | RTLD_NOW)) {
            void* sym = ::dlsym(handle, name);
            ::dlclose(handle);
            if (sym) return sym;
        }
    }
    return nullptr;
}
#endif

void flipRowsVerticalInPlace(uint8_t* rgba, int width, int height) {
    if (!rgba || width <= 0 || height <= 1) return;
    size_t const         stride = static_cast<size_t>(width) * 4u;
    std::vector<uint8_t> tmp(stride);
    for (int y = 0; y < height / 2; ++y) {
        uint8_t* top = rgba + static_cast<size_t>(y) * stride;
        uint8_t* bot = rgba + static_cast<size_t>(height - 1 - y) * stride;
        std::memcpy(tmp.data(), top, stride);
        std::memcpy(top, bot, stride);
        std::memcpy(bot, tmp.data(), stride);
    }
}

[[nodiscard]] bool readDefaultFramebufferRgba(int width, int height, std::vector<uint8_t>& outRgba) {
#if defined(__ANDROID__)
    if (width <= 0 || height <= 0) return false;
    size_t const bytes = static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
    outRgba.resize(bytes);

    GLint prevReadFbo = 0;
    GLint prevAlign   = 4;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prevReadFbo);
    glGetIntegerv(GL_PACK_ALIGNMENT, &prevAlign);

    if (prevReadFbo != 0) {
        glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    }
    if (prevAlign > 4) {
        glPixelStorei(GL_PACK_ALIGNMENT, 4);
    }

    glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, outRgba.data());

    if (prevAlign > 4) {
        glPixelStorei(GL_PACK_ALIGNMENT, prevAlign);
    }
    if (prevReadFbo != 0) {
        glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(prevReadFbo));
    }

    flipRowsVerticalInPlace(outRgba.data(), width, height);
    return true;
#else
    (void)width;
    (void)height;
    (void)outRgba;
    return false;
#endif
}

[[nodiscard]] uint64_t monotonicNowMs() noexcept {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()
        )
            .count()
    );
}

[[nodiscard]] bool isNotoCjkTtc(std::filesystem::path const& path) {
    auto const ext = playback::core::util::pathToUtf8(path.extension());
    if (ext != ".ttc" && ext != ".TTC") {
        return false;
    }
    auto const filename = playback::core::util::pathToUtf8(path.filename());
    return filename.find("Noto") != std::string::npos && filename.find("CJK") != std::string::npos;
}

void loadReplayUIFonts() {
    auto& io    = ImGui::GetIO();
#if defined(IMGUI_ENABLE_FREETYPE)
    io.Fonts->FontLoaderFlags = ImGuiFreeTypeLoaderFlags_LightHinting;
#endif
    auto  fonts = playback::ports::platformHost().uiFontPaths();

    ImFont*     font = nullptr;
    std::string loadedPath;

    // Prefer clean Android sans-serif (Roboto) for Latin/digits, then merge CJK glyphs on top.
    constexpr std::array<char const*, 3> kPrimarySansFonts{
        "/system/fonts/RobotoStatic-Regular.ttf",
        "/system/fonts/Roboto-Regular.ttf",
        "/system/fonts/DroidSans.ttf",
    };
    for (char const* sansPath : kPrimarySansFonts) {
        std::error_code ec;
        if (!std::filesystem::exists(sansPath, ec) || ec) continue;
        font = io.Fonts->AddFontFromFileTTF(sansPath, editor::ui::kBaseFontSize);
        if (font) {
            loadedPath = sansPath;
            break;
        }
    }

    bool mergedCjk = false;
    for (auto const& candidate : fonts.cjkFonts) {
        std::error_code ec;
        if (candidate.empty() || !std::filesystem::exists(candidate, ec) || ec) continue;
        auto const pathUtf8 = playback::core::util::pathToUtf8(candidate);
        if (pathUtf8.empty() || pathUtf8 == loadedPath) continue;

        // Index 2 in Android's Noto CJK .ttc collections is zh-Hans (index 0 is Japanese).
        int const preferredFontNo = isNotoCjkTtc(candidate) ? 2 : 0;
        auto      tryAddCjk       = [&](bool merge, int fontNo) -> ImFont* {
            ImFontConfig cjkCfg;
            cjkCfg.MergeMode = merge;
            cjkCfg.FontNo    = fontNo;
            return io.Fonts->AddFontFromFileTTF(
                pathUtf8.c_str(),
                editor::ui::kBaseFontSize,
                &cjkCfg,
                io.Fonts->GetGlyphRangesChineseSimplifiedCommon()
            );
        };

        if (!font) {
            font = tryAddCjk(false, preferredFontNo);
            if (!font && preferredFontNo != 0) {
                font = tryAddCjk(false, 0);
            }
            if (font) {
                loadedPath = pathUtf8;
                mergedCjk  = true;
                break;
            }
        } else {
            int     loadedFontNo = preferredFontNo;
            ImFont* added        = tryAddCjk(true, preferredFontNo);
            if (!added && preferredFontNo != 0) {
                loadedFontNo = 0;
                added        = tryAddCjk(true, 0);
            }
            if (added) {
                ports::logInfo("Merged Android CJK fallback font from {} (FontNo={})", pathUtf8, loadedFontNo);
                mergedCjk = true;
                break;
            }
        }
    }
    (void)mergedCjk;

    if (font) {
        io.FontDefault = font;
        ports::logInfo("Loaded Android replay UI font from {}", loadedPath);
    } else {
        io.Fonts->AddFontDefault();
        ports::logWarn("No Android system UI font loaded; using ImGui default font");
    }

    ImFontConfig cfg;
    cfg.MergeMode        = true;
    cfg.GlyphOffset.y    = 3.0f;
    cfg.GlyphMinAdvanceX = editor::ui::kBaseFontSize;
    cfg.GlyphMaxAdvanceX = editor::ui::kBaseFontSize;
    static constexpr ImWchar kIconRange[]{0xe000, 0xe6ff, 0};
    if (!fonts.iconFont.empty()) {
        std::error_code ec;
        auto const      iconPathUtf8 = playback::core::util::pathToUtf8(fonts.iconFont);
        if (!std::filesystem::exists(fonts.iconFont, ec) || iconPathUtf8.empty()
            || !io.Fonts->AddFontFromFileTTF(iconPathUtf8.c_str(), editor::ui::kBaseFontSize, &cfg, kIconRange)) {
            ports::logWarn(
                "Unable to load replay icon font from {}",
                iconPathUtf8.empty() ? fonts.iconFont.string() : iconPathUtf8
            );
        }
    }
}

unsigned int eglSwapBuffersDetour(void* dpy, void* surface) {
    return AndroidEglOverlay::instance().onEglSwapBuffers(dpy, surface);
}

struct DetourDepthGuard {
    std::atomic<int>& depth;
    explicit DetourDepthGuard(std::atomic<int>& d) noexcept : depth(d) {
        depth.fetch_add(1, std::memory_order_acq_rel);
    }
    ~DetourDepthGuard() { depth.fetch_sub(1, std::memory_order_acq_rel); }
};

} // namespace

struct AndroidEglOverlay::HookOwner {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    pl::memory::HookHandle eglHook;
#endif
};

AndroidEglOverlay::AndroidEglOverlay() : mHookOwner(std::make_unique<HookOwner>()) {}

AndroidEglOverlay::~AndroidEglOverlay() { uninstallHook(); }

AndroidEglOverlay& AndroidEglOverlay::instance() {
    static AndroidEglOverlay instance;
    return instance;
}

void AndroidEglOverlay::setContext(state::EditorContext* context) {
    std::lock_guard lock(mCallbackMutex);
    mEditorContext = context;
}

void AndroidEglOverlay::setFrameRenderCallback(FrameRenderCallback cb) {
    std::lock_guard lock(mCallbackMutex);
    mFrameRenderCallback = std::move(cb);
}

void AndroidEglOverlay::setSafeAreaInsets(float left, float top, float right, float bottom) noexcept {
    auto const sanitize = [](float v) noexcept { return (std::isfinite(v) && v > 0.0f) ? v : 0.0f; };
    std::lock_guard lock(mSafeAreaMutex);
    mSafeAreaInsets = core::ui::SafeAreaInsets{
        sanitize(left),
        sanitize(top),
        sanitize(right),
        sanitize(bottom),
    };
}

core::ui::SafeAreaInsets AndroidEglOverlay::safeAreaInsets() const noexcept {
    std::lock_guard lock(mSafeAreaMutex);
    return mSafeAreaInsets;
}

bool AndroidEglOverlay::installHook() {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    if (mHooked.load(std::memory_order_acquire) && mHookOwner->eglHook.installed()) {
        return true;
    }

    void* sym = resolveSymbol("eglSwapBuffers", {"libEGL.so"});
    if (!sym) {
        ports::logError("AndroidEglOverlay: eglSwapBuffers symbol not found");
        return false;
    }

    clearOrigPtr(mOrigEglSwapBuffers);
    pl::memory::HookHandle handle(
        sym,
        reinterpret_cast<pl::memory::FuncPtr>(&eglSwapBuffersDetour),
        &mOrigEglSwapBuffers,
        pl::memory::HookPriority::Highest
    );
    if (!handle.installed() || loadOrigPtr(mOrigEglSwapBuffers) == nullptr) {
        handle.reset();
        clearOrigPtr(mOrigEglSwapBuffers);
        ports::logError("AndroidEglOverlay: failed to hook eglSwapBuffers");
        return false;
    }

    core::ui::globalInputModeTracker().reset(ports::InputMode::Touch);
    mHookOwner->eglHook = std::move(handle);
    mHooked.store(true, std::memory_order_release);
    ports::logInfo("AndroidEglOverlay: hooked eglSwapBuffers at {}", sym);
    return true;
#else
    return false;
#endif
}

void AndroidEglOverlay::uninstallHook() {
    mHooked.store(false, std::memory_order_release);
    {
        std::lock_guard lock(mCaptureMutex);
        mCapture.pending = false;
        mCapture.done    = true;
        mCapture.ok      = false;
    }
    mCaptureCv.notify_all();
    {
        std::lock_guard lock(mThumbnailCaptureMutex);
        mThumbnailCapturePending = false;
        mThumbnailCaptureReady   = false;
    }
    mThumbnailCaptureCv.notify_all();

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    mHookOwner->eglHook.reset();
#endif
    bool const drained = waitForActiveDetours(2000);
    clearOrigPtr(mOrigEglSwapBuffers);
    mThumbnailLoader.stop();
    if (drained) {
        shutdownImGui();
    } else {
        ports::logWarn("AndroidEglOverlay: active EGL detours did not drain before uninstall; skipping ImGui teardown");
    }
}

void AndroidEglOverlay::shutdownImGui() {
#if defined(__ANDROID__)
    EGLContext const currentCtx   = ::eglGetCurrentContext();
    bool const       onBoundGlCtx = (mBoundEglContext != EGL_NO_CONTEXT && currentCtx == mBoundEglContext);
#else
    bool const onBoundGlCtx = false;
#endif

    clearThumbnailTextures(onBoundGlCtx);
    mThumbnailLoader.reset();

    if (mImguiContext) {
        ImGui::SetCurrentContext(mImguiContext);
        if (onBoundGlCtx) {
            if (mImguiInitialized && ImGui::GetIO().BackendRendererUserData != nullptr) {
                ImGui_ImplOpenGL3_Shutdown();
            }
            ImGui::DestroyContext(mImguiContext);
        } else {
            // Off-thread teardown (e.g. during disable()): skip raw GL delete calls on the wrong thread.
            auto& io                   = ImGui::GetIO();
            io.BackendRendererUserData = nullptr;
            io.BackendRendererName     = nullptr;
            ImGui::DestroyContext(mImguiContext);
        }
        mImguiContext = nullptr;
    }

    mImguiInitialized = false;
#if defined(__ANDROID__)
    mBoundEglContext = EGL_NO_CONTEXT;
#else
    mBoundEglContext = nullptr;
#endif
    mSoftKeyboardShown = false;
}

bool AndroidEglOverlay::isHooked() const noexcept { return mHooked.load(std::memory_order_acquire); }

uint64_t AndroidEglOverlay::frameCount() const noexcept { return mFrameCount.load(std::memory_order_relaxed); }

int AndroidEglOverlay::surfaceWidth() const noexcept { return mSurfaceWidth.load(std::memory_order_relaxed); }

int AndroidEglOverlay::surfaceHeight() const noexcept { return mSurfaceHeight.load(std::memory_order_relaxed); }

bool AndroidEglOverlay::waitForActiveDetours(int timeoutMs) const noexcept {
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (mActiveDetourDepth.load(std::memory_order_acquire) > 0) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

void AndroidEglOverlay::onActivityPause() {
    mPaused.store(true, std::memory_order_release);
    AndroidInputBridge::instance().releaseAllForPause();

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    if (mSoftKeyboardShown) {
        pl::input::hideKeyboard();
        mSoftKeyboardShown = false;
    }
#endif

    {
        std::lock_guard lock(mCaptureMutex);
        if (mCapture.pending) {
            mCapture.pending = false;
            mCapture.done    = true;
            mCapture.ok      = false;
        }
    }
    mCaptureCv.notify_all();
}

void AndroidEglOverlay::onActivityResume() { mPaused.store(false, std::memory_order_release); }

bool AndroidEglOverlay::captureNextFrameRgba(
    std::vector<uint8_t>& outRgba,
    int&                  outW,
    int&                  outH,
    int                   timeoutMs,
    bool                  captureBeforeUi
) {
    if (!mHooked.load(std::memory_order_acquire) || mPaused.load(std::memory_order_acquire)) {
        return false;
    }

    std::lock_guard  reqLock(mCaptureRequestMutex);
    std::unique_lock lock(mCaptureMutex);
    mCapture.rgba.clear();
    mCapture.width    = 0;
    mCapture.height   = 0;
    mCapture.ok       = false;
    mCapture.done     = false;
    mCapture.beforeUi = captureBeforeUi;
    mCapture.pending  = true;

    bool const completed = mCaptureCv.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&]() {
        return mCapture.done || !mHooked.load(std::memory_order_acquire) || mPaused.load(std::memory_order_acquire);
    });
    if (!completed || !mCapture.done || !mCapture.ok) {
        mCapture.pending = false;
        return false;
    }

    outRgba = std::move(mCapture.rgba);
    outW    = mCapture.width;
    outH    = mCapture.height;
    return true;
}

bool AndroidEglOverlay::consumeCapturedReplayThumbnailRgba(
    std::vector<uint8_t>& outRgba,
    int&                  outW,
    int&                  outH,
    int                   waitMs
) {
    std::unique_lock lock(mThumbnailCaptureMutex);
    if (waitMs > 0 && mThumbnailCapturePending && !mThumbnailCaptureReady) {
        (void)mThumbnailCaptureCv.wait_for(lock, std::chrono::milliseconds(waitMs), [&]() {
            return mThumbnailCaptureReady || !mHooked.load(std::memory_order_acquire)
                || mPaused.load(std::memory_order_acquire);
        });
    }
    if (!mThumbnailCaptureReady || mThumbnailCaptureW <= 0 || mThumbnailCaptureH <= 0
        || mThumbnailCaptureRgba.empty()) {
        mThumbnailCapturePending = false;
        return false;
    }
    outRgba                  = std::move(mThumbnailCaptureRgba);
    outW                     = mThumbnailCaptureW;
    outH                     = mThumbnailCaptureH;
    mThumbnailCaptureW       = 0;
    mThumbnailCaptureH       = 0;
    mThumbnailCaptureReady   = false;
    mThumbnailCapturePending = false;
    return true;
}

void AndroidEglOverlay::requestReplayThumbnailCapture() {
    std::lock_guard lock(mThumbnailCaptureMutex);
    mThumbnailCaptureReady = false;
    mThumbnailCaptureRgba.clear();
    mThumbnailCaptureW       = 0;
    mThumbnailCaptureH       = 0;
    mThumbnailCapturePending = true;
}

bool AndroidEglOverlay::saveReplayThumbnail(std::filesystem::path const& output) {
    std::vector<uint8_t> rgba;
    int                  w = 0;
    int                  h = 0;

    {
        std::unique_lock lock(mThumbnailCaptureMutex);
        if (mThumbnailCapturePending && !mThumbnailCaptureReady) {
            (void)mThumbnailCaptureCv.wait_for(lock, std::chrono::milliseconds(1000), [&]() {
                return mThumbnailCaptureReady || !mHooked.load(std::memory_order_acquire)
                    || mPaused.load(std::memory_order_acquire);
            });
        }
        if (mThumbnailCaptureReady && mThumbnailCaptureW > 0 && mThumbnailCaptureH > 0
            && !mThumbnailCaptureRgba.empty()) {
            rgba                   = std::move(mThumbnailCaptureRgba);
            w                      = mThumbnailCaptureW;
            h                      = mThumbnailCaptureH;
            mThumbnailCaptureReady = false;
        }
        mThumbnailCapturePending = false;
    }

    if (rgba.empty() && !captureNextFrameRgba(rgba, w, h, 1500, true)) {
        return false;
    }
    if (w <= 0 || h <= 0 || rgba.size() < static_cast<size_t>(w) * static_cast<size_t>(h) * 4u) {
        return false;
    }

    visuals::CapturedFrame frame{};
    frame.width       = static_cast<uint32_t>(w);
    frame.height      = static_cast<uint32_t>(h);
    frame.rowPitch    = frame.width * 4u;
    frame.pixelFormat = visuals::FramePixelFormat::Rgba8;
    frame.pixels.resize(rgba.size());
    std::memcpy(frame.pixels.data(), rgba.data(), rgba.size());
    return visuals::writeReplayThumbnailPng(output, frame, 640, 360);
}

void* AndroidEglOverlay::acquireReplayThumbnailTexture(std::filesystem::path const& path) {
#if defined(__ANDROID__)
    if (!mImguiInitialized || mBoundEglContext == EGL_NO_CONTEXT || ::eglGetCurrentContext() != mBoundEglContext) {
        return nullptr;
    }

    std::string const keyStr = path.generic_string();
    auto const        found  = mThumbnailTextures.find(keyStr);
    if (found != mThumbnailTextures.end()) {
        found->second.lastUsedFrame = mFrameCount.load(std::memory_order_relaxed);
        return reinterpret_cast<void*>(static_cast<uintptr_t>(found->second.texId));
    }

    if (mThumbnailUploadsThisFrame >= kMaxThumbnailsPerFrame) {
        return nullptr;
    }

    auto const decoded = mThumbnailLoader.request(path);
    if (!decoded || decoded->width == 0 || decoded->height == 0 || decoded->rgba.empty()) {
        return nullptr;
    }

    evictOldestThumbnailIfNeeded();

    GLuint texId = 0;
    glGenTextures(1, &texId);
    if (texId == 0) {
        return nullptr;
    }

    GLint prevTex    = 0;
    GLint prevUnpack = 4;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &prevUnpack);

    glBindTexture(GL_TEXTURE_2D, texId);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    if (prevUnpack != 4) {
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    }
    glTexImage2D(
        GL_TEXTURE_2D,
        0,
        GL_RGBA8,
        static_cast<GLsizei>(decoded->width),
        static_cast<GLsizei>(decoded->height),
        0,
        GL_RGBA,
        GL_UNSIGNED_BYTE,
        decoded->rgba.data()
    );

    if (prevUnpack != 4) {
        glPixelStorei(GL_UNPACK_ALIGNMENT, prevUnpack);
    }
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));

    mThumbnailTextures.emplace(
        keyStr,
        GlThumbnailTexture{static_cast<unsigned int>(texId), mFrameCount.load(std::memory_order_relaxed)}
    );
    ++mThumbnailUploadsThisFrame;
    return reinterpret_cast<void*>(static_cast<uintptr_t>(texId));
#else
    (void)path;
    return nullptr;
#endif
}

void AndroidEglOverlay::evictOldestThumbnailIfNeeded() {
    while (mThumbnailTextures.size() >= kMaxThumbnailTextures) {
        auto oldest = std::min_element(
            mThumbnailTextures.begin(),
            mThumbnailTextures.end(),
            [](auto const& a, auto const& b) { return a.second.lastUsedFrame < b.second.lastUsedFrame; }
        );
        if (oldest == mThumbnailTextures.end()) break;
#if defined(__ANDROID__)
        GLuint id = static_cast<GLuint>(oldest->second.texId);
        if (id != 0) {
            glDeleteTextures(1, &id);
        }
#endif
        mThumbnailTextures.erase(oldest);
    }
}

void AndroidEglOverlay::clearThumbnailTextures(bool deleteGlObjects) {
#if defined(__ANDROID__)
    if (deleteGlObjects) {
        for (auto const& [key, entry] : mThumbnailTextures) {
            (void)key;
            GLuint id = static_cast<GLuint>(entry.texId);
            if (id != 0) {
                glDeleteTextures(1, &id);
            }
        }
    }
#else
    (void)deleteGlObjects;
#endif
    mThumbnailTextures.clear();
}

void AndroidEglOverlay::serviceCaptureRequest(int width, int height, bool beforeUiStage) {
    std::lock_guard lock(mCaptureMutex);
    if (!mCapture.pending || mCapture.beforeUi != beforeUiStage) {
        return;
    }

    mCapture.ok     = readDefaultFramebufferRgba(width, height, mCapture.rgba);
    mCapture.width  = mCapture.ok ? width : 0;
    mCapture.height = mCapture.ok ? height : 0;
    mCapture.pending = false;
    mCapture.done    = true;
    mCaptureCv.notify_all();
}

void AndroidEglOverlay::servicePendingThumbnail(int width, int height) {
    bool shouldCapture = false;
    {
        std::lock_guard lock(mThumbnailCaptureMutex);
        shouldCapture = mThumbnailCapturePending;
    }
    if (!shouldCapture) return;

    std::vector<uint8_t> rgba;
    bool const           ok = readDefaultFramebufferRgba(width, height, rgba);
    {
        std::lock_guard lock(mThumbnailCaptureMutex);
        if (mThumbnailCapturePending) {
            mThumbnailCapturePending = false;
            mThumbnailCaptureReady   = ok;
            mThumbnailCaptureW       = ok ? width : 0;
            mThumbnailCaptureH       = ok ? height : 0;
            mThumbnailCaptureRgba    = std::move(rgba);
        }
    }
    mThumbnailCaptureCv.notify_all();
}

void AndroidEglOverlay::ensureImGuiInitialized() {
    if (!mImguiContext) {
        mImguiContext = ImGui::CreateContext();
        ImGui::SetCurrentContext(mImguiContext);
        auto& io               = ImGui::GetIO();
        io.IniFilename         = nullptr;
        io.LogFilename         = nullptr;
        io.BackendPlatformName = "playback_android_egl";
        io.ConfigFlags        |= ImGuiConfigFlags_IsTouchScreen;

        loadReplayUIFonts();
        editor::ui::theme::apply();
        editor::ui::ReplayEditor::getInstance().initialize();
        mLastFrameTime = std::chrono::steady_clock::now();
    } else {
        ImGui::SetCurrentContext(mImguiContext);
    }

#if defined(__ANDROID__)
    EGLContext const currentCtx = ::eglGetCurrentContext();
    if (currentCtx == EGL_NO_CONTEXT) {
        return;
    }
    if (!mImguiInitialized || mBoundEglContext != currentCtx) {
        clearThumbnailTextures(false);
        mThumbnailLoader.reset();
        if (mImguiInitialized && ImGui::GetIO().BackendRendererUserData != nullptr) {
            ImGui_ImplOpenGL3_Shutdown();
        }
        mImguiInitialized = false;
        if (ImGui_ImplOpenGL3_Init("#version 300 es")) {
            mImguiInitialized = true;
            mBoundEglContext  = currentCtx;
        } else {
            mBoundEglContext = EGL_NO_CONTEXT;
        }
    }
#endif
}

void AndroidEglOverlay::renderImGuiFrame(int width, int height) {
#if defined(__ANDROID__)
    FrameRenderCallback cb;
    {
        std::lock_guard lock(mCallbackMutex);
        cb = mFrameRenderCallback;
    }
    if (!cb) {
        return;
    }

    ensureImGuiInitialized();
    if (!mImguiInitialized) {
        return;
    }

    float const w        = static_cast<float>(width);
    float const h        = static_cast<float>(height);
    float const dpiScale = std::clamp(std::min(w / 960.0f, h / 540.0f), 1.0f, 2.25f);
    float const uiScale  = editor::ui::calculateReplayUIScale(editor::ui::currentUiScaleTier(), h);

    auto& io                   = ImGui::GetIO();
    io.DisplaySize             = ImVec2(w, h);
    io.DisplayFramebufferScale = ImVec2(1.0f, 1.0f);

    auto const now = std::chrono::steady_clock::now();
    float const dt = std::chrono::duration<float>(now - mLastFrameTime).count();
    mLastFrameTime = now;
    io.DeltaTime   = std::clamp(dt, 1.0f / 240.0f, 0.25f);

    auto& style         = ImGui::GetStyle();
    style.FontSizeBase  = editor::ui::kBaseFontSize;
    style.FontScaleMain = uiScale;

    AndroidInputBridge::instance().drainFrameToImGui(io, w, h, dpiScale, monotonicNowMs());

    core::ui::DisplayMetrics dm{};
    dm.framebufferWidth  = w;
    dm.framebufferHeight = h;
    dm.dpiScale          = dpiScale;
    dm.userScale         = uiScale;
    dm.setInputCapabilities(core::ui::globalInputModeTracker().capabilities());
    dm.preference        = editor::ui::currentLayoutPreference();
    dm.safeArea          = safeAreaInsets();
    auto const tokens    = core::ui::buildUiTokens(dm, uiScale);
    editor::ui::setCurrentDisplayMetrics(dm);
    editor::ui::setCurrentUiTokens(tokens);
    editor::ui::metrics::setActiveTokens(tokens);

    mThumbnailUploadsThisFrame = 0;
    mThumbnailLoader.beginFrame();
    ImGui_ImplOpenGL3_NewFrame();
    ImGui::NewFrame();

    cb(width, height, dpiScale);

#if defined(PLAYBACK_ANDROID_PRELOADER)
    bool const wantSoftKeyboard = tokens.autoSoftKeyboard && io.WantTextInput;
    if (wantSoftKeyboard != mSoftKeyboardShown) {
        if (wantSoftKeyboard) {
            pl::input::showKeyboard();
        } else {
            pl::input::hideKeyboard();
        }
        mSoftKeyboardShown = wantSoftKeyboard;
    }
#endif

    ImGui::Render();
    mThumbnailLoader.endFrame();

    GLint     prevDrawFbo = 0;
    GLint     prevReadFbo = 0;
    GLboolean prevColorMask[4]{GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE};
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prevDrawFbo);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prevReadFbo);
    glGetBooleanv(GL_COLOR_WRITEMASK, prevColorMask);

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());

    glColorMask(prevColorMask[0], prevColorMask[1], prevColorMask[2], prevColorMask[3]);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(prevDrawFbo));
    glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(prevReadFbo));
#else
    (void)width;
    (void)height;
#endif
}

unsigned int AndroidEglOverlay::onEglSwapBuffers(void* dpy, void* surface) {
    DetourDepthGuard depthGuard(mActiveDetourDepth);

    auto orig = reinterpret_cast<EglSwapBuffersFn>(loadOrigPtr(mOrigEglSwapBuffers));
    if (!mHooked.load(std::memory_order_acquire) || mPaused.load(std::memory_order_acquire)) {
        return orig ? orig(dpy, surface) : 0u;
    }

#if defined(__ANDROID__)
    int w = 0;
    int h = 0;
    if (dpy != nullptr && surface != nullptr) {
        EGLDisplay eglDpy  = static_cast<EGLDisplay>(dpy);
        EGLSurface eglSurf = static_cast<EGLSurface>(surface);
        if (::eglQuerySurface(eglDpy, eglSurf, EGL_WIDTH, &w) == EGL_TRUE && w > 0) {
            mSurfaceWidth.store(w, std::memory_order_relaxed);
        }
        if (::eglQuerySurface(eglDpy, eglSurf, EGL_HEIGHT, &h) == EGL_TRUE && h > 0) {
            mSurfaceHeight.store(h, std::memory_order_relaxed);
        }
    }

    EGLContext currentCtx = ::eglGetCurrentContext();
    if (currentCtx != EGL_NO_CONTEXT && w > 0 && h > 0) {
        if (mImguiInitialized && currentCtx != mBoundEglContext) {
            ports::logInfo("AndroidEglOverlay: EGLContext changed; reinitializing ImGui OpenGL3 backend");
            clearThumbnailTextures(false);
            mThumbnailLoader.reset();
            if (mImguiContext) {
                ImGui::SetCurrentContext(mImguiContext);
                if (ImGui::GetIO().BackendRendererUserData != nullptr) {
                    ImGui_ImplOpenGL3_Shutdown();
                }
                if (ImGui_ImplOpenGL3_Init("#version 300 es")) {
                    mBoundEglContext  = currentCtx;
                    mImguiInitialized = true;
                } else {
                    mBoundEglContext  = EGL_NO_CONTEXT;
                    mImguiInitialized = false;
                }
            } else {
                mBoundEglContext  = EGL_NO_CONTEXT;
                mImguiInitialized = false;
            }
        }

        servicePendingThumbnail(w, h);
        serviceCaptureRequest(w, h, true);
        renderImGuiFrame(w, h);
        serviceCaptureRequest(w, h, false);
    }
#endif

    mFrameCount.fetch_add(1, std::memory_order_relaxed);
    return orig ? orig(dpy, surface) : 0u;
}

} // namespace playback::platform::android

#if defined(PLAYBACK_ANDROID_PRELOADER)

namespace playback::editor::graphics {

IOverlayRenderer& overlayRenderer() { return platform::android::AndroidEglOverlay::instance(); }

bool isTimelineRenderingEnabled() { return platform::android::AndroidEglOverlay::instance().isHooked(); }

bool isD3D12RendererActive() { return false; }

bool hookD3D12(bool enable) {
    if (enable) {
        return platform::android::AndroidEglOverlay::instance().installHook();
    }
    platform::android::AndroidEglOverlay::instance().uninstallHook();
    return true;
}

bool hookRendererInit(bool enable) {
    (void)enable;
    return true;
}

bool waitForActiveDetours() {
    return platform::android::AndroidEglOverlay::instance().waitForActiveDetours();
}

} // namespace playback::editor::graphics

#endif // defined(PLAYBACK_ANDROID_PRELOADER)
