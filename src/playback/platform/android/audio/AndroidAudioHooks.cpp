#if defined(__ANDROID__)

#include "playback/platform/android/audio/AndroidAudioHooks.h"
#include "playback/audio/AudioHooks.h"
#include "playback/audio/ExportAudioCapture.h"
#include "playback/audio/FmodMinimal.h"
#include "playback/audio/PreviewAudio.h"
#include "playback/platform/android/runtime/AndroidGameRuntime.h"
#include "playback/ports/PlatformHost.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <dlfcn.h>
#include <jni.h>
#include <memory>
#include <mutex>
#include <type_traits>
#include <utility>
#include <vector>

#if defined(PLAYBACK_ANDROID_PRELOADER)
#include <pl/memory/Hook.hpp>
#endif

namespace playback::audio::hooks {
namespace {

struct SystemRegistry {
    static constexpr size_t kReleaseHistoryCapacity = 128;

    FmodSystemSnapshot                                      active{};
    uint64_t                                                nextGeneration{0};
    std::vector<FmodSystemSnapshot>                         live;
    std::vector<void*>                                      releasing;
    std::array<FmodSystemSnapshot, kReleaseHistoryCapacity> released{};
    size_t                                                  releasedHead{0};
    size_t                                                  releasedCount{0};

    [[nodiscard]] bool isReleasing(void* system) const noexcept {
        return std::find(releasing.begin(), releasing.end(), system) != releasing.end();
    }

    void recordReleased(void* system, uint64_t generation) noexcept {
        if (!system || generation == 0) return;
        released[releasedHead] = {system, generation};
        releasedHead           = (releasedHead + 1) % kReleaseHistoryCapacity;
        if (releasedCount < kReleaseHistoryCapacity) ++releasedCount;
    }

    void observe(void* system) {
        if (!system || isReleasing(system)) return;
        if (!live.empty() && live.back().system == system) {
            active = live.back();
            return;
        }
        for (auto it = live.begin(); it != live.end(); ++it) {
            if (it->system == system) {
                auto const entry = *it;
                live.erase(it);
                live.push_back(entry);
                active = entry;
                return;
            }
        }
        auto const entry = FmodSystemSnapshot{system, ++nextGeneration};
        live.push_back(entry);
        active = entry;
    }

    void clearActiveWithoutRelease() noexcept {
        if (active.system != nullptr) active = {nullptr, ++nextGeneration};
    }

    void onInitialized(void* system) {
        if (!system) return;
        for (auto it = live.begin(); it != live.end(); ++it) {
            if (it->system == system) {
                recordReleased(it->system, it->generation);
                live.erase(it);
                break;
            }
        }
        auto const entry = FmodSystemSnapshot{system, ++nextGeneration};
        live.push_back(entry);
        active = entry;
    }

    uint64_t beginRelease(void* system) {
        if (!system) return 0;
        releasing.push_back(system);
        uint64_t releasedGeneration = 0;
        for (auto it = live.begin(); it != live.end(); ++it) {
            if (it->system == system) {
                releasedGeneration = it->generation;
                recordReleased(it->system, it->generation);
                live.erase(it);
                break;
            }
        }
        if (active.system == system) {
            active = live.empty() ? FmodSystemSnapshot{nullptr, ++nextGeneration} : live.back();
        }
        return releasedGeneration;
    }

    void endRelease(void* system) noexcept {
        if (!system) return;
        for (auto it = releasing.rbegin(); it != releasing.rend(); ++it) {
            if (*it == system) {
                releasing.erase((it + 1).base());
                break;
            }
        }
    }

    void clearOnUninstall() noexcept {
        live.clear();
        active = {nullptr, ++nextGeneration};
    }

    [[nodiscard]] bool isLive(void* system, uint64_t generation) const noexcept {
        if (!system || generation == 0) return false;
        for (auto const& entry : live) {
            if (entry.system == system) return entry.generation == generation;
        }
        return false;
    }

    [[nodiscard]] bool hasConfirmedRelease(void* system, uint64_t generation) const noexcept {
        if (!system || generation == 0) return false;
        for (size_t i = 0; i < releasedCount; ++i) {
            auto const& entry = released[i];
            if (entry.system == system && entry.generation == generation) return true;
        }
        return false;
    }
};

fmod::CApi                    gApi{};
std::shared_ptr<Policy const> gPolicy;
std::mutex                    gSystemMutex;
SystemRegistry                gSystems{};
void*                         gSoundSystem{};
uint64_t                      gInstallEpoch{0};
std::condition_variable       gDrained;
std::atomic<unsigned>         gActiveCalls{};
bool                          gAcceptCalls{}; // guarded by gSystemMutex
std::atomic<bool>             gCallbacksEnabled{};
std::atomic_flag              gChangingHooks = ATOMIC_FLAG_INIT;
std::atomic<bool>             gGateUpdateFloat{};
thread_local unsigned         gDriveDepth{};

struct ReleaseGuard {
    void* system{};
    ~ReleaseGuard() {
        if (!system) return;
        std::lock_guard lock(gSystemMutex);
        gSystems.endRelease(system);
    }
};

std::mutex              gHookMutex;
std::condition_variable gHookCv;
std::atomic<unsigned>   gActiveDetourCalls{};
unsigned                gActiveTrampolineCalls{}; // guarded by gHookMutex, as are the slots and flags below
bool                    gUnhooking{};
bool                    gDrainPending{};
thread_local int        tlsDetourDepth{};

struct Hook {
    void* original{};
    bool  hooked{};
#if defined(PLAYBACK_ANDROID_PRELOADER)
    pl::memory::FuncPtr target{};
    pl::memory::FuncPtr detour{};

    template <class Target, class Fn>
    bool attach(Target address, Fn replacement) {
        if (!address) return false;
        auto            entry = reinterpret_cast<pl::memory::FuncPtr>(address);
        auto            hook  = reinterpret_cast<pl::memory::FuncPtr>(replacement);
        std::lock_guard lock(gHookMutex);
        if (pl::memory::hook(entry, hook, &original, pl::memory::HookPriority::Normal) != 0) return false;
        target = entry;
        detour = hook;
        hooked = true;
        return original != nullptr;
    }
#else
    void* target{};
#endif

    // Caller holds gHookMutex and has drained all trampoline leases.
    bool detach() {
        if (!hooked) return true;
#if defined(PLAYBACK_ANDROID_PRELOADER)
        // HookHandle::reset discards the result. Retain failed registrations for the next drain attempt.
        if (!pl::memory::unhook(target, detour)) return false;
#endif
        hooked   = false;
        original = nullptr; // The trampoline is gone. Keep target for already-entered detours.
        return true;
    }
};

Hook gUpdate, gInit, gRelease, gPlaySound, gUpdateFloat, gEnable, gSetOutputDevice, gStreamPause;
Hook* const
        gHooks[]{&gPlaySound, &gStreamPause, &gSetOutputDevice, &gEnable, &gUpdateFloat, &gRelease, &gInit, &gUpdate};
void*   gLibrary{};
int32_t gFmodSystemOff{-1};

template <class Fn>
struct TrampolineLease {
    Fn   fn{};
    bool usedTrampoline{};

    explicit TrampolineLease(Hook const& slot) {
        ++gActiveDetourCalls; // Count entries even while they wait for an unhook decision.
        {
            std::unique_lock lock(gHookMutex);
            // Nested calls must be able to complete the outer lease that teardown is waiting for.
            if (!tlsDetourDepth) gHookCv.wait(lock, [] { return !gUnhooking; });
            usedTrampoline = slot.hooked;
            if (usedTrampoline) {
                ++gActiveTrampolineCalls;
                fn = reinterpret_cast<Fn>(slot.original);
            } else {
                fn = reinterpret_cast<Fn>(slot.target);
            }
        }
        ++tlsDetourDepth;
    }
    TrampolineLease(TrampolineLease const&)            = delete;
    TrampolineLease& operator=(TrampolineLease const&) = delete;
    ~TrampolineLease() {
        --tlsDetourDepth;
        std::lock_guard lock(gHookMutex);
        bool const      lastTrampoline = usedTrampoline && --gActiveTrampolineCalls == 0;
        if (--gActiveDetourCalls == 0 || lastTrampoline) gHookCv.notify_all();
    }

    bool callbacksEnabled() const { return usedTrampoline && gCallbacksEnabled.load(); }
};

// Export may cache the returned pointer. Resolve and pin the actual original at invocation time.
template <Hook& Slot, class Result, class... Args>
Result callOriginal(Args... args) {
    TrampolineLease<Result (*)(Args...)> lease(Slot);
    if (lease.fn) return lease.fn(args...);
    if constexpr (!std::is_void_v<Result>) return -1;
}

template <Hook& Slot, class Fn>
Fn leasedOriginal() {
    std::lock_guard lock(gHookMutex);
    if (!Slot.hooked || !Slot.original) return nullptr;
    return &callOriginal<Slot>;
}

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

// Caller holds gSystemMutex.
void captureSystem(void* system) {
    if (!system) {
        gSystems.clearActiveWithoutRelease();
    } else {
        gSystems.observe(system);
    }
}

int updateDetour(void* system) {
    TrampolineLease<OrigUpdateFn> lease(gUpdate);
    if (FmodCallScope call; call && lease.callbacksEnabled()) {
        if (system) {
            std::lock_guard lock(gSystemMutex);
            if (gCallbacksEnabled.load()) gSystems.observe(system);
        }
        auto policy = std::atomic_load(&gPolicy);
        if (gCallbacksEnabled.load() && policy && policy->shouldGateUpdate && policy->shouldGateUpdate())
            return fmod::FMOD_OK;
    }
    return lease.fn ? lease.fn(system) : -1;
}

int initDetour(void* system, int channels, unsigned flags, void* extra) {
    TrampolineLease<decltype(&initDetour)> lease(gInit);
    if (!lease.fn) return -1;
    uint64_t epoch = 0;
    {
        std::lock_guard lock(gSystemMutex);
        epoch = gInstallEpoch;
    }
    int const result = lease.fn(system, channels, flags, extra);
    if (FmodCallScope call; call && lease.callbacksEnabled() && result == fmod::FMOD_OK && system) {
        {
            std::lock_guard lock(gSystemMutex);
            if (!gCallbacksEnabled.load() || epoch != gInstallEpoch) return result;
            // A successful re-init invalidates DSP handles even when FMOD reuses the address.
            gSystems.onInitialized(system);
        }
        auto policy = std::atomic_load(&gPolicy);
        if (gCallbacksEnabled.load() && policy && policy->onSystemReady) policy->onSystemReady(system);
    }
    return result;
}

int releaseDetour(void* system) {
    TrampolineLease<int (*)(void*)> lease(gRelease);
    ReleaseGuard                    releaseGuard;
    if (FmodCallScope call; call && lease.callbacksEnabled() && system) {
        uint64_t releasedGeneration = 0;
        {
            std::lock_guard lock(gSystemMutex);
            if (gCallbacksEnabled.load()) {
                releasedGeneration  = gSystems.beginRelease(system);
                releaseGuard.system = system;
            }
        }
        if (releasedGeneration != 0) {
            auto policy = std::atomic_load(&gPolicy);
            if (gCallbacksEnabled.load() && policy && policy->onSystemRelease)
                policy->onSystemRelease(system, releasedGeneration);
        }
    }
    return lease.fn ? lease.fn(system) : -1;
}

template <class Flag>
int playSoundDetour(void* system, void* sound, void* group, Flag paused, void** channel) {
    TrampolineLease<decltype(&playSoundDetour<Flag>)> lease(gPlaySound);
    if (!lease.fn) return -1;
    int const     result = lease.fn(system, sound, group, paused, channel);
    FmodCallScope call;
    if (call && lease.callbacksEnabled() && result == fmod::FMOD_OK && channel && *channel && group
        && preview::shouldDropNewSounds()) {
        char name[128]{};
        if (gApi.groupGetName(group, name, sizeof(name)) == fmod::FMOD_OK && std::strncmp(name, "Sound", 5) == 0)
            gApi.channelStop(*channel);
    }
    return result;
}

void updateFloatDetour(void* soundSystem, float dt) {
    TrampolineLease<OrigUpdateFloatFn> lease(gUpdateFloat);
    if (FmodCallScope call; call && lease.callbacksEnabled()) {
        std::lock_guard lock(gSystemMutex);
        if (gCallbacksEnabled.load()) {
            gSoundSystem = soundSystem;
            if (!soundSystem) {
                captureSystem(nullptr);
            } else if (gFmodSystemOff >= 0) {
                auto const* field = static_cast<uint8_t const*>(soundSystem) + gFmodSystemOff;
                captureSystem(*reinterpret_cast<void* const*>(field));
            }
            if (gGateUpdateFloat.load() && !gDriveDepth) return;
        }
    }
    if (lease.fn) lease.fn(soundSystem, dt);
}

void enableDetour(void* soundSystem, bool enable) {
    TrampolineLease<OrigEnableFn> lease(gEnable);
    if (FmodCallScope call; call && lease.callbacksEnabled()) {
        auto policy = std::atomic_load(&gPolicy);
        if (policy && policy->deferEnable && policy->deferEnable(enable)) return;
    }
    if (lease.fn) lease.fn(soundSystem, enable);
}

void setOutputDeviceDetour(void* soundSystem, void const* deviceId) {
    TrampolineLease<OrigSetOutputDeviceFn> lease(gSetOutputDevice);
    if (FmodCallScope call; call && lease.callbacksEnabled()) {
        auto policy = std::atomic_load(&gPolicy);
        if (policy && policy->deferSetOutputDevice && policy->deferSetOutputDevice(deviceId)) return;
    }
    if (lease.fn) lease.fn(soundSystem, deviceId);
}

void streamPauseDetour(void* soundSystem, uint64_t key) {
    TrampolineLease<decltype(&streamPauseDetour)> lease(gStreamPause);
    if (FmodCallScope call; call && lease.callbacksEnabled()) {
        auto policy = std::atomic_load(&gPolicy);
        if (policy && policy->skipStreamPauseWait && policy->skipStreamPauseWait()) return;
    }
    if (lease.fn) lease.fn(soundSystem, key);
}
#endif

struct HookChange {
    ~HookChange() { gChangingHooks.clear(); }
};

bool detachAndDrain();

bool needsDrain() noexcept {
    std::lock_guard lock(gHookMutex);
    if (gDrainPending || gUnhooking || gActiveTrampolineCalls || gActiveDetourCalls.load()) return true;
    for (auto const* hook : gHooks) {
        if (hook->hooked) return true;
    }
    return false;
}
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

bool hasRetainedState() noexcept {
    bool hasLive = false;
    {
        std::lock_guard lock(gSystemMutex);
        hasLive = gSystems.active.system != nullptr || !gSystems.live.empty();
    }
    return gChangingHooks.test() || needsDrain() || hasLive || exportcap::hasRetainedState();
}

bool install() {
#if defined(PLAYBACK_ANDROID_PRELOADER)
    if (tlsDetourDepth || gChangingHooks.test_and_set()) return false;
    HookChange change;
    if (gCallbacksEnabled.load()) return true;
    if (needsDrain() && !detachAndDrain()) return false;
    auto const targets = platform::android::AndroidGameRuntime::instance().soundSystemFmodTargets();
    gLibrary           = dlopen("libfmod.so", RTLD_NOLOAD | RTLD_NOW);
    if (!gLibrary) gLibrary = dlopen("libfmod.so", RTLD_LAZY);
    resolveApi();
    if (!gUpdate.attach(resolve("_ZN4FMOD6System6updateEv", "FMOD_System_Update"), &updateDetour)
        || !gInit.attach(resolve("_ZN4FMOD6System4initEijPv", "FMOD_System_Init"), &initDetour)
        || !gRelease.attach(resolve("_ZN4FMOD6System7releaseEv", "FMOD_System_Release"), &releaseDetour)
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
        // A registered detour without an original cannot safely pass through even when optional.
        bool registered;
        {
            std::lock_guard lock(gHookMutex);
            registered = gPlaySound.hooked;
        }
        if (registered) {
            (void)detachAndDrain();
            return false;
        }
    }
    {
        std::lock_guard lock(gSystemMutex);
        gFmodSystemOff = targets.fmodSystemOff;
        gAcceptCalls   = true;
        gCallbacksEnabled.store(true);
    }
    return true;
#else
    return false;
#endif
}

namespace {
bool detachAndDrain() {
    {
        std::lock_guard lock(gHookMutex);
        gDrainPending = true;
    }
    // DSP detach retries need the live generation, FMOD API and original entry points.
    if (!preview::reset() || exportcap::hasRetainedState()) return false;
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    {
        std::lock_guard lock(gSystemMutex);
        gCallbacksEnabled.store(false);
        gAcceptCalls = false;
        ++gInstallEpoch;
        // Stop publishing live handles as soon as the hooks stop tracking FMOD generations.
        gSystems.clearOnUninstall();
        gSoundSystem = nullptr;
    }
    std::atomic_store(&gPolicy, std::shared_ptr<Policy const>{});
    setGateUpdateFloat(false);
    {
        std::unique_lock lock(gSystemMutex);
        if (!gDrained.wait_until(lock, deadline, [] { return gActiveCalls.load() == 0; })) return false;
    }
    {
        std::unique_lock lock(gHookMutex);
        gUnhooking = true;
        // PreLoader can free executable memory during unhook itself, so drain before removing any slot.
        bool detached = gHookCv.wait_until(lock, deadline, [] { return gActiveTrampolineCalls == 0; });
        if (detached) {
            for (auto* hook : gHooks) {
                if (!hook->detach()) detached = false;
            }
        }
        gUnhooking = false;
        gHookCv.notify_all();
        if (!detached) return false;

        // Entrants blocked above now use the restored native targets, still pinned by gLibrary.
        if (!gHookCv.wait_until(lock, deadline, [] { return gActiveDetourCalls.load() == 0; })) return false;
        for (auto* hook : gHooks) *hook = {};
    }
    {
        std::lock_guard lock(gSystemMutex);
        gFmodSystemOff = -1;
    }
    gApi = {};
#if defined(PLAYBACK_ANDROID_PRELOADER)
    gCppPlaySound = nullptr;
    gCppSetPaused = nullptr;
    gRawSetOutput = nullptr;
    gRawSetDriver = nullptr;
#endif
    if (gLibrary) dlclose(std::exchange(gLibrary, nullptr));
    std::lock_guard lock(gHookMutex);
    gDrainPending = false;
    return true;
}
} // namespace

bool tryUninstall() {
    if (tlsDetourDepth || gChangingHooks.test_and_set()) return false;
    HookChange change;
    return detachAndDrain();
}

void uninstall() { (void)tryUninstall(); }

void setPolicy(Policy policy) { std::atomic_store(&gPolicy, std::make_shared<Policy const>(std::move(policy))); }
OrigUpdateFn       origUpdateFn() { return leasedOriginal<gUpdate, OrigUpdateFn>(); }
FmodSystemSnapshot currentSystemSnapshot() noexcept {
    std::lock_guard lock(gSystemMutex);
    return gSystems.active;
}
bool isSystemLive(void* system, uint64_t generation) noexcept {
    std::lock_guard lock(gSystemMutex);
    return gCallbacksEnabled.load() && gSystems.isLive(system, generation);
}
bool hasConfirmedSystemRelease(void* system, uint64_t generation) noexcept {
    std::lock_guard lock(gSystemMutex);
    return gSystems.hasConfirmedRelease(system, generation);
}
void*             currentSystem() { return currentSystemSnapshot().system; }
OrigUpdateFloatFn origUpdateFloatFn() { return leasedOriginal<gUpdateFloat, OrigUpdateFloatFn>(); }
void*             currentSoundSystem() {
    std::lock_guard lock(gSystemMutex);
    return gSoundSystem;
}
void setGateUpdateFloat(bool gate) { gGateUpdateFloat.store(gate); }
UpdateFloatDriveScope::UpdateFloatDriveScope() { ++gDriveDepth; }
UpdateFloatDriveScope::~UpdateFloatDriveScope() { --gDriveDepth; }
OrigEnableFn          origEnableFn() { return leasedOriginal<gEnable, OrigEnableFn>(); }
OrigSetOutputDeviceFn origSetOutputDeviceFn() { return leasedOriginal<gSetOutputDevice, OrigSetOutputDeviceFn>(); }
fmod::CApi const&     fmodApi() { return gApi; }

} // namespace playback::audio::hooks

#endif
