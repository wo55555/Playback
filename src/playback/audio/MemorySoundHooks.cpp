#include "MemorySoundHooks.h"

#include "playback/Playback.h"
#include "playback/record/Recorder.h"

#include "ll/api/memory/Hook.h"

#include "mc/deps/core/file/Path.h"

#include <Windows.h>
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

namespace playback::audio {

namespace {

constexpr uint64_t MaxMemorySoundBytes = 16ull * 1024ull * 1024ull;

// SoundEngine / SoundSystemFMOD layout on 1.26.10.04 (1.26.10 SDK does not export SoundEngine::playFromMemory).
constexpr uintptr_t SoundEnginePlayFromMemoryRva = 0x26BFCD0;
constexpr uintptr_t SoundEngineMutedOffset       = 0xF80;
constexpr uintptr_t SoundEngineSystemOffset      = 0x18;
constexpr uintptr_t SoundSystemFmodVtableRva     = 0x922A918;
constexpr size_t    LoadFromMemoryVtableSlot     = 20;
constexpr uintptr_t LoadFromMemoryRva            = 0x6E874C0;
constexpr size_t    PlayAtVtableSlot             = 34;
constexpr uintptr_t PlayAtRva                    = 0x6E893A0;
constexpr size_t    NextSoundHandleVtableSlot    = 60;
constexpr uintptr_t NextSoundHandleRva           = 0x6E82400;

using PlayFromMemoryFn  = uint64_t (*)(SoundEngine*, Core::Path const&, char const*, uint64_t);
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

thread_local bool   gReplayingMemorySound   = false;
void*               gPlayFromMemoryTarget   = nullptr;
ll::memory::FuncPtr gOriginalPlayFromMemory = nullptr;
bool                gHookInstalled          = false;

uintptr_t gameImageSize(uintptr_t base) {
    auto const dos = reinterpret_cast<IMAGE_DOS_HEADER const*>(base);
    auto const nt  = reinterpret_cast<IMAGE_NT_HEADERS64 const*>(base + dos->e_lfanew);
    return nt->OptionalHeader.SizeOfImage;
}

void* resolvePlayFromMemoryTarget() {
    auto const base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (!base) return nullptr;
    auto const size = gameImageSize(base);
    if (SoundEnginePlayFromMemoryRva + 16 > size) return nullptr;
    auto const*                       prologue = reinterpret_cast<uint8_t const*>(base + SoundEnginePlayFromMemoryRva);
    constexpr std::array<uint8_t, 16> Expected{
        0x40,
        0x53,
        0x55,
        0x56,
        0x57,
        0x48,
        0x81,
        0xEC,
        0xA8,
        0x00,
        0x00,
        0x00,
        0x48,
        0x8B,
        0xDA,
        0x80,
    };
    if (std::memcmp(prologue, Expected.data(), Expected.size()) != 0) return nullptr;
    return reinterpret_cast<void*>(base + SoundEnginePlayFromMemoryRva);
}

void* resolveSoundSystemSlot(void const* soundSystem, size_t slotIndex, uintptr_t expectedRva) {
    auto const base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (!base || !soundSystem) return nullptr;
    auto const      size    = gameImageSize(base);
    uintptr_t const vtable  = *reinterpret_cast<uintptr_t const*>(soundSystem);
    uintptr_t const slotRva = SoundSystemFmodVtableRva + slotIndex * sizeof(void*);
    if (vtable != base + SoundSystemFmodVtableRva || slotRva + sizeof(void*) > size || expectedRva >= size) {
        return nullptr;
    }
    uintptr_t const fn = *reinterpret_cast<uintptr_t const*>(vtable + slotIndex * sizeof(void*));
    return fn == base + expectedRva ? reinterpret_cast<void*>(fn) : nullptr;
}

uint64_t playFromMemoryDetour(SoundEngine* self, Core::Path const& soundName, char const* data, uint64_t dataSize) {
    if (!gReplayingMemorySound && data != nullptr && dataSize > 0 && dataSize <= MaxMemorySoundBytes) {
        auto& recorder = record::Recorder::getInstance();
        if (recorder.isActive() && !recorder.isPaused()) {
            recorder.recordMemorySound(
                soundName.getUtf8StringView(),
                data,
                static_cast<size_t>(dataSize),
                false,
                0.0f,
                0.0f,
                1.0f,
                1.0f,
                false,
                true
            );
        }
    }
    return reinterpret_cast<PlayFromMemoryFn>(gOriginalPlayFromMemory)(self, soundName, data, dataSize);
}

} // namespace

MemorySoundReplayScope::MemorySoundReplayScope() : mPrevious(gReplayingMemorySound) { gReplayingMemorySound = true; }

MemorySoundReplayScope::~MemorySoundReplayScope() { gReplayingMemorySound = mPrevious; }

bool hookMemorySounds(bool enable) {
    if (enable) {
        if (gHookInstalled) return true;
        gPlayFromMemoryTarget = resolvePlayFromMemoryTarget();
        if (!gPlayFromMemoryTarget) return false;
        gHookInstalled = ll::memory::hook(
                             gPlayFromMemoryTarget,
                             ll::memory::toFuncPtr(&playFromMemoryDetour),
                             &gOriginalPlayFromMemory,
                             ll::memory::HookPriority::Normal
                         )
                      == 0;
        if (!gHookInstalled) {
            gPlayFromMemoryTarget   = nullptr;
            gOriginalPlayFromMemory = nullptr;
        }
        return gHookInstalled;
    }
    if (!gHookInstalled) return true;
    if (!ll::memory::unhook(gPlayFromMemoryTarget, ll::memory::toFuncPtr(&playFromMemoryDetour))) {
        Playback::getInstance().getSelf().getLogger().warn("Unable to remove SoundEngine::playFromMemory hook");
        return false;
    }
    gPlayFromMemoryTarget   = nullptr;
    gOriginalPlayFromMemory = nullptr;
    gHookInstalled          = false;
    return true;
}

uint64_t playMemorySound(
    SoundEngine&      soundEngine,
    Core::Path const& soundName,
    char const*       data,
    uint64_t          dataSize,
    bool              is3D,
    float             minDistance,
    float             maxDistance,
    float             volume,
    float             pitch,
    bool              useLegacyMaxDistance,
    bool              isTTS
) {
    if (!data || dataSize == 0) return ~0ull;
    auto const* bytes = reinterpret_cast<uint8_t const*>(&soundEngine);
    if (bytes[SoundEngineMutedOffset] != 0) return ~0ull;

    void* const soundSystem    = const_cast<uint8_t*>(bytes + SoundEngineSystemOffset);
    auto const  loadFromMemory = reinterpret_cast<LoadFromMemoryFn>(
        resolveSoundSystemSlot(soundSystem, LoadFromMemoryVtableSlot, LoadFromMemoryRva)
    );
    auto const nextSoundHandle = reinterpret_cast<NextSoundHandleFn>(
        resolveSoundSystemSlot(soundSystem, NextSoundHandleVtableSlot, NextSoundHandleRva)
    );
    auto const playAt = reinterpret_cast<PlayAtFn>(resolveSoundSystemSlot(soundSystem, PlayAtVtableSlot, PlayAtRva));
    if (!loadFromMemory || !nextSoundHandle || !playAt) return ~0ull;

    if (!loadFromMemory(soundSystem, soundName, data, dataSize)) return ~0ull;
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

} // namespace playback::audio
