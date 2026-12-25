#define PLAYBACK_AUDIO_HOOKS_IMPLEMENTATION
#include "playback/audio/AudioHooks.h"
#undef PLAYBACK_AUDIO_HOOKS_IMPLEMENTATION

#include "playback/audio/ExportAudioCapture.h"
#include "playback/audio/FmodMinimal.h"
#include "playback/audio/PreviewAudio.h"

#include "playback/platform/windows/game/sym/GameSymbols.h"
#include "playback/platform/windows/hooks/WindowsHookTeardown.h"
#include "playback/profiles/ActiveProfile.h"
#include "playback/utils/Log.h"

#include "ll/api/memory/Hook.h"

#if __has_include("mc/deps/audio/fmod/SoundSystemFMOD.h")
#include "mc/deps/audio/fmod/SoundSystemFMOD.h"
#else
class SoundSystemFMOD;
#endif

#if defined(_WIN32)
#include <Windows.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <utility>

namespace playback::audio::hooks {

namespace {

// FMOD C handle and C++ object share the same pointer.
using InitFn                = int (*)(void* system, int maxChannels, unsigned flags, void* extra);
using ReleaseFn             = int (*)(void* system);
using PlaySoundFn           = int (*)(void* system, void* sound, void* group, bool paused, void** channel);
using StreamPauseDirectFn   = void (*)(void* soundSystem, uint64_t key);
using StreamPauseFallbackFn = uint64_t (*)(void* soundSystem, uint64_t key);

struct Hook {
    void*               target{};
    ll::memory::FuncPtr original{};
    bool                installed{};
};

struct SoundSystemFmodTargets {
    void* updateFloat{};
    void* enable{};
    void* setOutputDevice{};
    void* streamPause{};
};

Hook gUpdateHook;
Hook gInitHook;
Hook gReleaseHook;
Hook gUpdateFloatHook;
Hook gEnableHook;
Hook gSetOutputDeviceHook;
Hook gStreamPauseHook;
Hook gPlaySoundHook;

std::atomic<std::shared_ptr<Policy const>> gPolicy;

fmod::CApi gApi;
auto&      gSystems     = detail::systems();
auto&      gSystemMutex = gSystems.mutex;
uint64_t   gInstallEpoch{0};

thread_local uint32_t   tlsDetourDepth{};
std::mutex              gHookDrainMutex;
std::condition_variable gHookDrainCv;
std::atomic<uint32_t>   gActiveDetours{};
uint32_t                gActiveTrampolines{}; // guarded by gHookDrainMutex, as are gUnhooking and hook slots
bool                    gUnhooking{};

struct DetourCallScope {
    DetourCallScope() {
        ++gActiveDetours; // Include entrants waiting for the unhook decision.
        ++tlsDetourDepth;
    }
    DetourCallScope(DetourCallScope const&)            = delete;
    DetourCallScope& operator=(DetourCallScope const&) = delete;
    ~DetourCallScope() {
        --tlsDetourDepth;
        std::lock_guard lock(gHookDrainMutex);
        if (--gActiveDetours == 0) gHookDrainCv.notify_all();
    }
};

template <class Fn, class... Args>
decltype(auto) invokeOriginal(Hook const& hook, Args... args) {
    std::unique_lock lock(gHookDrainMutex);
    // A nested FMOD call may be needed to finish the outer trampoline we're draining.
    if (tlsDetourDepth <= 1) gHookDrainCv.wait(lock, [] { return !gUnhooking; });
    if (!hook.installed) {
        auto const target = reinterpret_cast<Fn>(hook.target);
        lock.unlock();
        return target(args...);
    }
    auto const original = reinterpret_cast<Fn>(hook.original);
    ++gActiveTrampolines;
    lock.unlock();
    struct TrampolineExit {
        ~TrampolineExit() {
            std::lock_guard guard(gHookDrainMutex);
            if (--gActiveTrampolines == 0) gHookDrainCv.notify_all();
        }
    } exit;
    return original(args...);
}

// Export caches these pointers. Pin the current trampoline only for the duration of each call.
template <Hook& Slot, class Result, class... Args>
Result callOriginal(Args... args) {
    DetourCallScope call;
    return invokeOriginal<Result (*)(Args...)>(Slot, args...);
}

template <Hook& Slot, class Fn>
Fn leasedOriginal() {
    std::lock_guard lock(gHookDrainMutex);
    if (!Slot.installed || !Slot.original) return nullptr;
    return &callOriginal<Slot>;
}

#if defined(_WIN32)
template <class Fn>
void resolve(HMODULE module, char const* name, Fn& out) {
    out = reinterpret_cast<Fn>(GetProcAddress(module, name));
}
#endif

int updateDetour(void* system) {
    DetourCallScope call;
    uint64_t        generation{};
    if (system) {
        std::lock_guard lock(gSystemMutex);
        generation = gSystems.observe(system, detail::tlsUpdatingSoundSystem);
    }
    auto const policy = gPolicy.load(std::memory_order_acquire);
    // FMOD_OK; the export ledger drives mixing.
    if (generation && policy && policy->shouldGateUpdate && policy->shouldGateUpdate(system, generation))
        return fmod::FMOD_OK;
    return invokeOriginal<OrigUpdateFn>(gUpdateHook, system);
}

int initDetour(void* system, int maxChannels, unsigned flags, void* extra) {
    DetourCallScope call;
    uint64_t        epoch;
    {
        std::lock_guard lock(gSystemMutex);
        epoch = gInstallEpoch;
    }
    int const result = invokeOriginal<InitFn>(gInitHook, system, maxChannels, flags, extra);
    if (result != 0 || !system) return result;
    {
        std::lock_guard lock(gSystemMutex);
        // A successful re-init invalidates DSP handles even when FMOD reuses the address.
        if (epoch != gInstallEpoch || !gSystems.onInitialized(system)) return result;
    }
    auto const policy = gPolicy.load(std::memory_order_acquire);
    if (policy && policy->onSystemReady) policy->onSystemReady(system);
    return result;
}

int releaseDetour(void* system) {
    DetourCallScope call;
    return gSystems.release(
        system,
        [](void* handle) { return invokeOriginal<ReleaseFn>(gReleaseHook, handle); },
        [] { return gPolicy.load(std::memory_order_acquire); }
    );
}

int playSoundDetour(void* system, void* sound, void* group, bool paused, void** channel) {
    DetourCallScope call;
    int const       result = invokeOriginal<PlaySoundFn>(gPlaySoundHook, system, sound, group, paused, channel);
    if (result == 0 && channel && *channel && group && preview::shouldDropNewSounds() && gApi.channelStop
        && gApi.groupGetName) {
        // Stop only world sounds; music and accessibility speech have separate groups.
        char name[128]{};
        if (gApi.groupGetName(group, name, sizeof(name)) == 0 && std::strncmp(name, "Sound", 5) == 0)
            gApi.channelStop(*channel);
    }
    return result;
}

void updateFloatDetour(void* soundSystem, float dt) {
    DetourCallScope call;
    {
        std::lock_guard lock(gSystemMutex);
        if (gSystems.shouldGateFloat(soundSystem)) return;
    }
    detail::UpdatingSoundSystem scope(soundSystem);
    invokeOriginal<OrigUpdateFloatFn>(gUpdateFloatHook, soundSystem, dt);
}

void enableDetour(void* soundSystem, bool enable) {
    DetourCallScope call;
    auto const      policy = gPolicy.load(std::memory_order_acquire);
    if (policy && policy->deferEnable && policy->deferEnable(soundSystem, enable)) return;
    invokeOriginal<OrigEnableFn>(gEnableHook, soundSystem, enable);
}

void setOutputDeviceDetour(void* soundSystem, void const* deviceId) {
    DetourCallScope call;
    auto const      policy = gPolicy.load(std::memory_order_acquire);
    if (policy && policy->deferSetOutputDevice && policy->deferSetOutputDevice(soundSystem, deviceId)) return;
    invokeOriginal<OrigSetOutputDeviceFn>(gSetOutputDeviceHook, soundSystem, deviceId);
}

bool shouldSkipStreamPauseWait() {
    auto const policy = gPolicy.load(std::memory_order_acquire);
    return policy && policy->skipStreamPauseWait && policy->skipStreamPauseWait();
}

[[maybe_unused]] void streamPauseDirectDetour(void* soundSystem, uint64_t key) {
    DetourCallScope call;
    if (shouldSkipStreamPauseWait()) return;
    invokeOriginal<StreamPauseDirectFn>(gStreamPauseHook, soundSystem, key);
}

[[maybe_unused]] uint64_t streamPauseFallbackDetour(void* soundSystem, uint64_t key) {
    DetourCallScope call;
    if (shouldSkipStreamPauseWait()) return 0;
    return invokeOriginal<StreamPauseFallbackFn>(gStreamPauseHook, soundSystem, key);
}

#if defined(_WIN32)
template <typename T>
concept HasDirectSoundSystemFmodExports = requires {
    &T::$update;
    &T::$enable;
    &T::$setOutputDevice;
    &T::$pauseRawUISoundStream;
};

// The RVAs belong to one game build; the vtable slot must point at the function, otherwise this is another build.
[[maybe_unused]] void*
resolveSoundSystemSlot(uintptr_t vtableRva, size_t slotIndex, uintptr_t fnRva, char const* name) {
    if (vtableRva == 0 || fnRva == 0) return nullptr;
    auto const      image   = game::sym::verifiedGameImage();
    uintptr_t const slotRva = vtableRva + slotIndex * sizeof(void*);
    if (!image.base || slotRva + sizeof(void*) > image.size || fnRva >= image.size) {
        playback::log::warn(
            playback::game::activeContext(),
            "Export audio hooks: {} RVA is outside this game image",
            name
        );
        return nullptr;
    }
    uintptr_t const slot = *reinterpret_cast<uintptr_t const*>(image.base + slotRva);
    if (slot != image.base + fnRva) {
        playback::log::warn(
            playback::game::activeContext(),
            "Export audio hooks: {} vtable slot mismatch (slot rva=0x{:X}); unsupported game build",
            name,
            slot - image.base
        );
        return nullptr;
    }
    return reinterpret_cast<void*>(slot);
}

// Resolves the Ore UI stream pause target according to the active target profile's lookup strategy.
[[maybe_unused]] void* resolveStreamPause(profiles::AudioHooksProfile const& cfg) {
    switch (cfg.streamPauseLookup) {
    case profiles::StreamPauseLookup::None:
        return nullptr;
    case profiles::StreamPauseLookup::VtableSlot:
        return resolveSoundSystemSlot(
            cfg.soundSystemFmodVtableRva,
            cfg.streamPauseSlot,
            cfg.streamPauseRva,
            "stream pause"
        );
    case profiles::StreamPauseLookup::JumpThunk: {
        auto const image = game::sym::verifiedGameImage();
        if (!image.base || cfg.streamPauseSiteRva + 9 > image.size || cfg.streamPauseRva >= image.size) {
            return nullptr;
        }
        auto const*                      thunk = reinterpret_cast<uint8_t const*>(image.base + cfg.streamPauseSiteRva);
        constexpr std::array<uint8_t, 5> Expected{0x48, 0x83, 0xC1, 0x18, 0xE9};
        if (std::memcmp(thunk, Expected.data(), Expected.size()) != 0) {
            playback::log::warn(
                playback::game::activeContext(),
                "Export audio hooks: stream pause thunk bytes differ; unsupported game build"
            );
            return nullptr;
        }
        int32_t rel = 0;
        std::memcpy(&rel, thunk + 5, sizeof(rel));
        uintptr_t const target = image.base + cfg.streamPauseSiteRva + 9 + intptr_t(rel);
        if (target != image.base + cfg.streamPauseRva) {
            playback::log::warn(
                playback::game::activeContext(),
                "Export audio hooks: stream pause thunk target mismatch (rva=0x{:X})",
                target - image.base
            );
            return nullptr;
        }
        return reinterpret_cast<void*>(target);
    }
    case profiles::StreamPauseLookup::DirectCallSite: {
        auto const image = game::sym::verifiedGameImage();
        if (!image.base || cfg.streamPauseSiteRva + 12 > image.size || cfg.streamPauseRva >= image.size) {
            return nullptr;
        }
        auto const*                      site = reinterpret_cast<uint8_t const*>(image.base + cfg.streamPauseSiteRva);
        constexpr std::array<uint8_t, 8> Expected{0x48, 0x83, 0xC1, 0x18, 0x48, 0x8B, 0x13, 0xE8};
        if (std::memcmp(site, Expected.data(), Expected.size()) != 0) {
            playback::log::warn(
                playback::game::activeContext(),
                "Export audio hooks: stream pause call site bytes differ; unsupported game build"
            );
            return nullptr;
        }
        int32_t rel = 0;
        std::memcpy(&rel, site + 8, sizeof(rel));
        uintptr_t const target = image.base + cfg.streamPauseSiteRva + 12 + intptr_t(rel);
        if (target != image.base + cfg.streamPauseRva) {
            playback::log::warn(
                playback::game::activeContext(),
                "Export audio hooks: stream pause call target mismatch (rva=0x{:X})",
                target - image.base
            );
            return nullptr;
        }
        return reinterpret_cast<void*>(target);
    }
    }
    return nullptr;
}

template <typename T = ::SoundSystemFMOD>
SoundSystemFmodTargets resolveSoundSystemFmodTargets() {
    if constexpr (profiles::kActiveProfile.audioHooks.soundSystemFmodVtableRva == 0) {
        if constexpr (HasDirectSoundSystemFmodExports<T>) {
            return SoundSystemFmodTargets{
                ll::memory::resolveIdentifier(&T::$update),
                ll::memory::resolveIdentifier(&T::$enable),
                ll::memory::resolveIdentifier(&T::$setOutputDevice),
                ll::memory::resolveIdentifier(&T::$pauseRawUISoundStream),
            };
        } else {
            return {};
        }
    } else {
        auto const& audioCfg = profiles::kActiveProfile.audioHooks;
        return SoundSystemFmodTargets{
            resolveSoundSystemSlot(
                audioCfg.soundSystemFmodVtableRva,
                audioCfg.updateFloatSlot,
                audioCfg.updateFloatRva,
                "update(float)"
            ),
            resolveSoundSystemSlot(
                audioCfg.soundSystemFmodVtableRva,
                audioCfg.enableSlot,
                audioCfg.enableRva,
                "enable"
            ),
            resolveSoundSystemSlot(
                audioCfg.soundSystemFmodVtableRva,
                audioCfg.setOutputDeviceSlot,
                audioCfg.setOutputDeviceRva,
                "setOutputDevice"
            ),
            resolveStreamPause(audioCfg),
        };
    }
}

template <class Detour>
bool installHook(Hook& hook, Detour detour, char const* name) {
    if (hook.installed) return true;
    if (!hook.target) {
        playback::log::warn(playback::game::activeContext(), "Export audio hooks: {} not found", name);
        return false;
    }
    if (ll::memory::hook(hook.target, ll::memory::toFuncPtr(detour), &hook.original, ll::memory::HookPriority::Normal)
        != 0) {
        playback::log::warn(playback::game::activeContext(), "Export audio hooks: unable to hook {}", name);
        return false;
    }
    hook.installed = true;
    return true;
}

bool installStreamPauseHook() {
    if constexpr (profiles::kActiveProfile.audioHooks.soundSystemFmodVtableRva == 0) {
        return installHook(gStreamPauseHook, &streamPauseDirectDetour, "stream pause");
    } else {
        return installHook(gStreamPauseHook, &streamPauseFallbackDetour, "stream pause");
    }
}
#endif

template <class Detour>
bool removeHook(Hook& hook, Detour detour) {
    if (!hook.installed) return true;
    if (!ll::memory::unhook(hook.target, ll::memory::toFuncPtr(detour))) return false;
    hook.installed = false;
    hook.original  = nullptr; // Keep the restored target for detours already in flight.
    return true;
}

bool uninstallStreamPauseHook() {
    if constexpr (profiles::kActiveProfile.audioHooks.soundSystemFmodVtableRva == 0) {
        return removeHook(gStreamPauseHook, &streamPauseDirectDetour);
    } else {
        return removeHook(gStreamPauseHook, &streamPauseFallbackDetour);
    }
}

} // namespace

bool install() {
#if !defined(_WIN32)
    playback::log::warn(playback::game::activeContext(), "Export audio hooks: FMOD hooks unavailable on this platform");
    return false;
#else
    HMODULE const fmod = GetModuleHandleW(L"fmod.dll");
    if (!fmod) {
        playback::log::warn(
            playback::game::activeContext(),
            "Export audio hooks: fmod.dll is not loaded; audio export disabled"
        );
        return false;
    }
    resolve(fmod, "FMOD_System_Update", gApi.systemUpdate);
    resolve(fmod, "FMOD_System_GetOutput", gApi.getOutput);
    resolve(fmod, "FMOD_System_SetOutput", gApi.setOutput);
    resolve(fmod, "FMOD_System_GetDriver", gApi.getDriver);
    resolve(fmod, "FMOD_System_SetDriver", gApi.setDriver);
    resolve(fmod, "FMOD_System_GetChannelsPlaying", gApi.getChannelsPlaying);
    resolve(fmod, "FMOD_System_GetMasterChannelGroup", gApi.getMasterChannelGroup);
    resolve(fmod, "FMOD_System_CreateDSP", gApi.createDSP);
    resolve(fmod, "FMOD_ChannelGroup_GetNumDSPs", gApi.groupGetNumDSPs);
    resolve(fmod, "FMOD_ChannelGroup_GetDSPIndex", gApi.groupGetDSPIndex);
    resolve(fmod, "FMOD_ChannelGroup_AddDSP", gApi.groupAddDSP);
    resolve(fmod, "FMOD_ChannelGroup_RemoveDSP", gApi.groupRemoveDSP);
    resolve(fmod, "FMOD_ChannelGroup_Stop", gApi.groupStop);
    resolve(fmod, "FMOD_DSP_Release", gApi.dspRelease);
    resolve(fmod, "FMOD_Channel_Stop", gApi.channelStop);
    resolve(fmod, "FMOD_ChannelGroup_GetName", gApi.groupGetName);

    auto const       targets = resolveSoundSystemFmodTargets();
    std::unique_lock hookLock(gHookDrainMutex);
    gUpdateHook.target = reinterpret_cast<void*>(GetProcAddress(fmod, "?update@System@FMOD@@QEAA?AW4FMOD_RESULT@@XZ"));
    gInitHook.target =
        reinterpret_cast<void*>(GetProcAddress(fmod, "?init@System@FMOD@@QEAA?AW4FMOD_RESULT@@HIPEAX@Z"));
    gReleaseHook.target =
        reinterpret_cast<void*>(GetProcAddress(fmod, "?release@System@FMOD@@QEAA?AW4FMOD_RESULT@@XZ"));
    if (!gReleaseHook.target)
        gReleaseHook.target = reinterpret_cast<void*>(GetProcAddress(fmod, "FMOD_System_Release"));
    gUpdateFloatHook.target     = targets.updateFloat;
    gEnableHook.target          = targets.enable;
    gSetOutputDeviceHook.target = targets.setOutputDevice;
    gStreamPauseHook.target     = targets.streamPause;

    gPlaySoundHook.target = reinterpret_cast<void*>(GetProcAddress(
        fmod,
        "?playSound@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAVSound@2@PEAVChannelGroup@2@_NPEAPEAVChannel@2@@Z"
    ));
    if (!installHook(gPlaySoundHook, &playSoundDetour, "System::playSound") || !gApi.channelStop || !gApi.groupGetName)
        playback::log::warn(playback::game::activeContext(), "Preview audio: silent while paused is unavailable");

    std::array const installed{
        installHook(gUpdateHook, &updateDetour, "System::update"),
        installHook(gInitHook, &initDetour, "System::init"),
        installHook(gReleaseHook, &releaseDetour, "System::release"),
        installHook(gUpdateFloatHook, &updateFloatDetour, "update(float)"),
        installHook(gEnableHook, &enableDetour, "enable"),
        installHook(gSetOutputDeviceHook, &setOutputDeviceDetour, "setOutputDevice"),
        installStreamPauseHook(),
    };
    hookLock.unlock();
    bool const complete = std::ranges::all_of(installed, std::identity{});
    if (complete) {
        std::lock_guard lock(gSystemMutex);
        gSystems.hooksActive = true;
    } else {
        playback::log::warn(playback::game::activeContext(), "Export audio hooks: incomplete; audio export disabled");
        if (!platform::windows::tryUnhookWindowsAudioHooks()) {
            playback::log::error(playback::game::activeContext(), "Export audio hooks: rollback incomplete");
        }
    }
    return complete;
#endif
}

static bool tryUninstall() {
    if (tlsDetourDepth > 0) return false;
    // Keep tracking the FMOD system and its generation until every DSP can be detached.
    if (!preview::reset() || exportcap::hasRetainedState()) {
        playback::log::error(
            playback::game::activeContext(),
            "Windows audio hooks: audio cleanup pending; retaining FMOD system for retry"
        );
        return false;
    }

    // Stop granting leases before any trampoline (especially release) can disappear.
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    {
        std::unique_lock sysLock(gSystemMutex);
        ++gInstallEpoch;
        if (!gSystems.tryClearOnUninstall(sysLock, deadline)) return false;
    }
    setPolicy({});

    std::unique_lock lock(gHookDrainMutex);
    if (gUnhooking) return false;
    gUnhooking    = true;
    bool detached = gHookDrainCv.wait_until(lock, deadline, [] { return gActiveTrampolines == 0; });
    if (detached) {
        std::array const removed{
            removeHook(gPlaySoundHook, &playSoundDetour),
            uninstallStreamPauseHook(),
            removeHook(gSetOutputDeviceHook, &setOutputDeviceDetour),
            removeHook(gEnableHook, &enableDetour),
            removeHook(gUpdateFloatHook, &updateFloatDetour),
            removeHook(gReleaseHook, &releaseDetour),
            removeHook(gInitHook, &initDetour),
            removeHook(gUpdateHook, &updateDetour),
        };
        detached = std::ranges::all_of(removed, std::identity{});
    }
    gUnhooking = false;
    gHookDrainCv.notify_all();
    if (!detached) return false;
    return gHookDrainCv.wait_until(lock, deadline, [] { return gActiveDetours.load() == 0; });
}

void uninstall() {
    if (!platform::windows::tryUnhookWindowsAudioHooks())
        playback::log::error(playback::game::activeContext(), "Unable to remove all Windows audio hooks");
}

void setPolicy(Policy policy) {
    std::shared_ptr<Policy const> snapshot;
    if (policy.shouldGateUpdate || policy.onSystemReady || policy.deferEnable || policy.deferSetOutputDevice
        || policy.skipStreamPauseWait || policy.onSystemReleaseBegin || policy.onSystemReleaseComplete) {
        snapshot = std::make_shared<Policy const>(std::move(policy));
    }
    gPolicy.store(std::move(snapshot), std::memory_order_release);
}

OrigUpdateFn          origUpdateFn() { return leasedOriginal<gUpdateHook, OrigUpdateFn>(); }
OrigUpdateFloatFn     origUpdateFloatFn() { return leasedOriginal<gUpdateFloatHook, OrigUpdateFloatFn>(); }
OrigEnableFn          origEnableFn() { return leasedOriginal<gEnableHook, OrigEnableFn>(); }
OrigSetOutputDeviceFn origSetOutputDeviceFn() { return leasedOriginal<gSetOutputDeviceHook, OrigSetOutputDeviceFn>(); }

fmod::CApi const& fmodApi() { return gApi; }

} // namespace playback::audio::hooks

bool playback::platform::windows::tryUnhookWindowsAudioHooks() { return audio::hooks::tryUninstall(); }
