#include "playback/audio/MemorySoundHooks.h"

#include "playback/generated/SdkExports.h"
#include "playback/ports/PlatformHost.h"
#include "playback/record/Recorder.h"

#include "ll/api/memory/Hook.h"

#include "mc/client/sound/SoundEngine.h"
#include "mc/deps/core/file/Path.h"

#if !PLAYBACK_SDK_HAS_MC_SOUND_ENGINE_PLAY_FROM_MEMORY
#include "playback/game/sym/GameSymbols.h"
#include "playback/profiles/TargetProfile.h"
#if defined(_WIN32)
#include <Windows.h>
#endif
#endif

#include <algorithm>
#include <atomic>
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
std::atomic<void*>          gOriginalPlayFromMemory{nullptr};
profiles::MemorySoundLookup gInstalledLookup        = profiles::MemorySoundLookup::None;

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
    auto const& mem = cfg.memorySound;
    if (mem.playFromMemoryRva == 0) return nullptr;
    auto const image = game::sym::verifiedGameImage();
    if (!image.base || !image.size) return nullptr;

    size_t const minCheckBytes = std::max<size_t>(mem.playFromMemoryPrologueSize, 1);
    if (mem.playFromMemoryRva + minCheckBytes > image.size) return nullptr;

    if (!verifyStaticSoundSystemSlot(
            image.base,
            image.size,
            cfg.soundSystemFmodVtableRva,
            mem.loadFromMemorySlot,
            mem.loadFromMemoryRva
        )) {
        return nullptr;
    }

    if (mem.playFromMemoryPrologueSize > 0) {
        if (mem.playFromMemoryPrologueSize > mem.playFromMemoryPrologue.size()) return nullptr;
        auto const* prologue = reinterpret_cast<uint8_t const*>(image.base + mem.playFromMemoryRva);
        if (std::memcmp(prologue, mem.playFromMemoryPrologue.data(), mem.playFromMemoryPrologueSize) != 0) {
            return nullptr;
        }
    }

    return reinterpret_cast<void*>(image.base + mem.playFromMemoryRva);
}

void* resolveLiveSoundSystemSlot(
    uintptr_t   vtableRva,
    void const* soundSystem,
    size_t      slotIndex,
    uintptr_t   expectedRva
) {
    if (!soundSystem || vtableRva == 0 || expectedRva == 0) return nullptr;
    auto const      image   = game::sym::verifiedGameImage();
    uintptr_t const vtable  = *reinterpret_cast<uintptr_t const*>(soundSystem);
    uintptr_t const slotRva = vtableRva + slotIndex * sizeof(void*);
    if (!image.base || !image.size || vtable != image.base + vtableRva || slotRva + sizeof(void*) > image.size
        || expectedRva >= image.size) {
        return nullptr;
    }
    uintptr_t const fn = *reinterpret_cast<uintptr_t const*>(vtable + slotIndex * sizeof(void*));
    return fn == image.base + expectedRva ? reinterpret_cast<void*>(fn) : nullptr;
}

uint64_t playFromMemory4ArgDetour(SoundEngine* self, Core::Path const& soundName, char const* data, uint64_t dataSize) {
    recordMemorySoundIfActive(soundName, data, dataSize, false, 0.0f, 0.0f, 1.0f, 1.0f, false, true);
    auto const fn = reinterpret_cast<PlayFromMemory4ArgFn>(gOriginalPlayFromMemory.load(std::memory_order_acquire));
    if (!fn) return static_cast<uint64_t>(-1);
    return fn(self, soundName, data, dataSize);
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
    auto const fn = reinterpret_cast<PlayFromMemory11ArgFn>(gOriginalPlayFromMemory.load(std::memory_order_acquire));
    if (!fn) return static_cast<uint64_t>(-1);
    return fn(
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
        switch (cfg.memorySound.memorySoundLookup) {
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
        ll::memory::FuncPtr original = nullptr;
        installed                    = ll::memory::hook(
                        gPlayFromMemoryTarget,
                        detour,
                        &original,
                        ll::memory::HookPriority::Normal
                    )
                 == 0;
        if (!installed) {
            gPlayFromMemoryTarget = nullptr;
            gOriginalPlayFromMemory.store(nullptr, std::memory_order_release);
            return false;
        }
        gOriginalPlayFromMemory.store(original, std::memory_order_release);
        gInstalledLookup = cfg.memorySound.memorySoundLookup;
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
    gPlayFromMemoryTarget = nullptr;
    gOriginalPlayFromMemory.store(nullptr, std::memory_order_release);
    gInstalledLookup = profiles::MemorySoundLookup::None;
    installed        = false;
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
    auto const& mem = cfg.memorySound;
    switch (mem.memorySoundLookup) {
    case profiles::MemorySoundLookup::None:
        return static_cast<uint64_t>(-1);
    case profiles::MemorySoundLookup::PlayFromMemory4Arg: {
        if (!data || dataSize == 0) return static_cast<uint64_t>(-1);
        if (mem.soundEngineMutedOffset == 0 || mem.soundEngineSystemOffset == 0) {
            return static_cast<uint64_t>(-1);
        }
        auto const* bytes = reinterpret_cast<uint8_t const*>(&soundEngine);
        if (bytes[mem.soundEngineMutedOffset] != 0) return static_cast<uint64_t>(-1);

        void* const soundSystem    = const_cast<uint8_t*>(bytes + mem.soundEngineSystemOffset);
        auto const  loadFromMemory = reinterpret_cast<LoadFromMemoryFn>(resolveLiveSoundSystemSlot(
            cfg.soundSystemFmodVtableRva,
            soundSystem,
            mem.loadFromMemorySlot,
            mem.loadFromMemoryRva
        ));
        auto const  nextSoundHandle = reinterpret_cast<NextSoundHandleFn>(resolveLiveSoundSystemSlot(
            cfg.soundSystemFmodVtableRva,
            soundSystem,
            mem.nextSoundHandleSlot,
            mem.nextSoundHandleRva
        ));
        auto const  playAt         = reinterpret_cast<PlayAtFn>(
            resolveLiveSoundSystemSlot(cfg.soundSystemFmodVtableRva, soundSystem, mem.playAtSlot, mem.playAtRva)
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
        auto fn =
            reinterpret_cast<PlayFromMemory11ArgFn>(gOriginalPlayFromMemory.load(std::memory_order_acquire));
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
