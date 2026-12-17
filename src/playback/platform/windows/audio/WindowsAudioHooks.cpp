#include "playback/audio/AudioHooks.h"

#include "playback/audio/ExportAudioCapture.h"
#include "playback/audio/FmodMinimal.h"
#include "playback/audio/PreviewAudio.h"

#include "playback/game/sym/GameSymbols.h"
#include "playback/platform/windows/hooks/WindowsHookTeardown.h"
#include "playback/ports/PlatformHost.h"
#include "playback/profiles/ActiveProfile.h"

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
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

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

Hook gUpdateHook;
Hook gInitHook;
Hook gReleaseHook;
Hook gUpdateFloatHook;
Hook gEnableHook;
Hook gSetOutputDeviceHook;
Hook gStreamPauseHook;
Hook gPlaySoundHook;

std::atomic<std::shared_ptr<Policy const>> gPolicy;

fmod::CApi        gApi;
std::mutex        gSystemMutex;
SystemRegistry    gSystems;
void*             gSoundSystem{nullptr};
bool              gCapturing{false};
uint64_t          gInstallEpoch{0};
std::atomic<bool> gGateUpdateFloat{false};
thread_local bool gDrivingUpdateFloat = false;

struct ReleaseGuard {
    void* system{};
    ~ReleaseGuard() {
        if (!system) return;
        std::lock_guard lock(gSystemMutex);
        gSystems.endRelease(system);
    }
};

#if defined(_WIN32)
template <class Fn>
void resolve(HMODULE module, char const* name, Fn& out) {
    out = reinterpret_cast<Fn>(GetProcAddress(module, name));
}
#endif

int updateDetour(void* system) {
    if (system) {
        std::lock_guard lock(gSystemMutex);
        if (gCapturing) gSystems.observe(system);
    }
    auto const policy = gPolicy.load(std::memory_order_acquire);
    // FMOD_OK; the export ledger drives mixing.
    if (policy && policy->shouldGateUpdate && policy->shouldGateUpdate()) return 0;
    return reinterpret_cast<OrigUpdateFn>(gUpdateHook.original)(system);
}

int initDetour(void* system, int maxChannels, unsigned flags, void* extra) {
    uint64_t epoch;
    {
        std::lock_guard lock(gSystemMutex);
        epoch = gInstallEpoch;
    }
    int const result = reinterpret_cast<InitFn>(gInitHook.original)(system, maxChannels, flags, extra);
    if (result != 0 || !system) return result;
    {
        std::lock_guard lock(gSystemMutex);
        if (!gCapturing || epoch != gInstallEpoch) return result;
        // A successful re-init invalidates DSP handles even when FMOD reuses the address.
        gSystems.onInitialized(system);
    }
    auto const policy = gPolicy.load(std::memory_order_acquire);
    if (policy && policy->onSystemReady) policy->onSystemReady(system);
    return result;
}

int releaseDetour(void* system) {
    uint64_t     releasedGeneration = 0;
    ReleaseGuard releaseGuard;
    if (system) {
        std::lock_guard lock(gSystemMutex);
        if (gCapturing) {
            releasedGeneration  = gSystems.beginRelease(system);
            releaseGuard.system = system;
        }
    }
    if (releasedGeneration != 0) {
        auto const policy = gPolicy.load(std::memory_order_acquire);
        if (policy && policy->onSystemRelease) policy->onSystemRelease(system, releasedGeneration);
    }
    return reinterpret_cast<ReleaseFn>(gReleaseHook.original)(system);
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
    {
        std::lock_guard lock(gSystemMutex);
        if (gCapturing) gSoundSystem = soundSystem;
    }
    if (gGateUpdateFloat.load(std::memory_order_relaxed) && !gDrivingUpdateFloat) return;
    reinterpret_cast<OrigUpdateFloatFn>(gUpdateFloatHook.original)(soundSystem, dt);
}

void enableDetour(void* soundSystem, bool enable) {
    auto const policy = gPolicy.load(std::memory_order_acquire);
    if (policy && policy->deferEnable && policy->deferEnable(enable)) return;
    reinterpret_cast<OrigEnableFn>(gEnableHook.original)(soundSystem, enable);
}

void setOutputDeviceDetour(void* soundSystem, void const* deviceId) {
    auto const policy = gPolicy.load(std::memory_order_acquire);
    if (policy && policy->deferSetOutputDevice && policy->deferSetOutputDevice(deviceId)) return;
    reinterpret_cast<OrigSetOutputDeviceFn>(gSetOutputDeviceHook.original)(soundSystem, deviceId);
}

bool shouldSkipStreamPauseWait() {
    auto const policy = gPolicy.load(std::memory_order_acquire);
    return policy && policy->skipStreamPauseWait && policy->skipStreamPauseWait();
}

[[maybe_unused]] void streamPauseDirectDetour(void* soundSystem, uint64_t key) {
    if (shouldSkipStreamPauseWait()) return;
    reinterpret_cast<StreamPauseDirectFn>(gStreamPauseHook.original)(soundSystem, key);
}

[[maybe_unused]] uint64_t streamPauseFallbackDetour(void* soundSystem, uint64_t key) {
    if (shouldSkipStreamPauseWait()) return 0;
    return reinterpret_cast<StreamPauseFallbackFn>(gStreamPauseHook.original)(soundSystem, key);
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
        ports::logWarn("Export audio hooks: {} RVA is outside this game image", name);
        return nullptr;
    }
    uintptr_t const slot = *reinterpret_cast<uintptr_t const*>(image.base + slotRva);
    if (slot != image.base + fnRva) {
        ports::logWarn(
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
            ports::logWarn("Export audio hooks: stream pause thunk bytes differ; unsupported game build");
            return nullptr;
        }
        int32_t rel = 0;
        std::memcpy(&rel, thunk + 5, sizeof(rel));
        uintptr_t const target = image.base + cfg.streamPauseSiteRva + 9 + intptr_t(rel);
        if (target != image.base + cfg.streamPauseRva) {
            ports::logWarn("Export audio hooks: stream pause thunk target mismatch (rva=0x{:X})", target - image.base);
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
            ports::logWarn("Export audio hooks: stream pause call site bytes differ; unsupported game build");
            return nullptr;
        }
        int32_t rel = 0;
        std::memcpy(&rel, site + 8, sizeof(rel));
        uintptr_t const target = image.base + cfg.streamPauseSiteRva + 12 + intptr_t(rel);
        if (target != image.base + cfg.streamPauseRva) {
            ports::logWarn("Export audio hooks: stream pause call target mismatch (rva=0x{:X})", target - image.base);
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
    gReleaseHook.target =
        reinterpret_cast<void*>(GetProcAddress(fmod, "?release@System@FMOD@@QEAA?AW4FMOD_RESULT@@XZ"));
    if (!gReleaseHook.target)
        gReleaseHook.target = reinterpret_cast<void*>(GetProcAddress(fmod, "FMOD_System_Release"));
    auto const targets          = resolveSoundSystemFmodTargets();
    gUpdateFloatHook.target     = targets.updateFloat;
    gEnableHook.target          = targets.enable;
    gSetOutputDeviceHook.target = targets.setOutputDevice;
    gStreamPauseHook.target     = targets.streamPause;

    gPlaySoundHook.target = reinterpret_cast<void*>(GetProcAddress(
        fmod,
        "?playSound@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAVSound@2@PEAVChannelGroup@2@_NPEAPEAVChannel@2@@Z"
    ));
    if (!installHook(gPlaySoundHook, &playSoundDetour, "System::playSound") || !gApi.channelStop || !gApi.groupGetName)
        ports::logWarn("Preview audio: silent while paused is unavailable");

    {
        std::lock_guard lock(gSystemMutex);
        gCapturing = true;
    }
    std::array const installed{
        installHook(gUpdateHook, &updateDetour, "System::update"),
        installHook(gInitHook, &initDetour, "System::init"),
        installHook(gReleaseHook, &releaseDetour, "System::release"),
        installHook(gUpdateFloatHook, &updateFloatDetour, "update(float)"),
        installHook(gEnableHook, &enableDetour, "enable"),
        installHook(gSetOutputDeviceHook, &setOutputDeviceDetour, "setOutputDevice"),
        installStreamPauseHook(),
    };
    bool const complete = std::ranges::all_of(installed, std::identity{});
    if (!complete) {
        ports::logWarn("Export audio hooks: incomplete; audio export disabled");
        if (!platform::windows::tryUnhookWindowsAudioHooks()) {
            ports::logError("Export audio hooks: rollback incomplete");
        }
    }
    return complete;
#endif
}

static bool tryUninstall() {
    // Keep tracking the FMOD system and its generation until every DSP can be detached.
    if (!preview::reset() || exportcap::hasRetainedState()) {
        ports::logError("Windows audio hooks: audio cleanup pending; retaining FMOD system for retry");
        return false;
    }

    // Attempt every removal before retiring state shared by the remaining detours.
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
    if (!std::ranges::all_of(removed, std::identity{})) return false;

    {
        std::lock_guard lock(gSystemMutex);
        gCapturing = false;
        ++gInstallEpoch;
        gSystems.clearOnUninstall();
        gSoundSystem = nullptr;
    }
    setPolicy({});
    gGateUpdateFloat.store(false, std::memory_order_relaxed);
    return true;
}

void uninstall() {
    if (!platform::windows::tryUnhookWindowsAudioHooks()) ports::logError("Unable to remove all Windows audio hooks");
}

void setPolicy(Policy policy) {
    std::shared_ptr<Policy const> snapshot;
    if (policy.shouldGateUpdate || policy.onSystemReady || policy.deferEnable || policy.deferSetOutputDevice
        || policy.skipStreamPauseWait || policy.onSystemRelease) {
        snapshot = std::make_shared<Policy const>(std::move(policy));
    }
    gPolicy.store(std::move(snapshot), std::memory_order_release);
}

OrigUpdateFn origUpdateFn() { return reinterpret_cast<OrigUpdateFn>(gUpdateHook.original); }

FmodSystemSnapshot currentSystemSnapshot() noexcept {
    std::lock_guard lock(gSystemMutex);
    return gSystems.active;
}

bool isSystemLive(void* system, uint64_t generation) noexcept {
    std::lock_guard lock(gSystemMutex);
    return gCapturing && gSystems.isLive(system, generation);
}

bool hasConfirmedSystemRelease(void* system, uint64_t generation) noexcept {
    std::lock_guard lock(gSystemMutex);
    return gSystems.hasConfirmedRelease(system, generation);
}

void* currentSystem() { return currentSystemSnapshot().system; }

OrigUpdateFloatFn origUpdateFloatFn() { return reinterpret_cast<OrigUpdateFloatFn>(gUpdateFloatHook.original); }

void* currentSoundSystem() {
    std::lock_guard lock(gSystemMutex);
    return gSoundSystem;
}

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

bool playback::platform::windows::tryUnhookWindowsAudioHooks() { return audio::hooks::tryUninstall(); }
