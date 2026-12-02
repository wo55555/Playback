#include "AudioHooks.h"

#include "FmodMinimal.h"
#include "PreviewAudio.h"

#include "playback/game/variants/audio/AudioHooksVariant.h"
#include "playback/ports/PlatformHost.h"

#include "ll/api/memory/Hook.h"

#if defined(_WIN32)
#include <Windows.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <utility>

namespace playback::audio::hooks {

namespace {

// FMOD C handle and C++ object share the same pointer.
using InitFn      = int (*)(void* system, int maxChannels, unsigned flags, void* extra);
using PlaySoundFn = int (*)(void* system, void* sound, void* group, bool paused, void** channel);

struct Hook {
    void*               target{};
    ll::memory::FuncPtr original{};
    bool                installed{};
};

Hook gUpdateHook;
Hook gInitHook;
Hook gUpdateFloatHook;
Hook gEnableHook;
Hook gSetOutputDeviceHook;
Hook gPlaySoundHook;

fmod::CApi         gApi;
Policy             gPolicy;
std::atomic<void*> gSystem{nullptr};
std::atomic<void*> gSoundSystem{nullptr};
std::atomic<bool>  gGateUpdateFloat{false};
thread_local bool  gDrivingUpdateFloat = false;

#if defined(_WIN32)
template <class Fn>
void resolve(HMODULE module, char const* name, Fn& out) {
    out = reinterpret_cast<Fn>(GetProcAddress(module, name));
}
#endif

int updateDetour(void* system) {
    if (gPolicy.shouldGateUpdate && gPolicy.shouldGateUpdate()) return 0; // FMOD_OK; the export ledger drives mixing.
    gSystem.store(system);
    return reinterpret_cast<OrigUpdateFn>(gUpdateHook.original)(system);
}

int initDetour(void* system, int maxChannels, unsigned flags, void* extra) {
    int const result = reinterpret_cast<InitFn>(gInitHook.original)(system, maxChannels, flags, extra);
    if (result == 0 && gPolicy.onSystemReady) gPolicy.onSystemReady(system);
    return result;
}

int playSoundDetour(void* system, void* sound, void* group, bool paused, void** channel) {
    int const result = reinterpret_cast<PlaySoundFn>(gPlaySoundHook.original)(system, sound, group, paused, channel);
    if (result == 0 && channel && *channel && group && preview::shouldDropNewSounds() && gApi.channelStop
        && gApi.groupGetName) {
        // Stop only world sounds; music and accessibility speech have separate groups.
        char name[128]{};
        if (gApi.groupGetName(group, name, sizeof(name)) == 0 && std::strncmp(name, "Sound", 5) == 0)
            gApi.channelStop(*channel);
    }
    return result;
}

// Capture the live instance, then either swallow the game's own drive (while the export owns the mixer) or run the
// game-layer tick (unpause + listeners + cleanup + one System::update).
void updateFloatDetour(void* soundSystem, float dt) {
    gSoundSystem.store(soundSystem, std::memory_order_relaxed);
    if (gGateUpdateFloat.load(std::memory_order_relaxed) && !gDrivingUpdateFloat) return;
    reinterpret_cast<OrigUpdateFloatFn>(gUpdateFloatHook.original)(soundSystem, dt);
}

void enableDetour(void* soundSystem, bool enable) {
    if (gPolicy.deferEnable && gPolicy.deferEnable(enable)) return;
    reinterpret_cast<OrigEnableFn>(gEnableHook.original)(soundSystem, enable);
}

void setOutputDeviceDetour(void* soundSystem, void const* deviceId) {
    if (gPolicy.deferSetOutputDevice && gPolicy.deferSetOutputDevice(deviceId)) return;
    reinterpret_cast<OrigSetOutputDeviceFn>(gSetOutputDeviceHook.original)(soundSystem, deviceId);
}

bool shouldSkipStreamPauseWait() { return gPolicy.skipStreamPauseWait && gPolicy.skipStreamPauseWait(); }

#if defined(_WIN32)
template <class Detour>
bool installHook(Hook& hook, Detour detour, char const* name) {
    if (hook.installed) return true;
    if (!hook.target) {
        ports::logWarn("Export audio hooks: {} not found", name);
        return false;
    }
    if (ll::memory::hook(hook.target, ll::memory::toFuncPtr(detour), &hook.original, ll::memory::HookPriority::Normal)
        != 0) {
        ports::logWarn("Export audio hooks: unable to hook {}", name);
        return false;
    }
    hook.installed = true;
    return true;
}
#endif

template <class Detour>
void removeHook(Hook& hook, Detour detour) {
    if (hook.installed && ll::memory::unhook(hook.target, ll::memory::toFuncPtr(detour))) hook.installed = false;
}

} // namespace

bool install() {
#if !defined(_WIN32)
    ports::logWarn("Export audio hooks: FMOD hooks unavailable on this platform");
    return false;
#else
    HMODULE const fmod = GetModuleHandleW(L"fmod.dll");
    if (!fmod) {
        ports::logWarn("Export audio hooks: fmod.dll is not loaded; audio export disabled");
        return false;
    }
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

    gUpdateHook.target = reinterpret_cast<void*>(GetProcAddress(fmod, "?update@System@FMOD@@QEAA?AW4FMOD_RESULT@@XZ"));
    gInitHook.target =
        reinterpret_cast<void*>(GetProcAddress(fmod, "?init@System@FMOD@@QEAA?AW4FMOD_RESULT@@HIPEAX@Z"));
    auto const targets          = game::variants::resolveSoundSystemFmodTargets();
    gUpdateFloatHook.target     = targets.updateFloat;
    gEnableHook.target          = targets.enable;
    gSetOutputDeviceHook.target = targets.setOutputDevice;
    game::variants::setSkipStreamPauseWaitCallback(&shouldSkipStreamPauseWait);

    gPlaySoundHook.target = reinterpret_cast<void*>(GetProcAddress(
        fmod,
        "?playSound@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAVSound@2@PEAVChannelGroup@2@_NPEAPEAVChannel@2@@Z"
    ));
    if (!installHook(gPlaySoundHook, &playSoundDetour, "System::playSound") || !gApi.channelStop || !gApi.groupGetName)
        ports::logWarn("Preview audio: silent while paused is unavailable");

    std::array const installed{
        installHook(gUpdateHook, &updateDetour, "System::update"),
        installHook(gInitHook, &initDetour, "System::init"),
        installHook(gUpdateFloatHook, &updateFloatDetour, "update(float)"),
        installHook(gEnableHook, &enableDetour, "enable"),
        installHook(gSetOutputDeviceHook, &setOutputDeviceDetour, "setOutputDevice"),
        game::variants::installStreamPauseHook(targets.streamPause),
    };
    bool const complete = std::ranges::all_of(installed, std::identity{});
    if (!complete) {
        ports::logWarn("Export audio hooks: incomplete; audio export disabled");
        uninstall();
    }
    return complete;
#endif
}

void uninstall() {
    preview::reset();
    gPolicy = {};
    gGateUpdateFloat.store(false, std::memory_order_relaxed);
    removeHook(gPlaySoundHook, &playSoundDetour);
    game::variants::uninstallStreamPauseHook();
    game::variants::setSkipStreamPauseWaitCallback(nullptr);
    removeHook(gSetOutputDeviceHook, &setOutputDeviceDetour);
    removeHook(gEnableHook, &enableDetour);
    removeHook(gUpdateFloatHook, &updateFloatDetour);
    removeHook(gInitHook, &initDetour);
    removeHook(gUpdateHook, &updateDetour);
}

void setPolicy(Policy policy) { gPolicy = std::move(policy); }

OrigUpdateFn origUpdateFn() { return reinterpret_cast<OrigUpdateFn>(gUpdateHook.original); }

void* currentSystem() { return gSystem.load(); }

OrigUpdateFloatFn origUpdateFloatFn() { return reinterpret_cast<OrigUpdateFloatFn>(gUpdateFloatHook.original); }

void* currentSoundSystem() { return gSoundSystem.load(); }

void setGateUpdateFloat(bool gate) { gGateUpdateFloat.store(gate, std::memory_order_relaxed); }

UpdateFloatDriveScope::UpdateFloatDriveScope() { gDrivingUpdateFloat = true; }

UpdateFloatDriveScope::~UpdateFloatDriveScope() { gDrivingUpdateFloat = false; }

OrigEnableFn origEnableFn() {
    return gEnableHook.installed ? reinterpret_cast<OrigEnableFn>(gEnableHook.original) : nullptr;
}

OrigSetOutputDeviceFn origSetOutputDeviceFn() {
    return gSetOutputDeviceHook.installed ? reinterpret_cast<OrigSetOutputDeviceFn>(gSetOutputDeviceHook.original)
                                          : nullptr;
}

fmod::CApi const& fmodApi() { return gApi; }

} // namespace playback::audio::hooks
