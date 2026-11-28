#include "MemorySoundHooks.h"

#include "playback/Playback.h"
#include "playback/record/Recorder.h"

#include "ll/api/io/Logger.h"
#include "ll/api/memory/Hook.h"
#include "ll/api/memory/Memory.h"

#include "mc/client/sound/SoundEngine.h"
#include "mc/deps/core/file/Path.h"

#include <Windows.h>
#include <cstddef>
#include <cstdint>

namespace playback::audio {

namespace {

constexpr uint64    MaxMemorySoundBytes           = 16ull * 1024ull * 1024ull;
constexpr uint32_t  kGameTimeDateStamp            = 0x69E8F5A1u;
constexpr uint32_t  kGameSizeOfImage              = 0x0EA9F000u;
constexpr uintptr_t kSoundSystemFmodVtableRva     = 0x0AEE7FE0u;
constexpr size_t    kLoadFromMemoryVtableSlot     = 20;
constexpr uintptr_t kLoadFromMemoryRva            = 0x049A8D80u;
constexpr uintptr_t kSoundEnginePlayFromMemoryRva = 0x6062C0u;

thread_local bool gReplayingMemorySound = false;

using PlayFromMemoryFn = uint64 (*)(
    SoundEngine*        self,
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
);

PlayFromMemoryFn gOriginalPlayFromMemory = nullptr;
void*            gPlayFromMemoryTarget   = nullptr;

void* resolveSoundEnginePlayFromMemory() {
    auto const base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (!base) return nullptr;
    auto const* dos = reinterpret_cast<IMAGE_DOS_HEADER const*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) return nullptr;
    auto const* nt = reinterpret_cast<IMAGE_NT_HEADERS64 const*>(base + static_cast<uintptr_t>(dos->e_lfanew));
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        return nullptr;
    }
    if (nt->FileHeader.TimeDateStamp != kGameTimeDateStamp || nt->OptionalHeader.SizeOfImage != kGameSizeOfImage) {
        return nullptr;
    }
    uintptr_t const slotRva = kSoundSystemFmodVtableRva + kLoadFromMemoryVtableSlot * sizeof(void*);
    if (slotRva + sizeof(void*) > nt->OptionalHeader.SizeOfImage) return nullptr;
    if (*reinterpret_cast<uintptr_t const*>(base + slotRva) != base + kLoadFromMemoryRva) return nullptr;
    if (kSoundEnginePlayFromMemoryRva >= nt->OptionalHeader.SizeOfImage) return nullptr;
    return reinterpret_cast<void*>(base + kSoundEnginePlayFromMemoryRva);
}

uint64 playFromMemoryDetour(
    SoundEngine*        self,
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
    if (!gReplayingMemorySound && data != nullptr && dataSize > 0 && dataSize <= MaxMemorySoundBytes) {
        auto& recorder = record::Recorder::getInstance();
        if (recorder.isActive() && !recorder.isPaused()) {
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
    }
    if (!gOriginalPlayFromMemory) return static_cast<uint64>(-1);
    return gOriginalPlayFromMemory(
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

} // namespace

MemorySoundReplayScope::MemorySoundReplayScope() : mPrevious(gReplayingMemorySound) { gReplayingMemorySound = true; }

MemorySoundReplayScope::~MemorySoundReplayScope() { gReplayingMemorySound = mPrevious; }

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
    auto fn = gOriginalPlayFromMemory;
    if (!fn) fn = reinterpret_cast<PlayFromMemoryFn>(resolveSoundEnginePlayFromMemory());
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

bool hookMemorySounds(bool enable) {
    static bool installed = false;
    if (enable) {
        if (installed) return true;
        gPlayFromMemoryTarget = resolveSoundEnginePlayFromMemory();
        if (!gPlayFromMemoryTarget) {
            Playback::getInstance().getSelf().getLogger().warn(
                "Memory sound hooks: SoundEngine::playFromMemory unavailable on this build"
            );
            return false;
        }
        installed = ll::memory::hook(
                        gPlayFromMemoryTarget,
                        ll::memory::toFuncPtr(&playFromMemoryDetour),
                        reinterpret_cast<void**>(&gOriginalPlayFromMemory),
                        ll::memory::HookPriority::Normal
                    )
                 == 0;
        if (!installed) {
            gOriginalPlayFromMemory = nullptr;
            gPlayFromMemoryTarget   = nullptr;
        }
        return installed;
    }
    if (!installed) return true;
    if (!gPlayFromMemoryTarget
        || !ll::memory::unhook(gPlayFromMemoryTarget, ll::memory::toFuncPtr(&playFromMemoryDetour))) {
        Playback::getInstance().getSelf().getLogger().warn("Unable to remove SoundEngine::playFromMemory hook");
        return false;
    }
    gOriginalPlayFromMemory = nullptr;
    gPlayFromMemoryTarget   = nullptr;
    installed               = false;
    return true;
}

} // namespace playback::audio
