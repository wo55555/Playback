#if defined(PLAYBACK_ANDROID_PRELOADER)

#include "playback/platform/android/AndroidRuntimeBootstrap.h"

#include "playback/audio/AudioHooks.h"
#include "playback/audio/ExternalAudioCache.h"
#include "playback/audio/ExternalAudioPreview.h"
#include "playback/exporting/EncoderDetection.h"
#include "playback/exporting/ExportActivity.h"
#include "playback/exporting/FrameWorkerPool.h"
#include "playback/game/caps/PacketBridgeCap.h"
#include "playback/game/caps/RenderAudioCap.h"
#include "playback/game/caps/SessionCap.h"
#include "playback/platform/android/AndroidJniBridge.h"
#include "playback/platform/android/audio/AndroidAudioHooks.h"
#include "playback/platform/android/input/AndroidInputBridge.h"
#include "playback/platform/android/mc/Context.h"
#include "playback/platform/android/renderer/AndroidEglOverlay.h"
#include "playback/platform/android/renderer/AndroidHudOverlay.h"
#include "playback/platform/android/runtime/AndroidBlockOverrideHooks.h"
#include "playback/state/EditorContext.h"
#include "playback/utils/Log.h"
#include "playback/visuals/ReplayWorldEnvState.h"

#include <dlfcn.h>
#include <jni.h>
extern "C" {
#include <libavcodec/jni.h>
}

namespace playback::platform::android {
namespace {
void* findJavaVm() {
    using Query = jint (*)(JavaVM**, jsize, jsize*);
    auto query = reinterpret_cast<Query>(dlsym(RTLD_DEFAULT, "JNI_GetCreatedJavaVMs"));
    for (auto lib : {"libnativehelper.so", "libart.so"}) {
        if (query) break;
        if (auto* handle = dlopen(lib, RTLD_NOLOAD | RTLD_NOW)) {
            query = reinterpret_cast<Query>(dlsym(handle, "JNI_GetCreatedJavaVMs"));
            dlclose(handle);
        }
    }
    JavaVM* vm{};
    jsize count{};
    return query && query(&vm, 1, &count) == JNI_OK && count ? vm : nullptr;
}

game::WorldGuard publishedGuard(game::Context& context) {
    std::lock_guard lock(context.mutex);
    return context.session.guard;
}
} // namespace

void AndroidRuntimeBootstrap::configure(void* vm) {
    if (!vm) vm = findJavaVm();
    AndroidJniBridge::instance().setJavaVm(vm);
    audio::hooks::setJavaVm(vm);
    AndroidEglOverlay::instance().setJavaVm(vm);
    if (vm) av_jni_set_java_vm(vm, nullptr);
}

bool AndroidRuntimeBootstrap::installSurface(std::function<void(int, int, float)> frame) {
    auto& input = AndroidInputBridge::instance();
    auto& overlay = AndroidEglOverlay::instance();
    input.install();
    if (!input.isInstalled() || !overlay.installHook()) return false;
    overlay.setFrameRenderCallback(std::move(frame));
    return mActivity.install([] {
        audio::external::stopPreview();
        AndroidEglOverlay::instance().onActivityPause();
    }, [] { AndroidEglOverlay::instance().onActivityResume(); });
}

bool AndroidRuntimeBootstrap::installRuntime(std::function<void()> update) {
    mCache = true;
    audio::external::startupAudioCache();
    mPreview = true;
    audio::external::startupPreview();
    auto& rt = game::runtime();
    mDrained = false;
    mRuntime = true;
    if (!rt.initialize()) return false;
    mAudio = true;
    if (!audio::hooks::install()) return false;
    mCapture = true;
    if (!game::audioCaptureAvailable())
        log::info(game::activeContext(), "Android audio capture awaiting FMOD mixer");
    if (!AndroidEglOverlay::instance().isHooked()) return false;
    // Optional native hooks are reported independently by AndroidCapabilityProbe.
    mEnvironment = true;
    visuals::setReplaySolidSkyHooksReady(rt.setSolidSkyEnabled(true) && rt.isWorldEnvHooked());
    visuals::setReplaySolidSkySupportProbe([]() noexcept {
        return visuals::areReplaySolidSkyHooksReady() && game::runtime().isSolidSkyHooked();
    });
    mVisibility = rt.setEntityRenderHooksEnabled(true);
    mRenderChunk = rt.setRenderChunkHooksEnabled(true);
    (void)installBlockOverrideCaptureHooks();

    auto& context = game::activeContext();
    rt.setSeekFreezeInputProvider([&context] {
        core::replay::SeekFreezeInputs inputs;
        {
            std::lock_guard lock(context.mutex);
            auto const& mode = context.simulation;
            auto const& session = context.session;
            inputs.replayActive = mode.isolated;
            inputs.joinedReplayWorld = mode.joined && context.seekPending.has_value();
            inputs.exportActive = mode.exportTimeline || context.offline.has_value()
                               || exporting::isExportActivityActive() || exporting::isOfflineRenderActivityActive();
            inputs.seekPending = mode.joined && context.seekPending.value_or(false);
            inputs.dimensionTransitionPending =
                (mode.joined && mode.dimensionTransitionPending) || session.waitingForDimensionAck;
            auto const* ctx = context.editorContext;
            inputs.waitingForScreenClose = session.screenOpen || session.loadingScreenVisible
                                        || (ctx && ctx->isWaitingForScreenClose());
        }
        AndroidEglOverlay::instance().setSeekFreezeCaptureArmed(inputs.joinedReplayWorld && !inputs.exportActive);
        return inputs;
    });
    mFreeze = rt.setSeekFreezeEnabled(true);
    mBound = true;
    rt.setNativeUiCallbacks(makeHudCallbacks());
    rt.setPacketRecordCallback([&context](game::PacketView const& packet) {
        mc::dispatchPacket(context, packet);
    });
    if (!rt.setMemorySoundRecordCallback([&context](game::MemorySoundEvent sound) {
            auto const guard = publishedGuard(context);
            if (guard.sessionId != sound.guard.sessionId) return;
            sound.guard = guard;
            mc::dispatchMemorySound(context, sound);
        })) {
        log::error(context, "Android memory sound recording requires both loadFromMemory and playAt hooks");
        return false;
    }
    rt.setClientUpdateCallback(std::move(update));
    return true;
}

bool AndroidRuntimeBootstrap::shutdown() {
    auto& rt = game::runtime();
    auto& overlay = AndroidEglOverlay::instance();
    auto& input = AndroidInputBridge::instance();
    overlay.setFrameRenderCallback({});
    if (mActivity.hasRetainedState() && (!mActivity.uninstall() || mActivity.hasRetainedState())) return false;
    if (mBound) {
        rt.setTickCallback({});
        rt.setClientUpdateCallback({});
        rt.setMemorySoundRecordCallback({});
        rt.setPacketRecordCallback({});
        rt.setNativeUiCallbacks({});
        {
            std::lock_guard lock(game::activeContext().mutex);
            game::activeContext().seekPending.reset();
        }
        resetHudOverlay();
        mBound = false;
    }
    if (mRuntime && !mDrained && rt.isInitialized() && !rt.isStopping()) {
        rt.restoreExportRenderSize();
        if (!rt.flushGameThreadTasks() || rt.hasPendingExportViewportRestore()) return false;
        mDrained = true;
    }
    if (mFreeze && !rt.setSeekFreezeEnabled(false)) return false;
    mFreeze = false;
    rt.setSeekFreezeInputProvider({});
    overlay.setSeekFreezeCaptureArmed(false);
    if (mRenderChunk && !rt.setRenderChunkHooksEnabled(false)) return false;
    mRenderChunk = false;
    if (mVisibility && !rt.setEntityRenderHooksEnabled(false)) return false;
    mVisibility = false;
    if (mEnvironment) {
        if (!rt.setSolidSkyEnabled(false)) return false;
        visuals::setReplaySolidSkyHooksReady(false);
        visuals::setReplaySolidSkySupportProbe(nullptr);
        mEnvironment = false;
    }
    if (mCapture && !game::isOk(game::audio::releaseAudioResources(game::activeContext()))) return false;
    mCapture = false;
    if (mAudio && (!audio::hooks::tryUninstall() || audio::hooks::hasRetainedState())) return false;
    mAudio = false;
    if (!uninstallBlockOverrideCaptureHooks()) return false;
    if (mRuntime && (!rt.shutdown() || rt.hasRetainedState() || !rt.waitForActiveDetours(1000))) return false;
    mRuntime = false;
    if (overlay.hasRetainedState() && (!overlay.uninstallHook() || overlay.hasRetainedState())) return false;
    if (input.hasRetainedState() && (!input.uninstall() || input.hasRetainedState())) return false;
    if (mPreview) audio::external::shutdownPreview();
    mPreview = false;
    if (mCache) audio::external::shutdownAudioCache();
    mCache = false;
    exporting::shutdownSharedFrameWorkerPool();
    exporting::shutdownEncoderDetection();
    return true;
}
} // namespace playback::platform::android

#endif
