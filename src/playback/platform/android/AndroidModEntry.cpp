#if defined(PLAYBACK_ANDROID_PRELOADER)

#include "playback/app/EditorRuntimeHost.h"
#include "playback/app/Playback.h"
#include "playback/app/PlaybackUiHost.h"
#include "playback/audio/AudioHooks.h"
#include "playback/audio/AvAudioDecoder.h"
#include "playback/audio/ExportAudioCapture.h"
#include "playback/audio/ExternalAudioCache.h"
#include "playback/audio/ExternalAudioPreview.h"
#include "playback/configuration/Config.h"
#include "playback/core/i18n/I18n.h"
#include "playback/core/recording/RecordingEngine.h"
#include "playback/core/replay/GameRuntimeReplayBackend.h"
#include "playback/core/replay/LegacyReplayLoader.h"
#include "playback/core/replay/ReplayEngine.h"
#include "playback/core/replay/ReplaySampleTime.h"
#include "playback/core/replay/SeekFreezeController.h"
#include "playback/core/ui/FloatingPillModel.h"
#include "playback/core/ui/OverlayFramePolicy.h"
#include "playback/core/ui/RecordingHudModel.h"
#include "playback/core/util/PathUtf8.h"
#include "playback/editor/graphics/CameraRenderHooks.h"
#include "playback/editor/graphics/SeekFreezeHooks.h"
#include "playback/editor/input/EditorInput.h"
#include "playback/editor/ui/EditorRootView.h"
#include "playback/exporting/EncoderDetection.h"
#include "playback/exporting/ExportPresets.h"
#include "playback/exporting/FfmpegVideoWriter.h"
#include "playback/exporting/FrameWorkerPool.h"
#include "playback/exporting/PngSequenceWriter.h"
#include "playback/exporting/ReplayExportService.h"
#include "playback/exporting/SoftwareOfflineRender.h"
#include "playback/game/Client.h"
#include "playback/integration/CompatClock.h"
#include "playback/io/ReplayLibrary.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/packet/PacketLifecycle.h"
#include "playback/platform/android/AndroidPlatformHost.h"
#include "playback/platform/android/audio/AndroidAAudioOutput.h"
#include "playback/platform/android/audio/AndroidAudioHooks.h"
#include "playback/platform/android/audio/AndroidFmodGainStage.h"
#include "playback/platform/android/input/AndroidInputBridge.h"
#include "playback/platform/android/mc/AndroidProviderBindings.h"
#include "playback/platform/android/renderer/AndroidEglOverlay.h"
#include "playback/platform/android/renderer/AndroidExportFrameCapture.h"
#include "playback/platform/android/renderer/AndroidHudOverlay.h"
#include "playback/platform/android/runtime/AndroidActivityLifecycleHook.h"
#include "playback/platform/android/runtime/AndroidGameAnchors.h"
#include "playback/platform/android/runtime/AndroidGameRuntime.h"
#include "playback/platform/android/runtime/AndroidGameRuntimePort.h"
#include "playback/platform/android/runtime/AndroidNativePacketCodec.h"
#include "playback/platform/io/LibzipArchive.h"
#include "playback/platform/io/StbImageCodec.h"
#include "playback/ports/AudioFileDecoder.h"
#include "playback/ports/GameAudioGainStage.h"
#include "playback/ports/IPreferencesStore.h"
#include "playback/ports/IRecordingSession.h"
#include "playback/ports/ImageCodec.h"
#include "playback/ports/PacketCodec.h"
#include "playback/ports/PcmAudioOutput.h"
#include "playback/ports/PlatformHost.h"
#include "playback/ports/ScopedPortRegistration.h"
#include "playback/ports/ZipArchive.h"
#include "playback/profiles/TargetProfile.h"
#include "playback/screen/RecordControlsHooks.h"
#include "playback/state/EditorContext.h"
#include "playback/state/EditorController.h"
#include "playback/state/EditorLayoutStore.h"
#include "playback/state/editor/EditorViewModel.h"
#include "playback/visuals/ReplayEntityVisibility.h"
#include "playback/visuals/ReplayHudVisibility.h"
#include "playback/visuals/ReplayWorldEnvHooks.h"
#include "playback/visuals/ReplayWorldEnvState.h"

#include "imgui.h"

#include <pl/Mod.hpp>

#include <android/looper.h>
#include <dlfcn.h>
#include <jni.h>
#include <sys/timerfd.h>
#include <unistd.h>

extern "C" {
#include <libavcodec/jni.h>
}

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

namespace playback::platform::android {

namespace {

void setHudContextActiveFromState(state::EditorState const& state) noexcept {
    bool const active = state.editorVisible || exporting::isExportActive(state.exportStatus.state);
    visuals::setReplayHudContextActive(active);
}

void registerAvJniJavaVm(void* suppliedVm) {
    static std::once_flag sOnce;
    std::call_once(sOnce, [suppliedVm]() {
        if (suppliedVm) {
            av_jni_set_java_vm(suppliedVm, nullptr);
            return;
        }
        using GetCreatedJavaVMsFn = jint (*)(JavaVM**, jsize, jsize*);
        auto* fn                  = reinterpret_cast<GetCreatedJavaVMsFn>(dlsym(RTLD_DEFAULT, "JNI_GetCreatedJavaVMs"));
        if (!fn) {
            for (char const* libName : {"libnativehelper.so", "libart.so"}) {
                if (void* handle = dlopen(libName, RTLD_NOLOAD)) {
                    fn = reinterpret_cast<GetCreatedJavaVMsFn>(dlsym(handle, "JNI_GetCreatedJavaVMs"));
                    dlclose(handle);
                    if (fn) {
                        break;
                    }
                }
            }
        }
        if (!fn) {
            return;
        }
        JavaVM* vm    = nullptr;
        jsize   count = 0;
        if (fn(&vm, 1, &count) == JNI_OK && vm != nullptr && count > 0) {
            av_jni_set_java_vm(vm, nullptr);
        }
    });
}

class AndroidRecordingSessionAdapter final : public playback::ports::IRecordingSession {
public:
    AndroidRecordingSessionAdapter(
        std::weak_ptr<std::atomic<bool>>  alive,
        core::recording::RecordingEngine* recordingEngine,
        core::replay::ReplayEngine*       replaySession
    )
    : mAlive(std::move(alive)),
      mRecordingEngine(recordingEngine),
      mReplaySession(replaySession) {}

    [[nodiscard]] bool isReplayMode() const override {
        auto const alive = mAlive.lock();
        if (!alive || !alive->load(std::memory_order_acquire)) {
            return true;
        }
        return !mReplaySession || mReplaySession->isActive() || mReplaySession->isReplayWorldTransitioning();
    }

    [[nodiscard]] bool isActive() const override {
        auto const alive = mAlive.lock();
        if (!alive || !alive->load(std::memory_order_acquire)) {
            return false;
        }
        return mRecordingEngine && mRecordingEngine->isRecording();
    }

    [[nodiscard]] bool hasPendingRecording() const override {
        auto const alive = mAlive.lock();
        if (!alive || !alive->load(std::memory_order_acquire)) {
            return false;
        }
        return mRecordingEngine && mRecordingEngine->hasPendingRecording();
    }

    [[nodiscard]] std::string pendingRecordingName() const override {
        auto const alive = mAlive.lock();
        if (!alive || !alive->load(std::memory_order_acquire)) {
            return {};
        }
        return mRecordingEngine ? mRecordingEngine->pendingRecordingName() : std::string{};
    }

    bool savePendingRecording(std::string_view name) override {
        auto const alive = mAlive.lock();
        if (!alive || !alive->load(std::memory_order_acquire)) {
            return false;
        }
        return mRecordingEngine && mRecordingEngine->savePendingRecording(name);
    }

    void discard() override {
        auto const alive = mAlive.lock();
        if (!alive || !alive->load(std::memory_order_acquire)) {
            return;
        }
        if (mRecordingEngine) {
            (void)mRecordingEngine->discard();
        }
    }

    void discardPendingRecording() override {
        auto const alive = mAlive.lock();
        if (!alive || !alive->load(std::memory_order_acquire)) {
            return;
        }
        if (mRecordingEngine) {
            (void)mRecordingEngine->discardPendingRecording();
        }
    }

private:
    std::weak_ptr<std::atomic<bool>>  mAlive;
    core::recording::RecordingEngine* mRecordingEngine{nullptr};
    core::replay::ReplayEngine*       mReplaySession{nullptr};
};

class AndroidCompatRecorderSource final : public integration::ICompatRecorderSource {
public:
    explicit AndroidCompatRecorderSource(core::recording::RecordingEngine& engine) noexcept : mEngine(engine) {}

    [[nodiscard]] bool isRecordingActive() const noexcept override { return mEngine.isActive(); }

    [[nodiscard]] bool isRecordingPaused() const noexcept override { return mEngine.isPaused(); }

    [[nodiscard]] int64_t recordingCurrentTick() const noexcept override { return mEngine.getCurrentTick(); }

    bool recordModData(
        std::string_view         name,
        uint32_t                 kind,
        uint32_t                 version,
        int64_t                  actorRuntimeId,
        std::span<uint8_t const> payload
    ) override {
        return mEngine.recordModData(name, kind, version, actorRuntimeId, payload);
    }

private:
    core::recording::RecordingEngine& mEngine;
};

} // namespace

class PlaybackAndroidMod {
public:
    static PlaybackAndroidMod& instance() {
        // Only successful disable/unload may destroy callback targets. Static destruction
        // cannot be cancelled when a detour is still using this object at process exit.
        static auto& mod = *new PlaybackAndroidMod;
        return mod;
    }

    bool load(pl::mod::ModContext& ctx) {
        if (mDisablePending.load(std::memory_order_acquire)) {
            ports::logError("Playback cannot reload until Android disable succeeds");
            return false;
        }
        mModId            = ctx.id();
        mModDir           = ctx.modRootPath();
        mHost             = std::make_unique<AndroidPlatformHost>(mModDir, &ctx.logger());
        mZipArchive       = std::make_unique<io::LibzipArchive>();
        mImageCodec       = std::make_unique<io::StbImageCodec>();
        mAudioFileDecoder = std::make_unique<audio::external::AvAudioFileDecoder>();
        mPreferencesStore = std::make_unique<state::FilePreferencesStore>();
        mAudioOutput      = std::make_unique<AndroidAAudioOutput>();
        mPacketCodec      = std::make_unique<AndroidNativePacketCodec>();
        mHost->setJavaVm(ctx.javaVm());
        audio::hooks::setJavaVm(ctx.javaVm());
        AndroidEglOverlay::instance().setJavaVm(ctx.javaVm());
        ports::setPlatformHost(mHost.get());
        ports::setZipArchive(mZipArchive.get());
        ports::setImageCodec(mImageCodec.get());
        ports::setAudioFileDecoder(mAudioFileDecoder.get());
        ports::setPreferencesStore(mPreferencesStore.get());
        ports::setPcmAudioOutput(mAudioOutput.get());
        ports::setPacketCodec(mPacketCodec.get());
        prefetchAndroidGameAnchorsAsync();

        if (mPreferencesStore && mHost) {
            auto const replayPrefs = mPreferencesStore->loadReplayPreferences();
            mHost->withConfigLock([&replayPrefs](configuration::Config& config) {
                config.replay.disableServerResourcePacks = replayPrefs.disableServerResourcePacks;
                config.replay.ignoredCustomPackets       = replayPrefs.ignoredCustomPackets;
            });
            packet::setIgnoredCustomPackets(replayPrefs.ignoredCustomPackets);
            screen::setRecordingIndicatorPosition(mPreferencesStore->loadRecordingIndicator());
        }

        auto const langDir = mModDir / "lang";
        if (auto res = i18n::loadDirectory(langDir, mHost->configSnapshot().locale); !res.ok) {
            mHost->log(ports::LogLevel::Warn, "Android i18n load warning: " + res.error);
        } else {
            ports::logInfo(
                "Loaded Android i18n: locales={}, entries={}, active={}",
                res.loadedLocales,
                res.loadedEntries,
                i18n::Catalog::instance().activeLocale()
            );
        }

        return true;
    }

    bool enable(pl::mod::ModContext& ctx) {
        std::lock_guard lifecycleLock(mEnableLifecycleMutex);
        bool const      pending = mDisablePending.load(std::memory_order_acquire);
        // Live hooks also report retained state. Only recover them before a fresh enable.
        if (!pending && mEnabled.load(std::memory_order_acquire)) return true;
        if ((pending || mActivityLifecycleHook.hasRetainedState() || audio::hooks::hasRetainedState()
             || AndroidInputBridge::instance().hasRetainedState() || AndroidEglOverlay::instance().hasRetainedState())
            && !teardownLocked()) {
            ports::logError("Playback cannot re-enable until Android disable succeeds");
            return false;
        }
        try {
            return beginEnable(ctx);
        } catch (...) {
            return failEnable("initial setup");
        }
    }

private:
    bool beginEnable(pl::mod::ModContext& ctx) {
        auto const start = std::chrono::steady_clock::now();
        if (!mHost) {
            if (!load(ctx)) {
                return false;
            }
        } else if (ports::tryPlatformHost() != mHost.get()) {
            ports::setPlatformHost(mHost.get());
        }
        mHost->setJavaVm(ctx.javaVm());
        audio::hooks::setJavaVm(ctx.javaVm());
        AndroidEglOverlay::instance().setJavaVm(ctx.javaVm());
        if (!mZipArchive) {
            mZipArchive = std::make_unique<io::LibzipArchive>();
        }
        if (ports::tryZipArchive() != mZipArchive.get()) {
            ports::setZipArchive(mZipArchive.get());
        }
        if (!mImageCodec) {
            mImageCodec = std::make_unique<io::StbImageCodec>();
        }
        if (ports::tryImageCodec() != mImageCodec.get()) {
            ports::setImageCodec(mImageCodec.get());
        }
        if (!mAudioFileDecoder) {
            mAudioFileDecoder = std::make_unique<audio::external::AvAudioFileDecoder>();
        }
        if (ports::tryAudioFileDecoder() != mAudioFileDecoder.get()) {
            ports::setAudioFileDecoder(mAudioFileDecoder.get());
        }
        if (!mPreferencesStore) {
            mPreferencesStore = std::make_unique<state::FilePreferencesStore>();
        }
        if (ports::tryPreferencesStore() != mPreferencesStore.get()) {
            ports::setPreferencesStore(mPreferencesStore.get());
        }
        if (!mAudioOutput) {
            mAudioOutput = std::make_unique<AndroidAAudioOutput>();
        }
        if (!ports::hasPcmAudioOutput()) {
            ports::setPcmAudioOutput(mAudioOutput.get());
        }
        if (!mPacketCodec) {
            mPacketCodec = std::make_unique<AndroidNativePacketCodec>();
        }
        if (ports::tryPacketCodec() != mPacketCodec.get()) {
            ports::setPacketCodec(mPacketCodec.get());
        }
        if (!mGameAudioGainStage) {
            mGameAudioGainStage = std::make_unique<AndroidFmodGainStage>();
        }
        ports::setGameAudioGainStage(mGameAudioGainStage.get());
        mOwned.cache = true;
        audio::external::startupAudioCache();
        mOwned.preview = true;
        audio::external::startupPreview();

        mEnabled.store(true, std::memory_order_release);
        mAlive = std::make_shared<std::atomic<bool>>(true);
        registerAvJniJavaVm(ctx.javaVm());

        auto& input  = AndroidInputBridge::instance();
        mOwned.input = true;
        input.install();
        if (!input.isInstalled()) {
            mOwned.input = input.hasRetainedState();
            return failEnable("input bridge");
        }
        auto& overlay = AndroidEglOverlay::instance();
        mOwned.egl    = true;
        if (!overlay.installHook()) {
            mOwned.egl = overlay.hasRetainedState();
            return failEnable("EGL overlay");
        }
        installLifecycleCallbacks();
        if (!mLifecycleHooked) {
            mOwned.lifecycle = mActivityLifecycleHook.hasRetainedState();
            return failEnable("activity lifecycle");
        }
        if (!scheduleDeferredEnable()) {
            return finishDeferredEnable();
        }
        ports::logInfo(
            "deferred runtime init scheduled on main Looper (enable_ms={:.2f})",
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count()
        );
        return true;
    }

    static bool armDeferredTimer(int fd, long delayMs) {
        itimerspec timer{};
        timer.it_value.tv_nsec = delayMs * 1000000L;
        return timerfd_settime(fd, 0, &timer, nullptr) == 0;
    }

    bool scheduleDeferredEnable() {
        auto* looper = ALooper_forThread();
        if (!looper) {
            return false;
        }
        std::lock_guard lock(mDeferredMutex);
        if (!mEnabled.load(std::memory_order_acquire)) {
            return false;
        }
        int const fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
        if (fd < 0) {
            return false;
        }
        ALooper_acquire(looper);
        if (!armDeferredTimer(fd, 1)
            || ALooper_addFd(looper, fd, ALOOPER_POLL_CALLBACK, ALOOPER_EVENT_INPUT, &onDeferredEnableTimer, this)
                   < 0) {
            ::close(fd);
            ALooper_release(looper);
            return false;
        }
        mDeferredLooper = looper;
        mDeferredFd     = fd;
        mDeferredYields = 0;
        return true;
    }

    static int onDeferredEnableTimer(int fd, int events, void* data) {
        auto&            self = *static_cast<PlaybackAndroidMod*>(data);
        std::lock_guard  lifecycleLock(self.mEnableLifecycleMutex);
        std::unique_lock lock(self.mDeferredMutex);
        if (fd != self.mDeferredFd) {
            return 0;
        }
        // Let InputEventReceiver acknowledge focus events in this poll batch before installing hooks.
        uint64_t expirations{};
        if ((events & ALOOPER_EVENT_INPUT) && TEMP_FAILURE_RETRY(::read(fd, &expirations, sizeof(expirations))) > 0
            && self.mDeferredYields == 0 && armDeferredTimer(fd, 10)) {
            self.mDeferredYields = 1;
            return 1;
        }
        self.releaseDeferredTimer(std::move(lock));
        self.finishDeferredEnable();
        return 0;
    }

    void cancelDeferredEnable() { releaseDeferredTimer(std::unique_lock(mDeferredMutex)); }

    void releaseDeferredTimer(std::unique_lock<std::mutex> lock) {
        int const fd     = std::exchange(mDeferredFd, -1);
        auto*     looper = std::exchange(mDeferredLooper, nullptr);
        lock.unlock();
        if (looper) {
            ALooper_removeFd(looper, fd);
            ::close(fd);
            ALooper_release(looper);
        }
    }

    bool finishDeferredEnable() {
        if (!mEnabled.load(std::memory_order_acquire)) {
            return false;
        }
        try {
            return installDeferredFeatures();
        } catch (...) {
            return failEnable("deferred feature setup");
        }
    }

    bool failEnable(char const* stage) {
        ports::logError("Playback Android enable failed at {}; rolling back", stage);
        if (!teardownLocked()) {
            ports::logError("Playback Android rollback incomplete; retry disable before enabling");
        }
        return false;
    }

    bool installDeferredFeatures() {
        auto const start = std::chrono::steady_clock::now();
        // initialize() takes lifecycle ownership even if a later detour fails to install.
        mOwned.runtime = true;
        if (!AndroidGameRuntime::instance().initialize()) return failEnable("game runtime");
        mOwned.audio = true;
        if (!audio::hooks::install()) {
            mOwned.audio = audio::hooks::hasRetainedState();
            return failEnable("FMOD hooks");
        }
        mOwned.capture = true;
        if (!audio::exportcap::install()) return failEnable("game audio capture");
        // World environment setup publishes solid-sky state before reporting readiness.
        mOwned.worldEnv = true;
        visuals::setReplaySolidSkySupportProbe([]() noexcept {
            return visuals::areReplaySolidSkyHooksReady() && AndroidGameRuntime::instance().isSolidSkyHooked();
        });
        if (!visuals::hookReplayWorldEnv(true)) return failEnable("world environment");
        mOwned.visibility = true;
        if (!visuals::tryHookReplayEntityVisibility(true)) return failEnable("entity visibility");
        {
            auto gameVersion = AndroidGameRuntime::instance().currentMajorLine();
            if (gameVersion.empty() || gameVersion == "unknown") {
                gameVersion = std::string(profiles::activeTargetProfile().mcVersion);
            }
            int const runtimeProto = profiles::resolveNetworkProtocolVersionForGameVersion(
                gameVersion,
                profiles::activeTargetProfile().networkProtocolVersion
            );
            mHost->setRuntimeVersionInfo(std::move(gameVersion), runtimeProto);
        }

        mRuntimePort = std::make_unique<AndroidGameRuntimePort>();
        mc::AndroidProviderCallbacks bindings{};
        bindings.protocolVersion         = [version = mHost->currentProtocolVersion()] { return version; };
        bindings.hasPacketCodec          = [] { return AndroidGameRuntime::instance().isPacketCodecReady(); };
        bindings.requestThumbnailCapture = [](uint64_t index, std::function<void(game::FrameCaptureReceipt)> done) {
            return AndroidEglOverlay::instance().requestThumbnailRgba(index, std::move(done));
        };
        mc::attachAndroidBindings(game::activeContext(), std::move(bindings));
        mOwned.bindings = true;

        mReplayBackend = std::make_unique<core::replay::GameRuntimeReplayBackend>(*mRuntimePort);
        mReplaySession = std::make_shared<core::replay::ReplayEngine>(*mReplayBackend);
        mReplaySession->setLegacyReplayLoader(&core::replay::loadLegacyReplay);
        mReplaySession->setSaveLayoutPreferencesCallback([this]() {
            if (mPreferencesStore && mHost) {
                auto const rc = mHost->configSnapshot().replay;
                mPreferencesStore->saveReplayPreferences({rc.disableServerResourcePacks, rc.ignoredCustomPackets});
            }
        });
        mReplaySession->sweepOrphanWorldsIfIdle();
        mRecordingEngine = std::make_unique<core::recording::RecordingEngine>(game::activeContext());
        mRecordingEngine->setReplayModeProvider([this]() {
            return mReplaySession && (mReplaySession->isActive() || mReplaySession->isReplayWorldTransitioning());
        });
        mRecordingEngine->openIngress();
        app::LifecycleCallbacks callbacks{};
        callbacks.ingress.onClientTick = [this](game::TickSample const& sample) {
            if (mEnabled.load(std::memory_order_acquire)) mRecordingEngine->onClientTick(sample);
        };
        callbacks.ingress.onPacket = [this](game::PacketView const& packet) { mRecordingEngine->onPacket(packet); };
        callbacks.ingress.onSessionChanged = [this](game::SessionState const& session) {
            mRecordingEngine->onSessionChanged(session);
        };
        callbacks.ingress.onMemorySound = [this](game::MemorySoundEvent const& event) {
            if (mRecordingEngine->isRecording() && !mReplaySession->isActive()) mRecordingEngine->onMemorySound(event);
        };
        callbacks.onStopRecording = [this] {
            mRecordingEngine->onWorldExited();
            mRecordingEngine->closeIngress();
            mRecordingEngine->waitForExport();
        };
        // Startup probes capabilities with the live bindings before publishing ingress.
        auto const started = mUnifiedHost.start(std::move(callbacks));
        if (auto const* error = game::errorOf(started)) {
            ports::logError("Android playback start failed at {}: {}", error->primitive, error->reason);
            mRecordingEngine->closeIngress();
            return failEnable("playback host");
        }
        ports::logInfo("Android playback host started (generation={})", mUnifiedHost.generation());
        mCompatRecorderSource = std::make_unique<AndroidCompatRecorderSource>(*mRecordingEngine);
        mOwned.recorderSource = true;
        integration::setCompatRecorderSource(mCompatRecorderSource.get());

        auto& overlay = AndroidEglOverlay::instance();
        mExportCapture =
            std::make_unique<AndroidExportFrameCapture>([](uint32_t& w, uint32_t& h, std::vector<uint8_t>& rgba) {
                return AndroidEglOverlay::instance().readFramebufferForExport(w, h, rgba);
            });
        overlay.setExportFrameCapture(mExportCapture.get());

        playback::exporting::ExportCoordinatorPorts coordinatorPorts;
        coordinatorPorts.makeWriter =
            [](playback::exporting::ExportFormat format) -> std::unique_ptr<playback::exporting::IFrameWriter> {
            if (format == playback::exporting::ExportFormat::Mp4Video) {
                return std::make_unique<playback::exporting::FfmpegVideoWriter>();
            }
            if (format == playback::exporting::ExportFormat::PngSequence) {
                return std::make_unique<playback::exporting::PngSequenceWriter>();
            }
            return nullptr;
        };
        coordinatorPorts.isFormatAvailable = [](playback::exporting::ExportFormat format) {
            if (format == playback::exporting::ExportFormat::Mp4Video) {
                return playback::exporting::FfmpegVideoWriter::isAvailable();
            }
            return format == playback::exporting::ExportFormat::PngSequence;
        };
        coordinatorPorts.onFrameAccepted = playback::audio::exportcap::onFrameAccepted;

        playback::exporting::SoftwareOfflineRenderSources sources;
        sources.timingMode           = exporting::SoftwareOfflineRenderTimingMode::NativeRequired;
        sources.clientUpdateCount    = [] { return AndroidGameRuntime::instance().updateTickCount(); };
        sources.presentedFrameCount  = [] { return AndroidEglOverlay::instance().frameCount(); };
        sources.now                  = {};
        sources.sessionTick          = {};
        sources.capture              = mExportCapture.get();
        sources.rendererCamera       = [] { return editor::graphics::currentRendererCameraState(); };
        sources.pushEntityVisibility = [](core::replay::EntityVisibilityState state) {
            AndroidGameRuntime::instance().setEntityVisibility(std::move(state));
        };
        sources.setSolidSky    = [](bool enabled, uint32_t color) { visuals::setReplaySolidSky(enabled, color); };
        sources.skyBeforeForce = []() -> std::optional<std::pair<bool, uint32_t>> {
            auto const before = visuals::getReplaySkyStatus();
            return std::pair<bool, uint32_t>{before.solid, before.color};
        };
        sources.beginTickGate = [] { return AndroidGameRuntime::instance().beginOfflineTickGate(); };
        sources.endTickGate   = [] { AndroidGameRuntime::instance().endOfflineTickGate(); };
        sources.requestTick   = [](core::runtime::OfflineReplayTickToken& token) {
            return AndroidGameRuntime::instance().requestOfflineReplayTick(token);
        };
        sources.wasTickCompleted = [](core::runtime::OfflineReplayTickToken token) {
            return AndroidGameRuntime::instance().wasOfflineReplayTickCompleted(token);
        };
        sources.tickCompletion = [](core::runtime::OfflineReplayTickToken token) {
            return AndroidGameRuntime::instance().getOfflineReplayTickCompletion(token);
        };
        sources.takeTickPacing         = [] { return AndroidGameRuntime::instance().takeOfflineReplayTickPacing(); };
        sources.hookOfflineRenderClock = [](bool enable) {
            return AndroidGameRuntime::instance().setExportClockHooksEnabled(enable);
        };
        sources.isOfflineRenderClockAvailable = [&overlay] {
            return overlay.isEglReady() && AndroidGameRuntime::instance().isOfflineRenderClockAvailable();
        };
        sources.isOfflineRenderClockInstalled = [] {
            return AndroidGameRuntime::instance().isExportClockHooksInstalled();
        };
        sources.beginRenderTime = [] { AndroidGameRuntime::instance().beginOfflineRenderTime(); };
        sources.advanceRenderTime =
            [](playback::exporting::OfflineRenderClockKind kind, float deltaTicks, bool firstRender) {
                AndroidGameRuntime::instance().advanceOfflineRenderTime(kind, deltaTicks, firstRender);
            };
        sources.finishRenderTime            = [] { AndroidGameRuntime::instance().finishOfflineRenderTime(); };
        sources.endRenderTime               = [] { AndroidGameRuntime::instance().endOfflineRenderTime(); };
        sources.setExportThrottlingDisabled = [](bool disable) {
            AndroidGameRuntime::instance().setExportThrottlingDisabled(disable);
        };
        auto const setSubjectHidden = [](bool hidden) {
            auto& runtime = AndroidGameRuntime::instance();
            if (runtime.isSubjectHidingInstalled()) runtime.setExportSubjectHidden(hidden);
        };
        sources.setSubjectHidden      = setSubjectHidden;
        sources.setSubjectThirdPerson = [](bool thirdPerson) {
            AndroidGameRuntime::instance().setThirdPerson(thirdPerson);
        };
        // Export offscreen while keeping the preview and touch coordinates at native size.
        sources.configureRenderSize = [](uint32_t width, uint32_t height) {
            return AndroidGameRuntime::instance().configureExportRenderSize(width, height);
        };
        sources.restoreRenderSize = [] { AndroidGameRuntime::instance().restoreExportRenderSize(); };
        auto driverPlatform       = playback::exporting::makeSoftwareExportDriverPlatformPort(std::move(sources));
        driverPlatform.isGameAudioCaptureAvailable = playback::audio::exportcap::isAvailable;
        driverPlatform.exportBegin                 = playback::audio::exportcap::exportBegin;
        driverPlatform.captureOutcome              = playback::audio::exportcap::captureOutcome;
        driverPlatform.finalizeSidecar             = playback::audio::exportcap::finalizeSidecar;
        driverPlatform.sidecarPath                 = playback::audio::exportcap::sidecarPath;
        driverPlatform.exportEnd                   = playback::audio::exportcap::exportEnd;
        // Same preset store the Windows port records into. makeSoftwareExportDriverPlatformPort leaves both unbound.
        driverPlatform.recordExportThroughput = [](uint64_t workPixels, double wallSeconds) {
            playback::exporting::recordExportThroughput(workPixels, wallSeconds);
        };
        driverPlatform.recordExportSize =
            [](std::string const& key, uint64_t actualVideoBytes, uint64_t estimatedMidpointBytes) {
                playback::exporting::recordExportSize(key, actualVideoBytes, estimatedMidpointBytes);
            };

        playback::exporting::ExportKeyframePorts keyframePorts;
        keyframePorts.session                  = mReplaySession.get();
        keyframePorts.sampleRecordedPlayerView = [session = mReplaySession.get()](
                                                     core::replay::ReplaySampleTime const& time
                                                 ) { return session->sampleRecordedPlayerView(time); };
        keyframePorts.setSubjectHidden      = setSubjectHidden;
        keyframePorts.setSubjectThirdPerson = [](bool thirdPerson) {
            AndroidGameRuntime::instance().setThirdPerson(thirdPerson);
        };

        playback::exporting::ReplayExportServiceOptions serviceOptions;
        serviceOptions.isFormatAvailable = coordinatorPorts.isFormatAvailable;
        mExportService                   = std::make_unique<playback::exporting::ReplayExportService>(
            *mReplaySession,
            std::move(coordinatorPorts),
            std::move(driverPlatform),
            std::move(keyframePorts),
            std::move(serviceOptions)
        );
        mReplaySession->attachExportService(mExportService.get());

        std::weak_ptr<std::atomic<bool>> const          weakAlive   = mAlive;
        std::weak_ptr<core::replay::ReplayEngine> const weakSession = mReplaySession;
        AndroidGameRuntime::instance().setExportSubjectProvider([weakSession]() -> std::optional<int64_t> {
            auto const session = weakSession.lock();
            if (!session || !session->isActive()) return std::nullopt;
            // The published export sample can precede the next observer snapshot by a frame.
            auto const context = keyframe::currentCameraTimelineRenderContext();
            if (context && context->source == keyframe::CameraTimelineSource::Export && context->sample
                && context->sample->subject) {
                return session->resolveReplaySubjectRawId(*context->sample->subject);
            }
            auto const view = session->observerRenderSnapshot();
            if (view.followViewActive && view.effectiveSubjectId) return view.effectiveSubjectId;
            return session->resolveReplaySubjectRawId(session->userReplaySubjectChoice());
        });
        AndroidGameRuntime::instance().setAppliedReplayTickProvider([this, weakAlive, weakSession]() -> int {
            auto const alive = weakAlive.lock();
            if (!alive || !alive->load(std::memory_order_acquire) || !mEnabled.load(std::memory_order_acquire)) {
                return 0;
            }
            auto const session = weakSession.lock();
            if (!session || !session->isActive()) {
                return 0;
            }
            return session->getAppliedReplayTick();
        });
        AndroidGameRuntime::instance().setWorldEntitiesProvider(
            [this, weakAlive, weakSession]() -> std::optional<std::vector<ports::WorldEntitySnapshot>> {
                auto const alive = weakAlive.lock();
                if (!alive || !alive->load(std::memory_order_acquire) || !mEnabled.load(std::memory_order_acquire)) {
                    return std::nullopt;
                }
                auto const session = weakSession.lock();
                if (!session || !session->isActive()) {
                    return std::nullopt;
                }
                return session->snapshotReplayWorldEntities();
            }
        );

        std::error_code packEc;
        bool const      packPresent = std::filesystem::is_regular_file(
            mModDir / "resources" / "minecraft_resource_packs" / "playback-ui" / "manifest.json",
            packEc
        );
        mNativeUiPackPresent.store(packPresent, std::memory_order_release);

        NativeUiCallbacks uiCallbacks{};
        uiCallbacks.onOpenReplays = [this]() {
            if (auto* ctx = mEditorRuntime.context()) {
                state::EditorAction action{};
                action.type = state::EditorActionType::OpenReplayBrowser;
                ctx->submit(std::move(action));
            }
        };
        uiCallbacks.onRecordToggle = [this]() {
            if (!mRecordingEngine) {
                return;
            }
            if (!mRecordingEngine->isRecording()) {
                (void)mRecordingEngine->startRecording();
            } else {
                (void)mRecordingEngine->togglePause();
            }
        };
        mRecordingSession =
            std::make_unique<AndroidRecordingSessionAdapter>(weakAlive, mRecordingEngine.get(), mReplaySession.get());
        mEditorRuntime.attach(
            *mReplaySession,
            mRecordingSession.get(),
            app::PlaybackUiHost::makeDefaultRuntimeCallbacks(),
            /*initializeEditorVm=*/true,
            mPreferencesStore.get()
        );
        if (auto* editorVm = mEditorRuntime.editorViewModel()) {
            editorVm->setWorldPicker(mRuntimePort.get());
        }
        mUiHost.setCameraProviders({
            [] { return AndroidGameRuntime::instance().currentRenderCameraProjection(); },
            [] { return AndroidGameRuntime::instance().currentRendererCameraState(); },
        });
        mUiHost.bind({
            mEditorRuntime.browserViewModel(),
            mEditorRuntime.recordingViewModel(),
            mEditorRuntime.editorViewModel(),
        });

        uiCallbacks.onRecordFinish = [this]() {
            if (mRecordingEngine && mRecordingEngine->isRecording()) {
                if (mRecordingEngine->finishToPending()) {
                    if (auto* recordingVm = mEditorRuntime.recordingViewModel()) {
                        recordingVm->openDialog(state::recording::RecordDialogKind::SaveName);
                    }
                }
            }
        };
        uiCallbacks.onRecordCancel = [this]() {
            if (mRecordingEngine && mRecordingEngine->isRecording()) {
                if (auto* recordingVm = mEditorRuntime.recordingViewModel()) {
                    recordingVm->openDialog(state::recording::RecordDialogKind::ConfirmCancel);
                }
            }
        };
        uiCallbacks.querySnapshot = [this]() -> NativeUiSnapshot {
            bool const        exportingNow   = mExportingActive.load(std::memory_order_acquire);
            std::string const pausedLabel    = localizedHudLabel("playback.recordControls.paused", "Paused");
            std::string const recordingLabel = localizedHudLabel("playback.recordControls.recording", "Recording");

            core::ui::RecordingHudInputs inputs{};
            inputs.replayOrExportActive = !mReplaySession || !mRecordingEngine || mReplaySession->isActive()
                                       || mReplaySession->isReplayWorldTransitioning() || exportingNow;
            inputs.recordingActive  = mRecordingEngine ? mRecordingEngine->isRecording() : false;
            inputs.recordingPaused  = mRecordingEngine ? mRecordingEngine->isPaused() : false;
            inputs.thumbnailPending = mRecordingEngine ? mRecordingEngine->isThumbnailPending() : false;

            switch (screen::recordingIndicatorPosition()) {
            case configuration::RecordingIndicatorPosition::Hidden:
                inputs.indicatorPos = NativeIndicatorPos::Hidden;
                break;
            case configuration::RecordingIndicatorPosition::TopLeft:
                inputs.indicatorPos = NativeIndicatorPos::TopLeft;
                break;
            case configuration::RecordingIndicatorPosition::TopRight:
            default:
                inputs.indicatorPos = NativeIndicatorPos::TopRight;
                break;
            }

            inputs.recordedTicks       = mRecordingEngine ? mRecordingEngine->recordedTicks() : 0;
            inputs.pausedLabel         = pausedLabel;
            inputs.recordingLabel      = recordingLabel;
            inputs.wholeHudHidden      = exportingNow || visuals::isWholeHudHiddenNow();
            inputs.chatHidden          = visuals::isHudElementHiddenNow(visuals::HudElement::Chat);
            inputs.bossBarHidden       = visuals::isHudElementHiddenNow(visuals::HudElement::BossBar);
            inputs.titleHidden         = visuals::isHudElementHiddenNow(visuals::HudElement::Title);
            inputs.scoreboardHidden    = visuals::isHudElementHiddenNow(visuals::HudElement::Scoreboard);
            inputs.actionBarHidden     = visuals::isHudElementHiddenNow(visuals::HudElement::ActionBar);
            inputs.touchMovementHidden = mTouchMovementHidden.load(std::memory_order_acquire);
            return core::ui::buildRecordingHudSnapshot(inputs);
        };
        AndroidGameRuntime::instance().setNativeUiCallbacks(std::move(uiCallbacks));

        AndroidGameRuntime::instance().setPacketRecordCallback([](ports::ObservedInboundPacket packet) {
            mc::dispatchPacket(
                game::activeContext(),
                {
                    .packetId          = packet.packetId,
                    .data              = reinterpret_cast<uint8_t const*>(packet.payload.data()),
                    .size              = packet.payload.size(),
                    .serializationMode = packet.serializationMode,
                }
            );
        });
        // The runtime admits one callback per deduplicated client level tick.
        AndroidGameRuntime::instance().setTickCallback([this, weakAlive](int, uint32_t) {
            auto& runtime = AndroidGameRuntime::instance();
            if (runtime.isOnGameThread()) return dispatchRecordingTick();
            // A known client level can also pass the runtime filter on a worker thread.
            runtime.enqueueGameThreadCallback([this, weakAlive, id = runtime.worldSessionId()] {
                auto const alive = weakAlive.lock();
                if (alive && alive->load(std::memory_order_acquire)
                    && id == AndroidGameRuntime::instance().worldSessionId())
                    dispatchRecordingTick();
            });
        });
        AndroidGameRuntime::instance().setMemorySoundRecordCallback(
            [](std::string_view soundName, char const* data, size_t size) {
                mc::dispatchMemorySound(game::activeContext(), {soundName, data, size});
            }
        );
        AndroidGameRuntime::instance().setWorldExitCallback([this, weakSession]() {
            mCapabilitySession = {};
            auto& context      = game::activeContext();
            mc::dispatchSessionChanged(context, game::client::sessionState(context));
            if (auto const session = weakSession.lock()) {
                session->notifyLiveWorldExited();
            }
        });

        {
            std::lock_guard lock(mReplayTickMutex);
            mLastReplayTickTime = std::chrono::steady_clock::now();
        }
        AndroidGameRuntime::instance().setSeekFreezeCallbacks(
            [this, weakAlive, weakSession]() -> core::replay::SeekFreezeInputs {
                auto const alive   = weakAlive.lock();
                auto const session = weakSession.lock();
                if (!alive || !alive->load(std::memory_order_acquire) || !session
                    || !mEnabled.load(std::memory_order_acquire)) {
                    return {};
                }
                return {
                    .replayActive               = session->isActive(),
                    .joinedReplayWorld          = session->hasJoinedReplayWorld(),
                    .exportActive               = mExportingActive.load(std::memory_order_acquire),
                    .seekPending                = session->isSeekPending() || session->isSeekDrainPending(),
                    .dimensionTransitionPending = session->isDimensionTransitionPending(),
                    .waitingForScreenClose      = session->isWaitingForScreenClose(),
                };
            },
            [this, weakAlive]() {
                std::unique_lock lock(mReplayTickMutex, std::try_to_lock);
                if (!lock || !mEnabled.load(std::memory_order_acquire)) {
                    return;
                }
                auto const alive = weakAlive.lock();
                if (alive && alive->load(std::memory_order_acquire)) {
                    tickReplayLocked();
                }
            }
        );
        mOwned.seekFreeze = true;
        if (!editor::graphics::hookSeekFreeze(true)) return failEnable("seek freeze");
        if (!overlay.isHooked()) return failEnable("EGL readiness");
        mStudioPill = {};
        mHadCameraActive.store(false, std::memory_order_release);

        queueCapabilityRefresh();
        AndroidEglOverlay::instance().setFrameRenderCallback([this](int surfaceW, int surfaceH, float dpiScale) {
            onRenderFrame(surfaceW, surfaceH, dpiScale);
        });

        logReady(packPresent, mOwned.audio, start);
        return true;
    }

    void dispatchRecordingTick() {
        auto&      context = game::activeContext();
        auto const session = game::client::sessionState(context);
        if (session.guard.sessionId && session.guard != mCapabilitySession) {
            mCapabilitySession = session.guard;
            mc::dispatchSessionChanged(context, session);
        }
        mc::dispatchClientTick(context, {++mClientTickIndex, 0.05, game::system::steadyNowNs(context), session.guard});
    }

    void refreshCapabilities(game::RefreshReason reason) {
        if (mEnabled.load(std::memory_order_acquire) && mUnifiedHost.isRunning()) {
            (void)game::client::refreshCapabilities(game::activeContext(), reason);
        }
    }

    void queueCapabilityRefresh() {
        if (!mUnifiedHost.isRunning()) return;
        AndroidGameRuntime::instance().enqueueGameThreadCallback([this, weakAlive = std::weak_ptr{mAlive}] {
            auto const alive = weakAlive.lock();
            if (alive && alive->load(std::memory_order_acquire)) refreshCapabilities(game::RefreshReason::Manual);
        });
    }

    void installLifecycleCallbacks() {
        mOwned.lifecycleCallbacks = true;
        mHost->setLifecycleCallbacks(
            [this] {
                {
                    std::lock_guard lock(mEditorTickMutex);
                    if (mEnabled.load(std::memory_order_acquire)) {
                        if (auto* ctrl = mEditorRuntime.controller()) {
                            ctrl->flushProject();
                        }
                    }
                }
                if (mRecordingEngine && mRecordingEngine->isRecording() && !mRecordingEngine->isPaused()
                    && mRecordingEngine->pause()) {
                    mAutoPausedRecording.store(true, std::memory_order_release);
                }
                audio::external::stopPreview();
                if (mAudioOutput) {
                    mAudioOutput->reset();
                }
                AndroidEglOverlay::instance().onActivityPause();
                mCapabilityEglReady.store(false, std::memory_order_release);
                queueCapabilityRefresh();
            },
            [this] {
                AndroidEglOverlay::instance().onActivityResume();
                if (mAutoPausedRecording.exchange(false, std::memory_order_acq_rel) && mRecordingEngine
                    && mRecordingEngine->isRecording() && mRecordingEngine->isPaused()) {
                    (void)mRecordingEngine->resume();
                }
            }
        );
        mOwned.lifecycle = true;
        mLifecycleHooked = mActivityLifecycleHook.install(
            [host = mHost.get()] {
                if (host) {
                    host->onActivityPause();
                }
            },
            [host = mHost.get()] {
                if (host) {
                    host->onActivityResume();
                }
            }
        );
    }

    void logReady(bool packPresent, bool fmodHooksOk, std::chrono::steady_clock::time_point start) const {
        auto const st          = AndroidGameRuntime::instance().status();
        size_t     replayCount = 0;
        {
            std::error_code ec;
            for (auto const& entry : std::filesystem::directory_iterator(mHost->dataDir() / "replays", ec)) {
                if (entry.is_regular_file(ec) && entry.path().extension() == ".playback") {
                    ++replayCount;
                }
            }
        }
        ports::logInfo(
            "PLAYBACK_ANDROID_READY mod_dir={} anchors_resolved={} update_hooked={} level_tick_hooked={} "
            "packet_hooked={} msc_tick_hooked={} server_subtick_hooked={} create_packet_hooked={} "
            "world_launch_ready={} egl_hooked={} input_installed={} native_ui_hooked={} native_ui_pack={} "
            "solid_sky_hooked={} entity_render_hooked={} resource_pack_ready={} fmod_audio_hooked={} "
            "activity_lifecycle_hooked={} major_line={} build_id={} anchor_ms={:.2f} replays={} deferred_ms={:.2f}",
            core::util::pathToUtf8(mModDir),
            st.anchorsResolved ? "true" : "false",
            st.updateHooked ? "true" : "false",
            st.levelTickHooked ? "true" : "false",
            st.packetHooked ? "true" : "false",
            st.mscTickHooked ? "true" : "false",
            st.serverSubTickHooked ? "true" : "false",
            st.createPacketHooked ? "true" : "false",
            st.worldLaunchReady ? "true" : "false",
            AndroidEglOverlay::instance().isHooked() ? "true" : "false",
            AndroidInputBridge::instance().isInstalled() ? "true" : "false",
            st.nativeUiHooked ? "true" : "false",
            packPresent ? "true" : "false",
            st.solidSkyHooked ? "true" : "false",
            st.entityRenderHooked ? "true" : "false",
            st.resourcePackRepoReady ? "true" : "false",
            fmodHooksOk ? "true" : "false",
            mLifecycleHooked ? "true" : "false",
            st.majorLine.empty() ? "unknown" : st.majorLine,
            st.buildIdHex.empty() ? "unknown" : st.buildIdHex,
            st.anchorResolveMs,
            replayCount,
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count()
        );
    }

    // Called with mEnableLifecycleMutex held by enable, the looper, or disable. Callback
    // admission closes immediately; ownership survives until all teardown barriers pass.
    bool teardownLocked() {
        mDisablePending.store(true, std::memory_order_release);
        auto& overlay    = AndroidEglOverlay::instance();
        auto& input      = AndroidInputBridge::instance();
        mOwned.lifecycle = mOwned.lifecycle || mLifecycleHooked || mActivityLifecycleHook.hasRetainedState();
        mOwned.audio     = mOwned.audio || audio::hooks::hasRetainedState();
        mOwned.capture   = mOwned.capture || audio::exportcap::hasRetainedState();
        mOwned.input     = mOwned.input || input.hasRetainedState();
        mOwned.egl       = mOwned.egl || overlay.hasRetainedState();
        {
            std::lock_guard lock(mReplayTickMutex);
            mEnabled.store(false, std::memory_order_release);
        }
        cancelDeferredEnable();
        bool ok      = true;
        auto release = [&ok](bool& owned, char const* name, auto remove) {
            if (!owned) return;
            try {
                if constexpr (std::is_void_v<decltype(remove())>) {
                    remove();
                    owned = false;
                } else {
                    owned = !remove();
                }
            } catch (...) {
                // Keep the failed stage for retry, but still attempt independent removals.
            }
            if (owned) {
                ports::logError("Playback Android {} teardown failed; retaining owners for retry", name);
                ok = false;
            }
        };
        if (mAlive) mAlive->store(false, std::memory_order_release);
        if (mOwned.lifecycleCallbacks) {
            mHost->setLifecycleCallbacks({}, {});
            mHost->cancelActiveFilePick();
            mOwned.lifecycleCallbacks = false;
        }
        mLifecycleHooked = false;
        mAutoPausedRecording.store(false, std::memory_order_release);
        mNativeUiPackPresent.store(false, std::memory_order_release);
        mExportingActive.store(false, std::memory_order_release);

        auto& runtime = AndroidGameRuntime::instance();
        if (mOwned.egl) {
            overlay.setFrameRenderCallback({});
            overlay.setSeekFreezeCaptureArmed(false);
            overlay.setExportRenderSizeActive(false);
            overlay.setExportFrameCapture(nullptr);
        }
        if (mOwned.runtime && mRuntimePort && !mOwned.sessionsStopped) {
            runtime.setSeekFreezeCallbacks({}, {});
            runtime.setTickCallback({});
            runtime.setPacketRecordCallback({});
            runtime.setMemorySoundRecordCallback({});
            runtime.setWorldExitCallback({});
            runtime.setWorldEntitiesProvider({});
            runtime.setExportSubjectProvider({});
            runtime.setAppliedReplayTickProvider({});
            runtime.setNativeUiCallbacks({});
            runtime.setReplayIsolation(false, false, false);
        }
        release(mOwned.lifecycle, "activity lifecycle", [this] {
            return mActivityLifecycleHook.uninstall() && !mActivityLifecycleHook.hasRetainedState();
        });
        if (!ok) return false;
        bool const renderIdle  = !mOwned.egl || overlay.waitForActiveDetours(1000);
        bool const runtimeIdle = !mOwned.runtime || runtime.waitForActiveDetours(1000);
        if (!renderIdle || !runtimeIdle) {
            ports::logError(
                "Playback Android callback drain timed out (render_idle={}, runtime_idle={}); retry disable",
                renderIdle,
                runtimeIdle
            );
            return false;
        }
        if (mOwned.bindings) {
            auto stopped = mUnifiedHost.stop();
            if (auto const* error = game::errorOf(stopped); error && error->code == game::ErrorCode::WrongThread
                                                            && error->primitive == "drainTasks"
                                                            && !runtime.isOnGameThread()) {
                // A displaced task may still need its completion delivered on the game thread.
                runtime.enqueueGameThreadCallback([] { (void)game::system::drainTasks(game::activeContext()); });
                if (runtime.flushGameThreadTasks(1000)) stopped = mUnifiedHost.stop();
            }
            if (auto const* error = game::errorOf(stopped)) {
                ports::logError(
                    "Android playback stop failed at {}: {}; retry disable",
                    error->primitive,
                    error->reason
                );
                return false;
            }
            mc::detachAndroidBindings(game::activeContext());
            mOwned.bindings = false;
        }
        if (mOwned.runtime && mRuntimePort && !mOwned.sessionTasksDrained) {
            if (!mOwned.sessionsStopped) {
                runtime.restoreExportRenderSize();
                stopSessions();
                mOwned.sessionsStopped = true;
            } else if (runtime.hasPendingExportViewportRestore()) {
                runtime.restoreExportRenderSize();
            }
            // No tick locks here. Retry the drain without repeating session shutdown, and
            // never dispatch again once runtime.shutdown() may have removed the update hook.
            mOwned.sessionTasksDrained =
                runtime.flushGameThreadTasks(1000) && !runtime.hasPendingExportViewportRestore();
            if (!mOwned.sessionTasksDrained) {
                ports::logError(
                    "Playback Android game-thread drain failed or timed out (viewport restore, world exit, pack "
                    "unmount); retaining runtime for retry"
                );
                ok = false;
            }
        }
        if (!ok) return false;
        release(mOwned.seekFreeze, "seek freeze", [] { return editor::graphics::hookSeekFreeze(false); });
        if (!ok) return false;
        release(mOwned.recorderSource, "recorder source", [] { integration::setCompatRecorderSource(nullptr); });
        release(mOwned.visibility, "entity visibility", [] { return visuals::tryHookReplayEntityVisibility(false); });
        release(mOwned.worldEnv, "world environment", [] {
            bool const removed = visuals::hookReplayWorldEnv(false);
            if (removed) visuals::setReplaySolidSkySupportProbe(nullptr);
            return removed;
        });
        if (!ok) return false;
        if (mGameAudioGainStage && mOwned.audio && !mGameAudioGainStage->reset()) {
            ports::logError("Playback Android game audio gain reset failed; retaining FMOD hooks for retry");
            ok = false;
        }
        if (!ok) return false;
        release(mOwned.capture, "game audio capture", [] {
            return audio::exportcap::uninstall() && !audio::exportcap::hasRetainedState();
        });
        if (!ok) return false;
        release(mOwned.audio, "FMOD hooks", [] {
            return audio::hooks::tryUninstall() && !audio::hooks::hasRetainedState();
        });
        if (!ok) return false;
        release(mOwned.runtime, "game runtime", [&runtime] {
            return runtime.shutdown() && !runtime.hasRetainedState() && runtime.waitForActiveDetours(1000);
        });
        if (!ok) return false;
        release(mOwned.egl, "EGL overlay", [&overlay] {
            return overlay.uninstallHook() && !overlay.hasRetainedState();
        });
        if (!ok) return false;
        release(mOwned.input, "input bridge", [&input] { return input.uninstall() && !input.hasRetainedState(); });
        if (!ok) return false;

        mAlive.reset();
        if (mRecordingSession) {
            mUiHost.bind({});
            mUiHost.reset();
            mEditorRuntime.detach(/*resetState=*/true);
        }
        mRecordingSession.reset();
        mCompatRecorderSource.reset();
        if (mReplaySession) {
            mReplaySession->attachExportService(nullptr);
        }
        mExportService.reset();
        mExportCapture.reset();
        mExportRendererAnnounced = false;
        mCapabilitySession       = {};
        mClientTickIndex         = 0;
        mCapabilityEglReady.store(false, std::memory_order_release);
        mCapabilityRepoReady = false;
        mReplaySession.reset();
        mReplayBackend.reset();
        mRecordingEngine.reset();
        mRuntimePort.reset();
        // No tick, render or export producer may queue more work while the decoder joins.
        release(mOwned.preview, "audio preview", audio::external::shutdownPreview);
        release(mOwned.cache, "audio cache", audio::external::shutdownAudioCache);
        if (!ok) return false;
        exporting::shutdownSharedFrameWorkerPool();
        exporting::shutdownEncoderDetection();
        mEncoderDetectionStarted.store(false, std::memory_order_release);
        mOwned = {};
        ports::unregisterPortIfOwner(
            mGameAudioGainStage.get(),
            &ports::tryGameAudioGainStage,
            &ports::setGameAudioGainStage
        );
        mGameAudioGainStage.reset();
        ports::unregisterPortIfOwner(mAudioOutput.get(), &ports::tryPcmAudioOutput, &ports::setPcmAudioOutput);
        ports::unregisterPortIfOwner(mAudioFileDecoder.get(), &ports::tryAudioFileDecoder, &ports::setAudioFileDecoder);
        ports::unregisterPortIfOwner(mZipArchive.get(), &ports::tryZipArchive, &ports::setZipArchive);

        if (mHost) {
            (void)mHost->saveConfig();
        }
        mDisablePending.store(false, std::memory_order_release);
        return true;
    }

    void stopSessions() {
        if (mEncoderDetectionStarted.exchange(false, std::memory_order_acq_rel)) exporting::stopEncoderDetection();
        mTouchMovementHidden.store(false, std::memory_order_release);
        AndroidEglOverlay::instance().setNumericSoftKeyboardRequested(false);
        AndroidInputBridge::instance().setOverlayPassthroughExclusions({});
        {
            std::lock_guard lock(mEditorTickMutex);
            if (auto* editorVm = mEditorRuntime.editorViewModel()) editorVm->setWorldPicker(nullptr);
        }
        if (mExportService) mExportService->resetExport();
        if (mReplaySession) {
            mReplaySession->setExportRendererAvailable(false);
            if (mReplaySession->isActive() || mReplaySession->isReplayWorldTransitioning()) {
                mReplaySession->requestStop();
            }
        }
        AndroidGameRuntime::instance().clearCameraOverride();
        AndroidGameRuntime::instance().setForceHideHud(false);
    }

public:
    bool disable(pl::mod::ModContext& ctx) {
        (void)ctx;
        std::lock_guard lifecycleLock(mEnableLifecycleMutex);
        return teardownLocked();
    }

    bool unload(pl::mod::ModContext& ctx) {
        if (!disable(ctx)) return false;
        mAudioOutput.reset();
        mAudioFileDecoder.reset();
        ports::unregisterPortIfOwner(mPacketCodec.get(), &ports::tryPacketCodec, &ports::setPacketCodec);
        mPacketCodec.reset();
        ports::unregisterPortIfOwner(mPreferencesStore.get(), &ports::tryPreferencesStore, &ports::setPreferencesStore);
        mPreferencesStore.reset();
        ports::unregisterPortIfOwner(mImageCodec.get(), &ports::tryImageCodec, &ports::setImageCodec);
        mImageCodec.reset();
        mZipArchive.reset();
        ports::unregisterPortIfOwner(mHost.get(), &ports::tryPlatformHost, &ports::setPlatformHost);
        mHost.reset();
        return true;
    }

private:
    void tickReplayLocked() {
        auto const  now     = std::chrono::steady_clock::now();
        float const dt      = std::clamp(std::chrono::duration<float>(now - mLastReplayTickTime).count(), 0.0f, 0.25f);
        mLastReplayTickTime = now;
        mReplaySession->tickFrame(dt);
    }

    void onRenderFrame(int surfaceW, int surfaceH, float dpiScale) {
        // EGL readiness is published after a successful swap. Only queue changes for the game thread.
        bool const eglReady   = AndroidEglOverlay::instance().isEglReady();
        bool const repoReady  = AndroidGameRuntime::instance().areResourcePacksReady();
        bool const eglChanged = mCapabilityEglReady.exchange(eglReady, std::memory_order_acq_rel) != eglReady;
        if (eglChanged || repoReady != mCapabilityRepoReady) {
            mCapabilityRepoReady = repoReady;
            queueCapabilityRefresh();
        }
        if (!mEncoderDetectionStarted.exchange(true, std::memory_order_acq_rel)) {
            exporting::startEncoderDetection();
        }

        auto* editorController = mEditorRuntime.controller();
        auto* editorContext    = mEditorRuntime.context();
        auto* recordingVm      = mEditorRuntime.recordingViewModel();
        if (!mRuntimePort || !mRecordingEngine || !mReplaySession || !editorController || !editorContext
            || !recordingVm) {
            return;
        }

        if (!mExportRendererAnnounced) {
            mReplaySession->setExportRendererAvailable(true);
            mExportRendererAnnounced = true;
        }
        {
            std::lock_guard lock(mEditorTickMutex);
            if (!mEnabled.load(std::memory_order_acquire)) return;
            editorController->tickExportBeforeClientUpdate();
        }

        {
            std::lock_guard lock(mReplayTickMutex);
            if (!mEnabled.load(std::memory_order_acquire)) {
                return;
            }
            tickReplayLocked();
        }
        bool const replaySuppressesCapture = mReplaySession->isActive() || mReplaySession->isReplayWorldTransitioning();
        auto const liveSession             = mUnifiedHost.sessionState();
        mRecordingEngine->syncPassiveCapture(liveSession.inWorld || liveSession.inServer, replaySuppressesCapture);

        bool const hudVisible = !mReplaySession->isReplayWorldTransitioning() && mReplaySession->isReplayWorldReady();
        {
            std::lock_guard lock(mEditorTickMutex);
            if (!mEnabled.load(std::memory_order_acquire)) return;
            editorController->tick(hudVisible);
        }

        auto const state = editorContext->snapshot();
        setHudContextActiveFromState(state);

        bool const transitioning = mReplaySession->isReplayWorldTransitioning();
        bool const exportingNow  = exporting::isExportActive(state.exportStatus.state);
        mExportingActive.store(exportingNow, std::memory_order_release);
        AndroidEglOverlay::instance().setSeekFreezeCaptureArmed(
            mReplaySession->isActive() && mReplaySession->hasJoinedReplayWorld() && !exportingNow
        );

        recordingVm->tick();

        core::ui::OverlayFrameInputs frameInputs{};
        frameInputs.allowUi             = true;
        frameInputs.transitioning       = transitioning;
        frameInputs.browserVisible      = state.browser.visible;
        frameInputs.editorVisible       = state.editorVisible;
        frameInputs.exportActive        = exportingNow;
        frameInputs.recordDialogVisible = mUiHost.isRecordingDialogVisible();
        frameInputs.autoPreviewEnabled  = mUiHost.autoPreviewEnabled();

        auto const preFrame = core::ui::evaluateOverlayFramePolicy(frameInputs);
        if (!preFrame.cameraOverrideActive && mHadCameraActive.exchange(false, std::memory_order_acq_rel)) {
            AndroidGameRuntime::instance().clearCameraOverride();
        } else if (preFrame.cameraOverrideActive) {
            mHadCameraActive.store(true, std::memory_order_release);
        }

        mReplaySession->setFullscreenNativeControl(preFrame.nativeEditControl, preFrame.suppressPreview);

        bool const thumbnailPending = mRecordingEngine && mRecordingEngine->isThumbnailPending();
        bool const hideNativeHud    = exportingNow || thumbnailPending;
        AndroidGameRuntime::instance().setForceHideHud(hideNativeHud);

        if (transitioning) {
            drawReplayWorldTransitionToast(surfaceW, surfaceH, dpiScale, mReplaySession->replayWorldStatusBanner());
        }
        AndroidGameRuntime::instance().setViewportDimensions(surfaceW, surfaceH);
        editor::graphics::useSubmittedCameraProjection();
        mUiHost.setSoftKeyboardHeightPx(static_cast<float>(AndroidEglOverlay::instance().softKeyboardHeightPx()));
        auto const active = mUiHost.drawFrame(
            state,
            ImGui::GetIO().DeltaTime,
            /*allowBrowser=*/preFrame.browserOpen,
            /*allowEditor=*/preFrame.editorOpen,
            /*drawRecordingDialogs=*/true
        );
        if (mHost) {
            mHost->drawPlatformOverlays(surfaceW, surfaceH, dpiScale);
        }
        {
            std::lock_guard lock(mEditorTickMutex);
            if (!mEnabled.load(std::memory_order_acquire)) return;
            editorController->tickExportDuringGraphics();
        }
        if (!thumbnailPending && !transitioning && active == app::ActiveUiSurface::None
            && !(mHost && mHost->isFilePickerOpen())) {
            bool const nativeUiActive = mNativeUiPackPresent.load(std::memory_order_acquire)
                                     && AndroidGameRuntime::instance().isNativeUiHooked();
            if (!nativeUiActive && !preFrame.recordDialog && mStudioPillEnabled.load(std::memory_order_acquire)
                && AndroidGameRuntime::instance().isRecordControlsEnabled()) {
                drawFloatingGlassPill(
                    surfaceW,
                    surfaceH,
                    dpiScale,
                    mRecordingEngine->isRecording(),
                    mRecordingEngine->recordedTicks(),
                    AndroidGameRuntime::instance().isInWorld(),
                    mStudioPill,
                    *mRecordingEngine,
                    *mReplaySession,
                    *editorController,
                    *recordingVm
                );
            }
        }

        auto const hitRects = collectOverlayHitRects(active, mUiHost);

        bool const            editorSurfaceActive = (active == app::ActiveUiSurface::Editor);
        core::ui::RectF const topExclusion = editorSurfaceActive ? mUiHost.nativeTopExclusionRect() : core::ui::RectF{};
        bool const            hideMovement = editorSurfaceActive && mUiHost.hideNativeMovementControls();
        bool const            tickInputOpen = editorSurfaceActive && mUiHost.isTickInputOpen();
        bool const            modalOpen     = editorSurfaceActive && mUiHost.isEditorModalOpen();

        mTouchMovementHidden.store(hideMovement, std::memory_order_release);
        AndroidGameRuntime::instance().setForceHideHud(hideNativeHud);
        AndroidEglOverlay::instance().setNumericSoftKeyboardRequested(tickInputOpen);

        frameInputs.popupOpen = ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId) || preFrame.recordDialog
                             || (mHost && mHost->isFilePickerOpen()) || modalOpen || tickInputOpen;
        frameInputs.followThirdPersonOrbit = mReplaySession->isActive() && mReplaySession->isFollowingRecordedPlayer()
                                          && mReplaySession->isFollowThirdPerson();
        auto const postFrame  = core::ui::evaluateOverlayFramePolicy(frameInputs);
        bool const consumeAll = postFrame.consumeAllInput;
        editor::input::setUiVisible(consumeAll);
        if (!topExclusion.empty() && !consumeAll) {
            std::array<core::ui::RectF, 1> const exclusions{topExclusion};
            AndroidInputBridge::instance().setOverlayPassthroughExclusions(exclusions);
        } else {
            AndroidInputBridge::instance().setOverlayPassthroughExclusions({});
        }
        AndroidInputBridge::instance().setOverlayHitRects(hitRects, consumeAll);
    }

    std::string                                               mModId;
    std::filesystem::path                                     mModDir;
    std::unique_ptr<AndroidPlatformHost>                      mHost;
    std::unique_ptr<io::LibzipArchive>                        mZipArchive;
    std::unique_ptr<io::StbImageCodec>                        mImageCodec;
    std::unique_ptr<audio::external::AvAudioFileDecoder>      mAudioFileDecoder;
    std::unique_ptr<state::FilePreferencesStore>              mPreferencesStore;
    std::unique_ptr<AndroidAAudioOutput>                      mAudioOutput;
    std::unique_ptr<AndroidNativePacketCodec>                 mPacketCodec;
    std::unique_ptr<AndroidFmodGainStage>                     mGameAudioGainStage;
    std::unique_ptr<AndroidGameRuntimePort>                   mRuntimePort;
    std::unique_ptr<core::recording::RecordingEngine>         mRecordingEngine;
    std::unique_ptr<AndroidCompatRecorderSource>              mCompatRecorderSource;
    std::unique_ptr<core::replay::GameRuntimeReplayBackend>   mReplayBackend;
    std::shared_ptr<core::replay::ReplayEngine>               mReplaySession;
    std::unique_ptr<AndroidExportFrameCapture>                mExportCapture;
    std::unique_ptr<playback::exporting::ReplayExportService> mExportService;
    bool                                                      mExportRendererAnnounced{false};
    game::WorldGuard                                          mCapabilitySession{};
    uint64_t                                                  mClientTickIndex{0};
    std::atomic<bool>                                         mCapabilityEglReady{false};
    bool                                                      mCapabilityRepoReady{false};
    std::unique_ptr<AndroidRecordingSessionAdapter>           mRecordingSession;
    app::EditorRuntimeHost                                    mEditorRuntime;
    ::playback::app::Playback                                 mUnifiedHost;
    app::PlaybackUiHost                                       mUiHost;
    std::mutex                                                mEnableLifecycleMutex;
    struct EnableOwnership {
        bool cache{}, preview{}, input{}, egl{}, lifecycleCallbacks{}, lifecycle{};
        bool runtime{}, audio{}, capture{}, worldEnv{}, visibility{}, bindings{};
        bool recorderSource{}, seekFreeze{}, sessionsStopped{}, sessionTasksDrained{};
    } mOwned;
    std::mutex mDeferredMutex;
    ALooper*   mDeferredLooper{nullptr};
    int        mDeferredFd{-1};
    int        mDeferredYields{0};
    bool       mLifecycleHooked{false};

    std::atomic<bool>                     mEnabled{false};
    std::atomic<bool>                     mDisablePending{false};
    std::atomic<bool>                     mEncoderDetectionStarted{false};
    std::shared_ptr<std::atomic<bool>>    mAlive;
    std::atomic<bool>                     mStudioPillEnabled{true};
    std::atomic<bool>                     mNativeUiPackPresent{false};
    std::atomic<bool>                     mExportingActive{false};
    core::ui::FloatingPillState           mStudioPill{};
    std::atomic<bool>                     mHadCameraActive{false};
    std::atomic<bool>                     mAutoPausedRecording{false};
    std::atomic<bool>                     mTouchMovementHidden{false};
    AndroidActivityLifecycleHook          mActivityLifecycleHook;
    std::mutex                            mReplayTickMutex;
    std::mutex                            mEditorTickMutex;
    std::chrono::steady_clock::time_point mLastReplayTickTime{};
};

} // namespace playback::platform::android

PL_REGISTER_MOD(
    playback::platform::android::PlaybackAndroidMod,
    playback::platform::android::PlaybackAndroidMod::instance()
)

#endif
