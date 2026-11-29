#include "AudioHooks.h"

#include "FmodMinimal.h"
#include "PreviewAudio.h"

#include "playback/generated/SdkExports.h"
#include "playback/ports/PlatformHost.h"
#if !PLAYBACK_SDK_HAS_MC_SOUND_SYSTEM_FMOD_EXPORTS
#include "playback/profiles/TargetProfile.h"
#endif

#include "ll/api/memory/Hook.h"

#if PLAYBACK_SDK_HAS_MC_SOUND_SYSTEM_FMOD_EXPORTS
#include "mc/deps/audio/fmod/SoundSystemFMOD.h"
#endif

#include <Windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <utility>

namespace playback::audio::hooks {

namespace {

// FMOD C handle and C++ object share the same pointer.
using InitFn        = int (*)(void* system, int maxChannels, unsigned flags, void* extra);
using PlaySoundFn   = int (*)(void* system, void* sound, void* group, bool paused, void** channel);
#if PLAYBACK_SDK_HAS_MC_SOUND_SYSTEM_FMOD_EXPORTS
using StreamPauseFn = void (*)(void* soundSystem, uint64_t key);
#else
using StreamPauseFn = uint64_t (*)(void* soundSystem, uint64_t key);
#endif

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
Hook gStreamPauseHook;
Hook gPlaySoundHook;

fmod::CApi         gApi;
Policy             gPolicy;
std::atomic<void*> gSystem{nullptr};
std::atomic<void*> gSoundSystem{nullptr};
std::atomic<bool>  gGateUpdateFloat{false};
thread_local bool  gDrivingUpdateFloat = false;

template <class Fn>
void resolve(HMODULE module, char const* name, Fn& out) {
    out = reinterpret_cast<Fn>(GetProcAddress(module, name));
}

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

#if PLAYBACK_SDK_HAS_MC_SOUND_SYSTEM_FMOD_EXPORTS
void streamPauseDetour(void* soundSystem, uint64_t key) {
    if (gPolicy.skipStreamPauseWait && gPolicy.skipStreamPauseWait()) return;
    reinterpret_cast<StreamPauseFn>(gStreamPauseHook.original)(soundSystem, key);
}
#else
uint64_t streamPauseDetour(void* soundSystem, uint64_t key) {
    if (gPolicy.skipStreamPauseWait && gPolicy.skipStreamPauseWait()) return 0;
    return reinterpret_cast<StreamPauseFn>(gStreamPauseHook.original)(soundSystem, key);
}
#endif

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

template <class Detour>
void removeHook(Hook& hook, Detour detour) {
    if (hook.installed && ll::memory::unhook(hook.target, ll::memory::toFuncPtr(detour))) hook.installed = false;
}

#if !PLAYBACK_SDK_HAS_MC_SOUND_SYSTEM_FMOD_EXPORTS
uintptr_t gameImageSize(uintptr_t base) {
    if (!base) return 0;
    auto const dos = reinterpret_cast<IMAGE_DOS_HEADER const*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    auto const nt = reinterpret_cast<IMAGE_NT_HEADERS64 const*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;
    return nt->OptionalHeader.SizeOfImage;
}

// The RVAs belong to one game build; the vtable slot must point at the function, otherwise this is another build.
void* resolveSoundSystemSlot(uintptr_t vtableRva, size_t slotIndex, uintptr_t fnRva, char const* name) {
    if (vtableRva == 0 || fnRva == 0) return nullptr;
    auto const      base    = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    auto const      size    = gameImageSize(base);
    uintptr_t const slotRva = vtableRva + slotIndex * sizeof(void*);
    if (slotRva + sizeof(void*) > size || fnRva >= size) {
        ports::logWarn("Export audio hooks: {} RVA is outside this game image", name);
        return nullptr;
    }
    uintptr_t const slot = *reinterpret_cast<uintptr_t const*>(base + slotRva);
    if (slot != base + fnRva) {
        ports::logWarn(
            "Export audio hooks: {} vtable slot mismatch (slot rva=0x{:X}); unsupported game build",
            name,
            slot - base
        );
        return nullptr;
    }
    return reinterpret_cast<void*>(slot);
}

// Resolves the Ore UI stream pause target according to the active target profile's lookup strategy.
void* resolveStreamPause(profiles::AudioHooksProfile const& cfg) {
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
        auto const base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        auto const size = gameImageSize(base);
        if (cfg.streamPauseSiteRva + 9 > size || cfg.streamPauseRva >= size) return nullptr;
        auto const*                      thunk = reinterpret_cast<uint8_t const*>(base + cfg.streamPauseSiteRva);
        constexpr std::array<uint8_t, 5> Expected{0x48, 0x83, 0xC1, 0x18, 0xE9};
        if (std::memcmp(thunk, Expected.data(), Expected.size()) != 0) {
            ports::logWarn("Export audio hooks: stream pause thunk bytes differ; unsupported game build");
            return nullptr;
        }
        int32_t rel = 0;
        std::memcpy(&rel, thunk + 5, sizeof(rel));
        uintptr_t const target = base + cfg.streamPauseSiteRva + 9 + intptr_t(rel);
        if (target != base + cfg.streamPauseRva) {
            ports::logWarn("Export audio hooks: stream pause thunk target mismatch (rva=0x{:X})", target - base);
            return nullptr;
        }
        return reinterpret_cast<void*>(target);
    }
    case profiles::StreamPauseLookup::DirectCallSite: {
        auto const base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        auto const size = gameImageSize(base);
        if (cfg.streamPauseSiteRva + 12 > size || cfg.streamPauseRva >= size) return nullptr;
        auto const*                      site = reinterpret_cast<uint8_t const*>(base + cfg.streamPauseSiteRva);
        constexpr std::array<uint8_t, 8> Expected{0x48, 0x83, 0xC1, 0x18, 0x48, 0x8B, 0x13, 0xE8};
        if (std::memcmp(site, Expected.data(), Expected.size()) != 0) {
            ports::logWarn("Export audio hooks: stream pause call site bytes differ; unsupported game build");
            return nullptr;
        }
        int32_t rel = 0;
        std::memcpy(&rel, site + 8, sizeof(rel));
        uintptr_t const target = base + cfg.streamPauseSiteRva + 12 + intptr_t(rel);
        if (target != base + cfg.streamPauseRva) {
            ports::logWarn("Export audio hooks: stream pause call target mismatch (rva=0x{:X})", target - base);
            return nullptr;
        }
        return reinterpret_cast<void*>(target);
    }
    }
    return nullptr;
}
#endif

} // namespace

bool install() {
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
#if PLAYBACK_SDK_HAS_MC_SOUND_SYSTEM_FMOD_EXPORTS
    gUpdateFloatHook.target     = ll::memory::resolveIdentifier(&SoundSystemFMOD::$update);
    gEnableHook.target          = ll::memory::resolveIdentifier(&SoundSystemFMOD::$enable);
    gSetOutputDeviceHook.target = ll::memory::resolveIdentifier(&SoundSystemFMOD::$setOutputDevice);
    gStreamPauseHook.target     = ll::memory::resolveIdentifier(&SoundSystemFMOD::$pauseRawUISoundStream);
#else
    auto const& audioCfg = profiles::activeTargetProfile().audioHooks;
    gUpdateFloatHook.target = resolveSoundSystemSlot(
        audioCfg.soundSystemFmodVtableRva,
        audioCfg.updateFloatSlot,
        audioCfg.updateFloatRva,
        "update(float)"
    );
    gEnableHook.target = resolveSoundSystemSlot(
        audioCfg.soundSystemFmodVtableRva,
        audioCfg.enableSlot,
        audioCfg.enableRva,
        "enable"
    );
    gSetOutputDeviceHook.target = resolveSoundSystemSlot(
        audioCfg.soundSystemFmodVtableRva,
        audioCfg.setOutputDeviceSlot,
        audioCfg.setOutputDeviceRva,
        "setOutputDevice"
    );
    gStreamPauseHook.target = resolveStreamPause(audioCfg);
#endif
    gPlaySoundHook.target   = reinterpret_cast<void*>(GetProcAddress(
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
        installHook(gStreamPauseHook, &streamPauseDetour, "stream pause"),
    };
    bool const complete = std::ranges::all_of(installed, std::identity{});
    if (!complete) {
        ports::logWarn("Export audio hooks: incomplete; audio export disabled");
        uninstall();
    }
    return complete;
}

void uninstall() {
    preview::reset();
    gPolicy = {};
    gGateUpdateFloat.store(false, std::memory_order_relaxed);
    removeHook(gPlaySoundHook, &playSoundDetour);
    removeHook(gStreamPauseHook, &streamPauseDetour);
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
