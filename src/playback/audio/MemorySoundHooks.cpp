#include "playback/audio/MemorySoundHooks.h"

#include "playback/generated/SdkExports.h"
#include "playback/ports/PlatformHost.h"
#include "playback/record/Recorder.h"

#include "ll/api/memory/Hook.h"

#include "mc/client/sound/SoundEngine.h"
#include "mc/deps/core/file/Path.h"

#if !PLAYBACK_SDK_HAS_MC_SOUND_ENGINE_PLAY_FROM_MEMORY
#include "playback/profiles/TargetProfile.h"
#if defined(_WIN32)
#include <Windows.h>
#endif
#endif

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

namespace playback::audio {

namespace {

constexpr uint64_t MaxMemorySoundBytes = 16ull * 1024ull * 1024ull;

thread_local bool gReplayingMemorySound = false;

void recordMemorySoundIfActive(
    ::Core::Path const& soundName,
    char const*         data,
    uint64_t            dataSize,
    bool                is3D,
    float               minDistance,
    float               maxDistance,
    float               volume,
    float               pitch,
    bool                useLegacyMaxDistance,
    bool                isTTS
) {
    if (gReplayingMemorySound || data == nullptr || dataSize == 0 || dataSize > MaxMemorySoundBytes) return;
    auto& recorder = record::Recorder::getInstance();
    if (!recorder.isActive() || recorder.isPaused()) return;
    recorder.recordMemorySound(
        soundName.getUtf8StringView(),
        data,
        static_cast<size_t>(dataSize),
        is3D,
        minDistance,
        maxDistance,
        volume,
        pitch,
        useLegacyMaxDistance,
        isTTS
    );
}

#if PLAYBACK_SDK_HAS_MC_SOUND_ENGINE_PLAY_FROM_MEMORY

LL_TYPE_INSTANCE_HOOK(
    SoundEnginePlayFromMemoryHook,
    ll::memory::HookPriority::Normal,
    SoundEngine,
    &SoundEngine::playFromMemory,
    uint64,
    ::Core::Path const& soundName,
    char const*         data,
    uint64              dataSize,
    bool                is3D,
    float               minDistance,
    float               maxDistance,
    float               volume,
    float               pitch,
    bool                useLegacyMaxDistance,
    bool                isTTS
) {
    recordMemorySoundIfActive(
        soundName,
        data,
        static_cast<uint64_t>(dataSize),
        is3D,
        minDistance,
        maxDistance,
        volume,
        pitch,
        useLegacyMaxDistance,
        isTTS
    );
    return origin(
        soundName,
        data,
        dataSize,
        is3D,
        minDistance,
        maxDistance,
        volume,
        pitch,
        useLegacyMaxDistance,
        isTTS
    );
}

#elif defined(_WIN32)

using PlayFromMemory4ArgFn  = uint64_t (*)(SoundEngine*, Core::Path const&, char const*, uint64_t);
using PlayFromMemory11ArgFn = uint64_t (*)(
    SoundEngine*        self,
    ::Core::Path const& soundName,
    char const*         data,
    uint64_t            dataSize,
    bool                is3D,
    float               minDistance,
    float               maxDistance,
    float               volume,
    float               pitch,
    bool                useLegacyMaxDistance,
    bool                isTTS
);
using LoadFromMemoryFn  = bool (*)(void* soundSystem, Core::Path const& soundPath, char const* data, uint64_t dataSize);
using NextSoundHandleFn = uint64_t (*)(void* soundSystem);
using PlayAtFn          = uint64_t (*)(
    void*              soundSystem,
    Core::Path const&  soundPath,
    void const*        soundEvent,
    std::string const& eventName,
    uint64_t           soundHandle,
    float              x,
    float              y,
    float              z,
    float              volume,
    float              pitch,
    bool               is3D,
    float              minDistance,
    float              maxDistance,
    bool               useLegacyMaxDistance,
    bool               isTTS
);

void*                       gPlayFromMemoryTarget   = nullptr;
ll::memory::FuncPtr         gOriginalPlayFromMemory = nullptr;
profiles::MemorySoundLookup gInstalledLookup        = profiles::MemorySoundLookup::None;

uintptr_t gameImageSize(uintptr_t base) {
    if (!base) return 0;
    auto const* dos = reinterpret_cast<IMAGE_DOS_HEADER const*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) return 0;
    auto const* nt = reinterpret_cast<IMAGE_NT_HEADERS64 const*>(base + static_cast<uintptr_t>(dos->e_lfanew));
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        return 0;
    }
    return nt->OptionalHeader.SizeOfImage;
}

bool verifyStaticSoundSystemSlot(
    uintptr_t base,
    uintptr_t size,
    uintptr_t vtableRva,
    size_t    slotIndex,
    uintptr_t expectedRva
) {
    if (vtableRva == 0 || expectedRva == 0) return true;
    uintptr_t const slotRva = vtableRva + slotIndex * sizeof(void*);
    if (slotRva + sizeof(void*) > size || expectedRva >= size) return false;
    return *reinterpret_cast<uintptr_t const*>(base + slotRva) == base + expectedRva;
}

void* resolvePlayFromMemoryTarget(profiles::AudioHooksProfile const& cfg) {
    if (cfg.playFromMemoryRva == 0) return nullptr;
    auto const base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    auto const size = gameImageSize(base);
    if (!size) return nullptr;

    size_t const minCheckBytes = std::max<size_t>(cfg.playFromMemoryPrologueSize, 1);
    if (cfg.playFromMemoryRva + minCheckBytes > size) return nullptr;

    if (!verifyStaticSoundSystemSlot(
            base,
            size,
            cfg.soundSystemFmodVtableRva,
            cfg.loadFromMemorySlot,
            cfg.loadFromMemoryRva
        )) {
        return nullptr;
    }

    if (cfg.playFromMemoryPrologueSize > 0) {
        if (cfg.playFromMemoryPrologueSize > cfg.playFromMemoryPrologue.size()) return nullptr;
        auto const* prologue = reinterpret_cast<uint8_t const*>(base + cfg.playFromMemoryRva);
        if (std::memcmp(prologue, cfg.playFromMemoryPrologue.data(), cfg.playFromMemoryPrologueSize) != 0) {
            return nullptr;
        }
    }

    return reinterpret_cast<void*>(base + cfg.playFromMemoryRva);
}

void* resolveLiveSoundSystemSlot(
    uintptr_t   vtableRva,
    void const* soundSystem,
    size_t      slotIndex,
    uintptr_t   expectedRva
) {
    if (!soundSystem || vtableRva == 0 || expectedRva == 0) return nullptr;
    auto const      base    = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    auto const      size    = gameImageSize(base);
    uintptr_t const vtable  = *reinterpret_cast<uintptr_t const*>(soundSystem);
    uintptr_t const slotRva = vtableRva + slotIndex * sizeof(void*);
    if (!size || vtable != base + vtableRva || slotRva + sizeof(void*) > size || expectedRva >= size) {
        return nullptr;
    }
    uintptr_t const fn = *reinterpret_cast<uintptr_t const*>(vtable + slotIndex * sizeof(void*));
    return fn == base + expectedRva ? reinterpret_cast<void*>(fn) : nullptr;
}

uint64_t playFromMemory4ArgDetour(SoundEngine* self, Core::Path const& soundName, char const* data, uint64_t dataSize) {
    recordMemorySoundIfActive(soundName, data, dataSize, false, 0.0f, 0.0f, 1.0f, 1.0f, false, true);
    if (!gOriginalPlayFromMemory) return static_cast<uint64_t>(-1);
    return reinterpret_cast<PlayFromMemory4ArgFn>(gOriginalPlayFromMemory)(self, soundName, data, dataSize);
}

uint64_t playFromMemory11ArgDetour(
    SoundEngine*        self,
    ::Core::Path const& soundName,
    char const*         data,
    uint64_t            dataSize,
    bool                is3D,
    float               minDistance,
    float               maxDistance,
    float               volume,
    float               pitch,
    bool                useLegacyMaxDistance,
    bool                isTTS
) {
    recordMemorySoundIfActive(
        soundName,
        data,
        dataSize,
        is3D,
        minDistance,
        maxDistance,
        volume,
        pitch,
        useLegacyMaxDistance,
        isTTS
    );
    if (!gOriginalPlayFromMemory) return static_cast<uint64_t>(-1);
    return reinterpret_cast<PlayFromMemory11ArgFn>(gOriginalPlayFromMemory)(
        self,
        soundName,
        data,
        dataSize,
        is3D,
        minDistance,
        maxDistance,
        volume,
        pitch,
        useLegacyMaxDistance,
        isTTS
    );
}

#endif

} // namespace

MemorySoundReplayScope::MemorySoundReplayScope() : mPrevious(gReplayingMemorySound) { gReplayingMemorySound = true; }

MemorySoundReplayScope::~MemorySoundReplayScope() { gReplayingMemorySound = mPrevious; }

bool hookMemorySounds(bool enable) {
    static bool installed = false;
#if PLAYBACK_SDK_HAS_MC_SOUND_ENGINE_PLAY_FROM_MEMORY
    if (enable) {
        if (installed) return true;
        installed = SoundEnginePlayFromMemoryHook::hook() == 0;
        return installed;
    }
    if (!installed) return true;
    if (!SoundEnginePlayFromMemoryHook::unhook()) {
        ports::logWarn("Unable to remove SoundEngine::playFromMemory hook");
        return false;
    }
    installed = false;
    return true;
#elif defined(_WIN32)
    if (enable) {
        if (installed) return true;
        auto const& cfg    = profiles::activeTargetProfile().audioHooks;
        ll::memory::FuncPtr detour = nullptr;
        switch (cfg.memorySoundLookup) {
        case profiles::MemorySoundLookup::None:
            ports::logWarn("Memory sound hooks: SoundEngine::playFromMemory unavailable on this build");
            return false;
        case profiles::MemorySoundLookup::PlayFromMemory4Arg:
            detour = ll::memory::toFuncPtr(&playFromMemory4ArgDetour);
            break;
        case profiles::MemorySoundLookup::PlayFromMemory11Arg:
            detour = ll::memory::toFuncPtr(&playFromMemory11ArgDetour);
            break;
        }
        gPlayFromMemoryTarget = resolvePlayFromMemoryTarget(cfg);
        if (!gPlayFromMemoryTarget) {
            ports::logWarn("Memory sound hooks: SoundEngine::playFromMemory unavailable on this build");
            return false;
        }
        installed = ll::memory::hook(
                        gPlayFromMemoryTarget,
                        detour,
                        &gOriginalPlayFromMemory,
                        ll::memory::HookPriority::Normal
                    )
                 == 0;
        if (!installed) {
            gPlayFromMemoryTarget   = nullptr;
            gOriginalPlayFromMemory = nullptr;
            return false;
        }
        gInstalledLookup = cfg.memorySoundLookup;
        return true;
    }
    if (!installed) return true;
    ll::memory::FuncPtr detour = nullptr;
    switch (gInstalledLookup) {
    case profiles::MemorySoundLookup::None:
        break;
    case profiles::MemorySoundLookup::PlayFromMemory4Arg:
        detour = ll::memory::toFuncPtr(&playFromMemory4ArgDetour);
        break;
    case profiles::MemorySoundLookup::PlayFromMemory11Arg:
        detour = ll::memory::toFuncPtr(&playFromMemory11ArgDetour);
        break;
    }
    if (!gPlayFromMemoryTarget || !detour || !ll::memory::unhook(gPlayFromMemoryTarget, detour)) {
        ports::logWarn("Unable to remove SoundEngine::playFromMemory hook");
        return false;
    }
    gPlayFromMemoryTarget   = nullptr;
    gOriginalPlayFromMemory = nullptr;
    gInstalledLookup        = profiles::MemorySoundLookup::None;
    installed               = false;
    return true;
#else
    if (enable) {
        ports::logWarn("Memory sound hooks: SoundEngine::playFromMemory unavailable on this platform");
        return false;
    }
    (void)installed;
    return true;
#endif
}

uint64_t playMemorySound(
    SoundEngine&        soundEngine,
    ::Core::Path const& soundName,
    char const*         data,
    uint64_t            dataSize,
    bool                is3D,
    float               minDistance,
    float               maxDistance,
    float               volume,
    float               pitch,
    bool                useLegacyMaxDistance,
    bool                isTTS
) {
#if PLAYBACK_SDK_HAS_MC_SOUND_ENGINE_PLAY_FROM_MEMORY
    return static_cast<uint64_t>(soundEngine.playFromMemory(
        soundName,
        data,
        static_cast<uint64>(dataSize),
        is3D,
        minDistance,
        maxDistance,
        volume,
        pitch,
        useLegacyMaxDistance,
        isTTS
    ));
#elif defined(_WIN32)
    auto const& cfg = profiles::activeTargetProfile().audioHooks;
    switch (cfg.memorySoundLookup) {
    case profiles::MemorySoundLookup::None:
        return static_cast<uint64_t>(-1);
    case profiles::MemorySoundLookup::PlayFromMemory4Arg: {
        if (!data || dataSize == 0) return static_cast<uint64_t>(-1);
        if (cfg.soundEngineMutedOffset == 0 || cfg.soundEngineSystemOffset == 0) {
            return static_cast<uint64_t>(-1);
        }
        auto const* bytes = reinterpret_cast<uint8_t const*>(&soundEngine);
        if (bytes[cfg.soundEngineMutedOffset] != 0) return static_cast<uint64_t>(-1);

        void* const soundSystem    = const_cast<uint8_t*>(bytes + cfg.soundEngineSystemOffset);
        auto const  loadFromMemory = reinterpret_cast<LoadFromMemoryFn>(resolveLiveSoundSystemSlot(
            cfg.soundSystemFmodVtableRva,
            soundSystem,
            cfg.loadFromMemorySlot,
            cfg.loadFromMemoryRva
        ));
        auto const  nextSoundHandle = reinterpret_cast<NextSoundHandleFn>(resolveLiveSoundSystemSlot(
            cfg.soundSystemFmodVtableRva,
            soundSystem,
            cfg.nextSoundHandleSlot,
            cfg.nextSoundHandleRva
        ));
        auto const  playAt         = reinterpret_cast<PlayAtFn>(
            resolveLiveSoundSystemSlot(cfg.soundSystemFmodVtableRva, soundSystem, cfg.playAtSlot, cfg.playAtRva)
        );
        if (!loadFromMemory || !nextSoundHandle || !playAt) return static_cast<uint64_t>(-1);

        if (!loadFromMemory(soundSystem, soundName, data, dataSize)) return static_cast<uint64_t>(-1);
        uint64_t const    handle        = nextSoundHandle(soundSystem);
        float const       clampedVolume = std::clamp(volume, 0.0f, 1.0f);
        std::string const eventName(soundName.getUtf8StringView());
        return playAt(
            soundSystem,
            soundName,
            nullptr,
            eventName,
            handle,
            0.0f,
            0.0f,
            0.0f,
            clampedVolume,
            pitch,
            is3D,
            minDistance,
            maxDistance,
            useLegacyMaxDistance,
            isTTS
        );
    }
    case profiles::MemorySoundLookup::PlayFromMemory11Arg: {
        auto fn = reinterpret_cast<PlayFromMemory11ArgFn>(gOriginalPlayFromMemory);
        if (!fn) fn = reinterpret_cast<PlayFromMemory11ArgFn>(resolvePlayFromMemoryTarget(cfg));
        if (!fn) return static_cast<uint64_t>(-1);
        return fn(
            &soundEngine,
            soundName,
            data,
            dataSize,
            is3D,
            minDistance,
            maxDistance,
            volume,
            pitch,
            useLegacyMaxDistance,
            isTTS
        );
    }
    }
    return static_cast<uint64_t>(-1);
#else
    (void)soundEngine;
    (void)soundName;
    (void)data;
    (void)dataSize;
    (void)is3D;
    (void)minDistance;
    (void)maxDistance;
    (void)volume;
    (void)pitch;
    (void)useLegacyMaxDistance;
    (void)isTTS;
    return static_cast<uint64_t>(-1);
#endif
}

} // namespace playback::audio
