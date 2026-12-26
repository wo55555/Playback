#if defined(PLAYBACK_ANDROID_PRELOADER)
#include "playback/Playback.h"
#include "playback/core/i18n/I18n.h"
#include "playback/editor/ui/EditorRootView.h"
#include "playback/platform/android/AndroidJniBridge.h"
#include "playback/platform/android/AndroidRuntimeBootstrap.h"
#include "playback/platform/android/input/AndroidInputBridge.h"
#include "playback/platform/android/mc/Context.h"
#include "playback/platform/android/renderer/AndroidEglOverlay.h"
#include "playback/platform/android/renderer/AndroidFilePickerOverlay.h"
#include "playback/platform/android/renderer/AndroidHudOverlay.h"
#include "playback/platform/android/runtime/AndroidGameAnchors.h"
#include "playback/state/EditorContext.h"
#include "playback/utils/Log.h"

#include <algorithm>
#include <android/looper.h>
#include <imgui.h>
#include <pl/Mod.hpp>
#include <sys/timerfd.h>
#include <unistd.h>

namespace playback::platform::android {
[[nodiscard]] bool suppressOverlayForGameScreen();
[[nodiscard]] bool suppressEditorOverlayForPolicy();

class PlaybackAndroidMod final {
public:
    static PlaybackAndroidMod& instance() {
        // PreLoader can retry disable. Never destruct callback targets at process exit.
        static auto& mod = *new PlaybackAndroidMod;
        return mod;
    }

    bool load(pl::mod::ModContext& ctx) {
        std::lock_guard lock(mLifecycle);
        if (mPhase != Phase::Idle) return false;
        try {
            auto root = std::filesystem::path(ctx.modRootPath());
            playback::game::setModDirectory(root);
            if (root.empty()) return false;
            mBootstrap.configure(ctx.javaVm());
            prefetchAndroidGameAnchorsAsync();
            auto result = i18n::loadDirectory(root / "lang", game::system::activeLocale(mContext));
            if (!result.ok) log::warn(mContext, "Android i18n: {}", result.error);
            return true;
        } catch (...) { return false; }
    }

    bool enable(pl::mod::ModContext& ctx) {
        std::lock_guard lock(mLifecycle);
        if (mPhase == Phase::Stopping && !teardown()) return false;
        if (mPhase != Phase::Idle) return true;
        mPhase = Phase::Surface;
        try {
            mBootstrap.configure(ctx.javaVm());
            if (!mBootstrap.installSurface([this](int w, int h, float scale) { frame(w, h, scale); }))
                return rollback("surface hooks");
            return defer() || installRuntime();
        } catch (...) { return rollback("platform setup"); }
    }

    bool disable(pl::mod::ModContext&) {
        std::lock_guard lock(mLifecycle);
        return teardown();
    }
    bool unload(pl::mod::ModContext& ctx) { return disable(ctx); }

private:
    enum class Phase { Idle, Surface, Starting, Running, Stopping };

    // Yield initial focus events before detours; keep the looper for startup rollback.
    bool defer() {
        auto* looper = ALooper_forThread();
        if (!looper) return false;
        int fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
        if (fd < 0) return false;
        itimerspec timer{};
        timer.it_value.tv_nsec = 10000000;
        timer.it_interval.tv_nsec = 50000000;
        if (timerfd_settime(fd, 0, &timer, nullptr) != 0
            || ALooper_addFd(looper, fd, ALOOPER_POLL_CALLBACK, ALOOPER_EVENT_INPUT, onTimer, this) < 0) {
            ::close(fd);
            return false;
        }
        ALooper_acquire(looper);
        mLooper = looper;
        mTimer = fd;
        return true;
    }

    static int onTimer(int fd, int events, void* data) {
        auto& self = *static_cast<PlaybackAndroidMod*>(data);
        std::lock_guard lock(self.mLifecycle);
        if (fd != self.mTimer) return 0;
        uint64_t count{};
        if (!(events & ALOOPER_EVENT_INPUT) || TEMP_FAILURE_RETRY(::read(fd, &count, sizeof count)) <= 0) {
            self.rollback("looper");
            return 0;
        }
        if (self.mPhase == Phase::Surface) self.installRuntime();
        if (self.mPhase == Phase::Starting || (self.mPhase == Phase::Stopping && !self.mPlayback.isSettled())) return 1;
        if (self.mPhase == Phase::Stopping) self.teardown();
        self.cancelTimer();
        return 0;
    }

    void cancelTimer() {
        if (!mLooper) return;
        ALooper_removeFd(mLooper, mTimer);
        ::close(std::exchange(mTimer, -1));
        ALooper_release(std::exchange(mLooper, nullptr));
    }

    bool installRuntime() {
        try {
            if (mBootstrap.installRuntime([this] { update(); })) {
                game::runtime().setTickCallback([this](int delta, uint32_t) {
                    auto const guard = game::currentGuard(mContext);
                    game::WorldGuard published;
                    {
                        std::lock_guard lock(mContext.mutex);
                        published = mContext.session.guard;
                    }
                    if (guard != published)
                        mc::dispatchSessionChanged(mContext, game::client::sessionState(mContext));
                    mTickGuard = guard;
                    mTickStartNs = game::system::steadyNowNs(mContext);
                    return mc::dispatchClientTick(mContext, {++mContext.clientTick, delta * .05, mTickStartNs, guard, {}});
                });
                mPhase = Phase::Starting;
                return true;
            }
        } catch (...) {}
        return rollback("runtime hooks");
    }

    void update() {
        // Never wait for an unload that may itself be fencing this detour.
        std::unique_lock lock(mLifecycle, std::try_to_lock);
        if (!lock) return;
        try {
            if (mPhase == Phase::Starting) {
                {
                    std::lock_guard contextLock(mContext.mutex);
                    mContext.lastCapabilitiesLogKey.clear();
                }
                auto status = mPlayback.start();
                if (auto* error = game::errorOf(status)) {
                    mPhase = Phase::Stopping;
                    log::error(mContext, "Android start failed at {}: {}", error->primitive, error->reason);
                    return;
                }
                if (auto binding = mPlayback.editorBinding()) {
                    // start() has already made the editor available to frame().
                    std::lock_guard renderLock(mRender);
                    binding->editorRoot.setCameraProviders({
                        [] { return game::runtime().currentRenderCameraProjection(); },
                        [] { return game::runtime().currentRendererCameraState(); },
                    });
                    std::lock_guard contextLock(mContext.mutex);
                    mContext.editorContext = &binding->editorContext;
                }
                mPhase = Phase::Running;
                mLastSession = {};
                mTickStartNs = 0;
                log::info(mContext, "PLAYBACK_ANDROID_READY generation={}", mPlayback.generation());
            }
            if (mPhase == Phase::Stopping) return pumpStop();
            if (mPhase != Phase::Running) return;
            auto session = game::client::sessionState(mContext);
            bool ready = AndroidEglOverlay::instance().isEglReady();
            bool launch = game::runtime().canLaunchReplayWorld();
            if (session.guard != mLastSession.guard || session.networkReady != mLastSession.networkReady
                || ready != mEglReady || launch != mLaunchReady) {
                mc::dispatchSessionChanged(mContext, session);
                mEglReady = ready;
                mLaunchReady = launch;
            }
            auto now = game::system::steadyNowNs(mContext);
            if (mTickStartNs && session.guard == mTickGuard && now > mTickStartNs) {
                constexpr float tickNs = 50'000'000.f;
                auto const fraction = static_cast<float>(now - mTickStartNs) / tickNs;
                mc::dispatchLocalViewFrame(mContext, std::clamp(fraction, 0.f, 1.f));
            }
            updateHudOverlay(mPlayback, session);
            mLastSession = std::move(session);
            mc::dispatchClientUpdate(mContext, {now, mLastSession.guard});
            std::lock_guard contextLock(mContext.mutex);
            if (mContext.editorContext && mContext.simulation.joined)
                mContext.seekPending = mContext.editorContext->previewFlags().seekPending;
        } catch (...) {
            mPhase = Phase::Stopping;
            requestStop();
        }
    }

    void releaseRender() {
        if (mPlayback.renderReleaseRequested())
            mPlayback.renderReleased(game::render::releaseRenderResources(mContext));
    }

    void frame(int width, int height, float scale) {
        std::lock_guard lock(mRender);
        releaseRender();
        if (!mPlayback.isRunning() || width <= 0 || height <= 0) return;
        game::runtime().setViewportDimensions(width, height);
        game::runtime().useSubmittedCameraProjection();
        auto& input = AndroidInputBridge::instance();
        if (suppressOverlayForGameScreen()) {
            input.setOverlayHitRects({}, false);
            input.onUiVisibleChanged(false);
            return;
        }
        if (!suppressEditorOverlayForPolicy()) {
            mPlayback.draw({static_cast<uint32_t>(width), static_cast<uint32_t>(height), scale}, ImGui::GetIO().DeltaTime);
        }
        drawHudOverlay(width, height, scale);
        filePickerOverlay().draw(width, height, scale);
        auto rects = collectOverlayHitRects();
        bool const modal = isOverlayModalActive();
        input.setOverlayHitRects(rects, modal);
        input.onUiVisibleChanged(modal || !rects.empty());
    }

    void requestStop() noexcept {
        {
            std::lock_guard lock(mContext.mutex);
            mContext.editorContext = nullptr;
            mContext.seekPending.reset();
        }
        (void)mPlayback.requestStop();
    }

    void pumpStop() {
        if (mPlayback.isSettled()) return;
        std::unique_lock lock(mRender, std::try_to_lock);
        if (!lock) return;
        filePickerOverlay().cancelActive();
        (void)mPlayback.stop();
        // Without EGL frames, release receipts and hooks while holding mRender.
        if (!AndroidEglOverlay::instance().isEglReady() && mPlayback.renderReleaseRequested()) {
            releaseRender();
            (void)mPlayback.stop();
        }
    }

    bool rollback(char const* stage) {
        log::error(mContext, "Playback Android enable failed at {}; rolling back", stage);
        (void)teardown();
        return false;
    }

    bool teardown() noexcept {
        if (mPhase == Phase::Idle) return true;
        mPhase = Phase::Stopping;
        requestStop();
        try {
            if (game::runtime().isOnGameThread()) pumpStop();
            if (!mPlayback.isSettled()) {
                if (!mLooper) (void)defer();
                return false;
            }
            cancelTimer();
            if (!mBootstrap.shutdown()) return false;
            mPhase = Phase::Idle;
            return true;
        } catch (...) { return false; }
    }

    game::Context& mContext{game::activeContext()};
    Playback mPlayback{mContext};
    AndroidRuntimeBootstrap mBootstrap;
    std::mutex mLifecycle, mRender;
    Phase mPhase{Phase::Idle};
    ALooper* mLooper{};
    int mTimer{-1};
    game::SessionState mLastSession;
    game::WorldGuard mTickGuard{};
    int64_t mTickStartNs{};
    bool mEglReady{}, mLaunchReady{};
};

} // namespace playback::platform::android

// PreLoader 0.2.2 resolves PLGetModRegistration by name, even in hidden-visibility builds.
#pragma GCC visibility push(default)
PL_REGISTER_MOD(
    playback::platform::android::PlaybackAndroidMod,
    playback::platform::android::PlaybackAndroidMod::instance()
)
#pragma GCC visibility pop
#endif
