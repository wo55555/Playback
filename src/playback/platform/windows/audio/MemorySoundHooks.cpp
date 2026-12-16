#include "playback/platform/windows/audio/MemorySoundHooks.h"

#include "playback/audio/AudioHooks.h"
#include "playback/audio/FmodMinimal.h"
#include "playback/game/sym/GameSymbols.h"
#include "playback/platform/windows/game/AdaptiveHook.h"
#include "playback/platform/windows/game/Services.h"
#include "playback/platform/windows/recording/WindowsNativeCaptureEvents.h"
#include "playback/ports/PlatformHost.h"
#include "playback/profiles/ActiveProfile.h"

#include "ll/api/memory/Hook.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/sound/SoundEngine.h"
#include "mc/deps/core/file/Path.h"

#include <algorithm>
#include <atomic>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

namespace playback::audio {

namespace {

std::atomic_bool gMemorySoundHooked{};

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
    auto& events = platform::windows::recording::WindowsNativeCaptureEvents::instance();
    if (events.isCaptureActive() && !events.isCapturePaused()) {
        events.emitMemorySound(
            soundName.getUtf8StringView(),
            data,
            static_cast<std::size_t>(dataSize),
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

template <typename T>
concept HasDirectPlayFromMemory = requires(
    T&                  soundEngine,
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
    soundEngine.playFromMemory(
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
};

template <typename T = ::SoundEngine>
struct SoundEnginePlayFromMemoryHook
: game::MemberHookBase<
      SoundEnginePlayFromMemoryHook<T>,
      T,
      ll::memory::HookPriority::Normal,
      uint64(::Core::Path const&, char const*, uint64, bool, float, float, float, float, bool, bool)> {
    using Base = game::MemberHookBase<
        SoundEnginePlayFromMemoryHook<T>,
        T,
        ll::memory::HookPriority::Normal,
        uint64(::Core::Path const&, char const*, uint64, bool, float, float, float, float, bool, bool)>;

    static constexpr typename Base::OriginFn identifier() noexcept { return &T::playFromMemory; }

    uint64 detour(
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
        return this->origin(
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
};

using PlayFromMemory4ArgFn  = uint64_t (*)(SoundEngine*, ::Core::Path const&, char const*, uint64_t);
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
using LoadFromMemoryFn =
    bool (*)(void* soundSystem, ::Core::Path const& soundPath, char const* data, uint64_t dataSize);
using NextSoundHandleFn = uint64_t (*)(void* soundSystem);
using PlayAtFn          = uint64_t (*)(
    void*               soundSystem,
    ::Core::Path const& soundPath,
    void const*         soundEvent,
    std::string const&  eventName,
    uint64_t            soundHandle,
    float               x,
    float               y,
    float               z,
    float               volume,
    float               pitch,
    bool                is3D,
    float               minDistance,
    float               maxDistance,
    bool                useLegacyMaxDistance,
    bool                isTTS
);

[[maybe_unused]] void*                       gPlayFromMemoryTarget = nullptr;
std::atomic<void*>                           gOriginalPlayFromMemory{nullptr};
[[maybe_unused]] profiles::MemorySoundLookup gInstalledLookup = profiles::MemorySoundLookup::None;

[[maybe_unused]] bool verifyStaticSoundSystemSlot(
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

[[maybe_unused]] void* resolvePlayFromMemoryTarget(profiles::AudioHooksProfile const& cfg) {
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

[[maybe_unused]] void*
resolveLiveSoundSystemSlot(uintptr_t vtableRva, void const* soundSystem, size_t slotIndex, uintptr_t expectedRva) {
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

[[maybe_unused]] uint64_t
playFromMemory4ArgDetour(SoundEngine* self, ::Core::Path const& soundName, char const* data, uint64_t dataSize) {
    recordMemorySoundIfActive(soundName, data, dataSize, false, 0.0f, 0.0f, 1.0f, 1.0f, false, true);
    auto const fn = reinterpret_cast<PlayFromMemory4ArgFn>(gOriginalPlayFromMemory.load(std::memory_order_acquire));
    if (!fn) return static_cast<uint64_t>(-1);
    return fn(self, soundName, data, dataSize);
}

[[maybe_unused]] uint64_t playFromMemory11ArgDetour(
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

template <typename T = ::SoundEngine>
bool hookMemorySoundsImpl(bool enable) {
    static bool installed = false;
    if constexpr (profiles::kActiveProfile.audioHooks.memorySound.memorySoundLookup
                  == profiles::MemorySoundLookup::None) {
        if constexpr (HasDirectPlayFromMemory<T>) {
            if (enable) {
                if (installed) return true;
                installed = SoundEnginePlayFromMemoryHook<T>::hook() == 0;
                return installed;
            }
            if (!installed) return true;
            if (!SoundEnginePlayFromMemoryHook<T>::unhook()) {
                ports::logWarn("Unable to remove SoundEngine::playFromMemory hook");
                return false;
            }
            installed = false;
            return true;
        } else {
            if (enable) {
                ports::logWarn("Memory sound hooks: SoundEngine::playFromMemory unavailable on this build");
                return false;
            }
            return true;
        }
    } else {
        if (enable) {
            if (installed) return true;
            auto const&         cfg    = profiles::kActiveProfile.audioHooks;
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
            installed =
                ll::memory::hook(gPlayFromMemoryTarget, detour, &original, ll::memory::HookPriority::Normal) == 0;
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
    }
}

struct MemorySoundSlots {
    void*             soundSystem;
    LoadFromMemoryFn  loadFromMemory;
    NextSoundHandleFn nextSoundHandle;
    PlayAtFn          playAt;
};

MemorySoundSlots liveMemorySoundSlots(SoundEngine& engine) noexcept {
    auto const& cfg = profiles::kActiveProfile.audioHooks;
    auto const& mem = cfg.memorySound;
    if (!mem.soundEngineMutedOffset || !mem.soundEngineSystemOffset) return {};
    auto* const bytes = reinterpret_cast<uint8_t*>(&engine);
    if (bytes[mem.soundEngineMutedOffset] != 0) return {};

    void* const system = bytes + mem.soundEngineSystemOffset;
    auto const  slot   = [system, vtable = cfg.soundSystemFmodVtableRva](size_t index, uintptr_t rva) {
        return resolveLiveSoundSystemSlot(vtable, system, index, rva);
    };
    auto const load = reinterpret_cast<LoadFromMemoryFn>(slot(mem.loadFromMemorySlot, mem.loadFromMemoryRva));
    auto const next = reinterpret_cast<NextSoundHandleFn>(slot(mem.nextSoundHandleSlot, mem.nextSoundHandleRva));
    auto const play = reinterpret_cast<PlayAtFn>(slot(mem.playAtSlot, mem.playAtRva));
    if (!load || !next || !play) return {};
    return {system, load, next, play};
}

template <typename T = ::SoundEngine>
uint64_t playMemorySoundImpl(
    T&                  soundEngine,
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
    if constexpr (profiles::kActiveProfile.audioHooks.memorySound.memorySoundLookup
                  == profiles::MemorySoundLookup::None) {
        if constexpr (HasDirectPlayFromMemory<T>) {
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
        } else {
            return static_cast<uint64_t>(-1);
        }
    } else {
        auto const& cfg = profiles::kActiveProfile.audioHooks;
        auto const& mem = cfg.memorySound;
        switch (mem.memorySoundLookup) {
        case profiles::MemorySoundLookup::None:
            return static_cast<uint64_t>(-1);
        case profiles::MemorySoundLookup::PlayFromMemory4Arg: {
            if (!data || dataSize == 0) return static_cast<uint64_t>(-1);
            auto const [soundSystem, loadFromMemory, nextSoundHandle, playAt] = liveMemorySoundSlots(soundEngine);
            if (!soundSystem) return static_cast<uint64_t>(-1);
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
            auto fn = reinterpret_cast<PlayFromMemory11ArgFn>(gOriginalPlayFromMemory.load(std::memory_order_acquire));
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
    }
}

} // namespace

MemorySoundReplayScope::MemorySoundReplayScope() : mPrevious(gReplayingMemorySound) { gReplayingMemorySound = true; }

MemorySoundReplayScope::~MemorySoundReplayScope() { gReplayingMemorySound = mPrevious; }

bool hookMemorySounds(bool enable) {
    bool const success = hookMemorySoundsImpl(enable);
    if (success) gMemorySoundHooked.store(enable, std::memory_order_release);
    return success;
}

bool isMemorySoundHooked() noexcept {
    if (!gMemorySoundHooked.load(std::memory_order_acquire)) return false;
    auto const  snapshot = hooks::currentSystemSnapshot();
    auto* const system   = hooks::currentSoundSystem();
    if (!snapshot.system || !system) return false;
    auto client = game::clientInstance();
    if (!client) return false;
    auto const engine = client->getSoundEngine().get();
    if (!engine) return false;
    if constexpr (profiles::kActiveProfile.audioHooks.memorySound.memorySoundLookup
                  == profiles::MemorySoundLookup::PlayFromMemory4Arg) {
        if (liveMemorySoundSlots(*engine).soundSystem != system) return false;
    }
    auto const getMaster = hooks::fmodApi().getMasterChannelGroup;
    void*      master    = nullptr;
    if (!getMaster || getMaster(snapshot.system, &master) != fmod::FMOD_OK || !master) return false;
    auto const current = hooks::currentSystemSnapshot();
    return current.system == snapshot.system && current.generation == snapshot.generation;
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
    return playMemorySoundImpl(
        soundEngine,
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

} // namespace playback::audio
