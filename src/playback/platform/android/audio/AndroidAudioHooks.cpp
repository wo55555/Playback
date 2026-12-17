#if defined(__ANDROID__)

#include "playback/platform/android/audio/AndroidAudioHooks.h"
#include "playback/audio/AudioHooks.h"
#include "playback/audio/FmodMinimal.h"
#include "playback/audio/PreviewAudio.h"
#include "playback/platform/android/runtime/AndroidGameRuntime.h"
#include "playback/ports/PlatformHost.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <dlfcn.h>
#include <jni.h>
#include <memory>
#include <mutex>
#include <utility>

#if defined(PLAYBACK_ANDROID_PRELOADER)
#include <pl/memory/Hook.hpp>
#endif

namespace playback::audio::hooks {
namespace {

fmod::CApi                    gApi{};
std::shared_ptr<Policy const> gPolicy;
std::mutex                    gSystemMutex;
FmodSystemSnapshot            gSystem{};
void*                         gSoundSystem{};
std::condition_variable       gDrained;
std::atomic<unsigned>         gActiveCalls{};
bool                          gAcceptCalls{}; // guarded by gSystemMutex
std::atomic<bool>             gCallbacksEnabled{};
std::atomic_flag              gChangingHooks = ATOMIC_FLAG_INIT;
std::atomic<bool>             gGateUpdateFloat{};
thread_local unsigned         gDriveDepth{};

struct Hook {
    void* original{};
#if defined(PLAYBACK_ANDROID_PRELOADER)
    pl::memory::FuncPtr target{};
    pl::memory::FuncPtr detour{};

    template <class Target, class Fn>
    bool attach(Target address, Fn replacement) {
        if (!address) return false;
        auto entry = reinterpret_cast<pl::memory::FuncPtr>(address);
        auto hook  = reinterpret_cast<pl::memory::FuncPtr>(replacement);
        if (pl::memory::hook(entry, hook, &original, pl::memory::HookPriority::Normal) != 0) return false;
        target = entry;
        detour = hook;
        return original != nullptr;
    }
#endif

    bool detach() {
#if defined(PLAYBACK_ANDROID_PRELOADER)
        // HookHandle::reset discards the result. Retain failed registrations for the next drain attempt.
        if (target && !pl::memory::unhook(target, detour)) return false;
        target = detour = nullptr;
#endif
        return true;
    }
};

Hook    gUpdate, gInit, gPlaySound, gUpdateFloat, gEnable, gSetOutputDevice, gStreamPause;
void*   gLibrary{};
int32_t gFmodSystemOff{-1};

// Survives uninstall(); the host may inject it before hooks are installed.
std::atomic<void*> gJavaVm{};

JavaVM* findJavaVm() {
    if (auto* injected = static_cast<JavaVM*>(gJavaVm.load(std::memory_order_acquire))) return injected;
    using GetVMs = jint (*)(JavaVM**, jsize, jsize*);
    // Same probe order as AndroidJniBridge::findVm: default, then nativehelper, then art.
    for (auto* name : {"", "libnativehelper.so", "libart.so"}) {
        void* handle = *name ? dlopen(name, RTLD_NOW | RTLD_NOLOAD) : RTLD_DEFAULT;
        if (*name && !handle) continue;
        auto    getVMs = reinterpret_cast<GetVMs>(dlsym(handle, "JNI_GetCreatedJavaVMs"));
        JavaVM* vm{};
        jsize   count{};
        bool    ok = getVMs && getVMs(&vm, 1, &count) == JNI_OK && count > 0;
        if (*name) dlclose(handle);
        if (ok && vm) return vm;
    }
    return nullptr;
}

struct ScopedJniAttach {
    JavaVM* vm{};
    bool    attached{};

    ScopedJniAttach() : vm(findJavaVm()) {
        if (!vm) {
            ports::logWarn("FMOD JNI attach: JavaVM unavailable");
            return;
        }
        JNIEnv* env{};
        if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) == JNI_EDETACHED) {
            attached = vm->AttachCurrentThread(&env, nullptr) == JNI_OK;
            if (!attached) ports::logWarn("FMOD JNI attach: AttachCurrentThread failed");
        }
    }
    ScopedJniAttach(ScopedJniAttach const&)            = delete;
    ScopedJniAttach& operator=(ScopedJniAttach const&) = delete;
    ~ScopedJniAttach() {
        if (attached) vm->DetachCurrentThread();
    }
};

#if defined(PLAYBACK_ANDROID_PRELOADER)
using PlaySoundFn = int (*)(void*, void*, void*, bool, void**);
using SetPausedFn = int (*)(void*, bool);
PlaySoundFn              gCppPlaySound{};
SetPausedFn              gCppSetPaused{};
decltype(gApi.setOutput) gRawSetOutput{};
decltype(gApi.setDriver) gRawSetDriver{};

void* symbol(char const* name) {
    if (gLibrary) {
        if (auto* address = dlsym(gLibrary, name)) return address;
    }
    return dlsym(RTLD_DEFAULT, name);
}

void* resolve(char const* first, char const* second) {
    if (auto* address = symbol(first)) return address;
    return symbol(second);
}

void resolveApi() {
    auto bind = []<class Fn>(Fn& fn, char const* c, char const* cpp) { fn = reinterpret_cast<Fn>(resolve(c, cpp)); };
    bind(gApi.getOutput, "FMOD_System_GetOutput", "_ZN4FMOD6System9getOutputEP15FMOD_OUTPUTTYPE");
    bind(gRawSetOutput, "FMOD_System_SetOutput", "_ZN4FMOD6System9setOutputE15FMOD_OUTPUTTYPE");
    if (gRawSetOutput) {
        gApi.setOutput = [](void* system, int output) {
            FmodCallScope call;
            if (!call) return -1;
            auto const      setOutput = gRawSetOutput;
            ScopedJniAttach jni;
            return setOutput(system, output);
        };
    }
    bind(gApi.getDriver, "FMOD_System_GetDriver", "_ZN4FMOD6System9getDriverEPi");
    bind(gRawSetDriver, "FMOD_System_SetDriver", "_ZN4FMOD6System9setDriverEi");
    if (gRawSetDriver) {
        gApi.setDriver = [](void* system, int driver) {
            FmodCallScope call;
            if (!call) return -1;
            auto const      setDriver = gRawSetDriver;
            ScopedJniAttach jni;
            return setDriver(system, driver);
        };
    }
    bind(gApi.getChannelsPlaying, "FMOD_System_GetChannelsPlaying", "_ZN4FMOD6System18getChannelsPlayingEPiS1_");
    bind(
        gApi.getMasterChannelGroup,
        "FMOD_System_GetMasterChannelGroup",
        "_ZN4FMOD6System21getMasterChannelGroupEPPNS_12ChannelGroupE"
    );
    bind(gApi.createDSP, "FMOD_System_CreateDSP", "_ZN4FMOD6System9createDSPEPK20FMOD_DSP_DESCRIPTIONPPNS_3DSPE");
    bind(gApi.groupGetNumDSPs, "FMOD_ChannelGroup_GetNumDSPs", "_ZN4FMOD14ChannelControl10getNumDSPsEPi");
    bind(gApi.groupGetDSPIndex, "FMOD_ChannelGroup_GetDSPIndex", "_ZN4FMOD14ChannelControl11getDSPIndexEPNS_3DSPEPi");
    bind(gApi.groupAddDSP, "FMOD_ChannelGroup_AddDSP", "_ZN4FMOD14ChannelControl6addDSPEiPNS_3DSPE");
    bind(gApi.groupRemoveDSP, "FMOD_ChannelGroup_RemoveDSP", "_ZN4FMOD14ChannelControl9removeDSPEPNS_3DSPE");
    bind(gApi.groupStop, "FMOD_ChannelGroup_Stop", "_ZN4FMOD14ChannelControl4stopEv");
    bind(gApi.dspRelease, "FMOD_DSP_Release", "_ZN4FMOD3DSP7releaseEv");
    bind(gApi.channelStop, "FMOD_Channel_Stop", "_ZN4FMOD14ChannelControl4stopEv");
    bind(gApi.groupGetName, "FMOD_ChannelGroup_GetName", "_ZN4FMOD12ChannelGroup7getNameEPci");
    bind(
        gApi.createSound,
        "FMOD_System_CreateSound",
        "_ZN4FMOD6System11createSoundEPKcjP22FMOD_CREATESOUNDEXINFOPPNS_5SoundE"
    );
    bind(gApi.soundRelease, "FMOD_Sound_Release", "_ZN4FMOD5Sound7releaseEv");
    bind(gApi.channelSetVolume, "FMOD_Channel_SetVolume", "_ZN4FMOD14ChannelControl9setVolumeEf");
    bind(gApi.channelSetPitch, "FMOD_Channel_SetPitch", "_ZN4FMOD14ChannelControl8setPitchEf");

    // The C exports take an integer flag; the member functions take bool.
    gApi.playSound = reinterpret_cast<decltype(gApi.playSound)>(symbol("FMOD_System_PlaySound"));
    gCppPlaySound  = reinterpret_cast<PlaySoundFn>(
        symbol("_ZN4FMOD6System9playSoundEPNS_5SoundEPNS_12ChannelGroupEbPPNS_7ChannelE")
    );
    if (!gApi.playSound && gCppPlaySound) {
        gApi.playSound = [](void* system, void* sound, void* group, int paused, void** channel) {
            FmodCallScope call;
            return call ? gCppPlaySound(system, sound, group, paused != 0, channel) : -1;
        };
    }
    gApi.channelSetPaused = reinterpret_cast<decltype(gApi.channelSetPaused)>(symbol("FMOD_Channel_SetPaused"));
    if (!gApi.channelSetPaused) {
        gCppSetPaused = reinterpret_cast<SetPausedFn>(symbol("_ZN4FMOD14ChannelControl9setPausedEb"));
        if (gCppSetPaused) {
            gApi.channelSetPaused = [](void* channel, int paused) {
                FmodCallScope call;
                return call ? gCppSetPaused(channel, paused != 0) : -1;
            };
        }
    }
}

// Caller holds gSystemMutex. A successful init can reuse the same address.
void captureSystem(void* system, bool initialized = false) {
    if (initialized || gSystem.system != system) {
        gSystem.system = system;
        ++gSystem.generation;
    }
}

int updateDetour(void* system) {
    FmodCallScope call;
    if (!call) return fmod::FMOD_OK;
    {
        std::lock_guard lock(gSystemMutex);
        if (gCallbacksEnabled.load()) captureSystem(system);
    }
    auto policy = std::atomic_load(&gPolicy);
    if (gCallbacksEnabled.load() && policy && policy->shouldGateUpdate && policy->shouldGateUpdate())
        return fmod::FMOD_OK;
    auto const original = origUpdateFn();
    return original ? original(system) : -1;
}

int initDetour(void* system, int channels, unsigned flags, void* extra) {
    FmodCallScope call;
    if (!call) return -1;
    auto const original = reinterpret_cast<decltype(&initDetour)>(gInit.original);
    if (!original) return -1;
    int const result = original(system, channels, flags, extra);
    if (result == fmod::FMOD_OK) {
        {
            std::lock_guard lock(gSystemMutex);
            if (!gCallbacksEnabled.load()) return result;
            captureSystem(system, true);
        }
        auto policy = std::atomic_load(&gPolicy);
        if (gCallbacksEnabled.load() && policy && policy->onSystemReady) policy->onSystemReady(system);
    }
    return result;
}

template <class Flag>
int playSoundDetour(void* system, void* sound, void* group, Flag paused, void** channel) {
    FmodCallScope call;
    if (!call) return -1;
    auto const original = reinterpret_cast<decltype(&playSoundDetour<Flag>)>(gPlaySound.original);
    if (!original) return -1;
    int const result = original(system, sound, group, paused, channel);
    if (gCallbacksEnabled.load() && result == fmod::FMOD_OK && channel && *channel && group
        && preview::shouldDropNewSounds()) {
        char name[128]{};
        if (gApi.groupGetName(group, name, sizeof(name)) == fmod::FMOD_OK && std::strncmp(name, "Sound", 5) == 0)
            gApi.channelStop(*channel);
    }
    return result;
}

void updateFloatDetour(void* soundSystem, float dt) {
    FmodCallScope call;
    if (!call) return;
    {
        std::lock_guard lock(gSystemMutex);
        if (gCallbacksEnabled.load()) {
            gSoundSystem = soundSystem;
            if (!soundSystem) {
                captureSystem(nullptr);
            } else if (gFmodSystemOff >= 0) {
                auto const* field = static_cast<uint8_t const*>(soundSystem) + gFmodSystemOff;
                captureSystem(*reinterpret_cast<void* const*>(field));
            }
        }
    }
    if (gCallbacksEnabled.load() && gGateUpdateFloat.load() && !gDriveDepth) return;
    if (auto original = origUpdateFloatFn()) original(soundSystem, dt);
}

void enableDetour(void* soundSystem, bool enable) {
    FmodCallScope call;
    if (!call) return;
    auto policy = std::atomic_load(&gPolicy);
    if (gCallbacksEnabled.load() && policy && policy->deferEnable && policy->deferEnable(enable)) return;
    if (auto original = origEnableFn()) original(soundSystem, enable);
}

void setOutputDeviceDetour(void* soundSystem, void const* deviceId) {
    FmodCallScope call;
    if (!call) return;
    auto policy = std::atomic_load(&gPolicy);
    if (gCallbacksEnabled.load() && policy && policy->deferSetOutputDevice && policy->deferSetOutputDevice(deviceId))
        return;
    if (auto original = origSetOutputDeviceFn()) original(soundSystem, deviceId);
}

void streamPauseDetour(void* soundSystem, uint64_t key) {
    FmodCallScope call;
    if (!call) return;
    auto policy = std::atomic_load(&gPolicy);
    if (gCallbacksEnabled.load() && policy && policy->skipStreamPauseWait && policy->skipStreamPauseWait()) return;
    if (auto original = reinterpret_cast<decltype(&streamPauseDetour)>(gStreamPause.original))
        original(soundSystem, key);
}
#endif

struct HookChange {
    ~HookChange() { gChangingHooks.clear(); }
};

bool detachAndDrain();
} // namespace

FmodCallScope::FmodCallScope() noexcept {
    std::lock_guard lock(gSystemMutex);
    mActive = gAcceptCalls;
    if (mActive) ++gActiveCalls;
}

FmodCallScope::~FmodCallScope() {
    if (!mActive) return;
    std::lock_guard lock(gSystemMutex);
    if (--gActiveCalls == 0 && !gCallbacksEnabled.load()) gDrained.notify_all();
}

void setJavaVm(void* javaVm) noexcept { gJavaVm.store(javaVm, std::memory_order_release); }

bool install() {
#if defined(PLAYBACK_ANDROID_PRELOADER)
    if (gChangingHooks.test_and_set()) return false;
    HookChange change;
    {
        std::lock_guard lock(gSystemMutex);
        if (gAcceptCalls) return gCallbacksEnabled.load(); // Do not overwrite a pending drain.
    }
    auto const targets = platform::android::AndroidGameRuntime::instance().soundSystemFmodTargets();
    gLibrary = dlopen("libfmod.so", RTLD_NOLOAD | RTLD_NOW);
    if (!gLibrary) gLibrary = dlopen("libfmod.so", RTLD_LAZY);
    resolveApi();
    {
        std::lock_guard lock(gSystemMutex);
        gFmodSystemOff = targets.fmodSystemOff;
        gAcceptCalls   = true;
        gCallbacksEnabled.store(true);
    }
    if (!gUpdate.attach(resolve("_ZN4FMOD6System6updateEv", "FMOD_System_Update"), &updateDetour)
        || !gInit.attach(resolve("_ZN4FMOD6System4initEijPv", "FMOD_System_Init"), &initDetour)
        || !gUpdateFloat.attach(targets.updateFloat, &updateFloatDetour)
        || !gEnable.attach(targets.enable, &enableDetour)
        || !gSetOutputDevice.attach(targets.setOutputDevice, &setOutputDeviceDetour)
        || !gStreamPause.attach(targets.streamPause, &streamPauseDetour)) {
        ports::logWarn("Export audio hooks: incomplete; audio export disabled");
        (void)detachAndDrain();
        return false;
    }
    if (!gApi.channelStop || !gApi.groupGetName
        || !(
            gCppPlaySound ? gPlaySound.attach(gCppPlaySound, &playSoundDetour<bool>)
                          : gPlaySound.attach(gApi.playSound, &playSoundDetour<int>)
        )) {
        ports::logWarn("Preview audio: silent while paused is unavailable");
    }
    return true;
#else
    return false;
#endif
}

namespace {
bool detachAndDrain() {
    {
        std::lock_guard lock(gSystemMutex);
        gCallbacksEnabled.store(false);
        // Stop publishing live handles as soon as the hooks stop tracking FMOD generations.
        gSystem.system = nullptr;
        ++gSystem.generation;
        gSoundSystem = nullptr;
    }
    std::atomic_store(&gPolicy, std::shared_ptr<Policy const>{});
    setGateUpdateFloat(false);
    Hook* const hooks[]{&gPlaySound, &gStreamPause, &gSetOutputDevice, &gEnable, &gUpdateFloat, &gInit, &gUpdate};
    bool        detached = true;
    for (auto* hook : hooks) {
        if (!hook->detach()) detached = false;
    }
    {
        std::unique_lock lock(gSystemMutex);
        bool const drained = gDrained.wait_for(lock, std::chrono::seconds(1), [] { return gActiveCalls.load() == 0; });
        if (!detached || !drained) return false;
        // Close admission under the same lock as the zero check, including for late detour entries.
        gAcceptCalls   = false;
        gFmodSystemOff = -1;
    }
    preview::reset();
    for (auto* hook : hooks) hook->original = nullptr;
    gApi = {};
#if defined(PLAYBACK_ANDROID_PRELOADER)
    gCppPlaySound = nullptr;
    gCppSetPaused = nullptr;
    gRawSetOutput = nullptr;
    gRawSetDriver = nullptr;
#endif
    if (gLibrary) dlclose(std::exchange(gLibrary, nullptr));
    return true;
}
} // namespace

bool tryUninstall() {
    if (gChangingHooks.test_and_set()) return false;
    HookChange change;
    return detachAndDrain();
}

void uninstall() { (void)tryUninstall(); }

void setPolicy(Policy policy) { std::atomic_store(&gPolicy, std::make_shared<Policy const>(std::move(policy))); }
OrigUpdateFn       origUpdateFn() { return reinterpret_cast<OrigUpdateFn>(gUpdate.original); }
FmodSystemSnapshot currentSystemSnapshot() noexcept {
    std::lock_guard lock(gSystemMutex);
    return gSystem;
}
void*             currentSystem() { return currentSystemSnapshot().system; }
OrigUpdateFloatFn origUpdateFloatFn() { return reinterpret_cast<OrigUpdateFloatFn>(gUpdateFloat.original); }
void*             currentSoundSystem() {
    std::lock_guard lock(gSystemMutex);
    return gSoundSystem;
}
void setGateUpdateFloat(bool gate) { gGateUpdateFloat.store(gate); }
UpdateFloatDriveScope::UpdateFloatDriveScope() { ++gDriveDepth; }
UpdateFloatDriveScope::~UpdateFloatDriveScope() { --gDriveDepth; }
OrigEnableFn          origEnableFn() { return reinterpret_cast<OrigEnableFn>(gEnable.original); }
OrigSetOutputDeviceFn origSetOutputDeviceFn() {
    return reinterpret_cast<OrigSetOutputDeviceFn>(gSetOutputDevice.original);
}
fmod::CApi const& fmodApi() { return gApi; }

} // namespace playback::audio::hooks

#endif
