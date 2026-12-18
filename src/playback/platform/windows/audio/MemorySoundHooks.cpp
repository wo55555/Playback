#include "playback/platform/windows/audio/MemorySoundHooks.h"

#include "playback/audio/AudioHooks.h"
#include "playback/audio/FmodMinimal.h"
#include "playback/platform/windows/game/sym/GameSymbols.h"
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
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>

namespace playback::audio {

namespace {

std::atomic_bool gMemorySoundHooked{};
std::mutex       gMemorySoundHookMutex;

std::atomic<uint32_t> gActiveMemorySoundDetours{0};
thread_local uint32_t tlsMemorySoundDetourDepth{0};

struct ActiveMemorySoundDetour {
    ActiveMemorySoundDetour() noexcept {
        gActiveMemorySoundDetours.fetch_add(1, std::memory_order_acq_rel);
        ++tlsMemorySoundDetourDepth;
    }
    ~ActiveMemorySoundDetour() {
        --tlsMemorySoundDetourDepth;
        gActiveMemorySoundDetours.fetch_sub(1, std::memory_order_release);
    }
    ActiveMemorySoundDetour(ActiveMemorySoundDetour const&)            = delete;
    ActiveMemorySoundDetour& operator=(ActiveMemorySoundDetour const&) = delete;
};

// Unhook can retire the trampoline while a detour is still recording. Protect only
// the original call; callbacks finishing after unhook use the restored entry point.
std::shared_timed_mutex gMemorySoundOriginMutex;
thread_local uint32_t   tlsMemorySoundOriginDepth{0};
std::atomic_bool        gMemorySoundDraining{};

struct MemorySoundOriginGuard {
    MemorySoundOriginGuard() {
        if (!tlsMemorySoundOriginDepth) gMemorySoundOriginMutex.lock_shared();
        ++tlsMemorySoundOriginDepth;
    }
    ~MemorySoundOriginGuard() {
        if (!--tlsMemorySoundOriginDepth) gMemorySoundOriginMutex.unlock_shared();
    }
    MemorySoundOriginGuard(MemorySoundOriginGuard const&)            = delete;
    MemorySoundOriginGuard& operator=(MemorySoundOriginGuard const&) = delete;
};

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
        ActiveMemorySoundDetour activeDetour;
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
        MemorySoundOriginGuard originGuard;
        if (gMemorySoundDraining) {
            return this->T::playFromMemory(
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

std::atomic<void*>         gPlayFromMemoryTarget{nullptr};
static ll::memory::FuncPtr gOriginalPlayFromMemorySlot = nullptr;

template <typename Fn>
Fn playFromMemoryOrigin() noexcept {
    if (gMemorySoundDraining) return reinterpret_cast<Fn>(gPlayFromMemoryTarget.load(std::memory_order_acquire));
    return reinterpret_cast<Fn>(
        std::atomic_ref<ll::memory::FuncPtr>(gOriginalPlayFromMemorySlot).load(std::memory_order_acquire)
    );
}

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
    ActiveMemorySoundDetour activeDetour;
    recordMemorySoundIfActive(soundName, data, dataSize, false, 0.0f, 0.0f, 1.0f, 1.0f, false, true);
    MemorySoundOriginGuard originGuard;
    auto const             fn = playFromMemoryOrigin<PlayFromMemory4ArgFn>();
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
    ActiveMemorySoundDetour activeDetour;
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
    MemorySoundOriginGuard originGuard;
    auto const             fn = playFromMemoryOrigin<PlayFromMemory11ArgFn>();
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
    if (tlsMemorySoundDetourDepth > 0) return enable && gMemorySoundHooked.load(std::memory_order_acquire);
    std::lock_guard lock(gMemorySoundHookMutex);

    constexpr auto              lookup = profiles::kActiveProfile.audioHooks.memorySound.memorySoundLookup;
    [[maybe_unused]] auto const detour = []() -> ll::memory::FuncPtr {
        if constexpr (lookup == profiles::MemorySoundLookup::PlayFromMemory4Arg) {
            return ll::memory::toFuncPtr(&playFromMemory4ArgDetour);
        } else if constexpr (lookup == profiles::MemorySoundLookup::PlayFromMemory11Arg) {
            return ll::memory::toFuncPtr(&playFromMemory11ArgDetour);
        }
        return nullptr;
    }();

    if (enable) {
        if (gMemorySoundHooked.load(std::memory_order_acquire)) return true;
        if (gMemorySoundDraining) return false;
        if constexpr (lookup == profiles::MemorySoundLookup::None) {
            if constexpr (HasDirectPlayFromMemory<T>) {
                if (SoundEnginePlayFromMemoryHook<T>::hook() != 0) return false;
            } else {
                ports::logWarn("Memory sound hooks: SoundEngine::playFromMemory unavailable on this build");
                return false;
            }
        } else {
            auto* const target = resolvePlayFromMemoryTarget(profiles::kActiveProfile.audioHooks);
            if (!target || !detour) {
                ports::logWarn("Memory sound hooks: SoundEngine::playFromMemory unavailable on this build");
                return false;
            }
            gPlayFromMemoryTarget.store(target, std::memory_order_release);
            if (ll::memory::hook(target, detour, &gOriginalPlayFromMemorySlot, ll::memory::HookPriority::Normal) != 0) {
                gPlayFromMemoryTarget.store(nullptr, std::memory_order_release);
                std::atomic_ref(gOriginalPlayFromMemorySlot).store(nullptr, std::memory_order_release);
                return false;
            }
        }
        gMemorySoundHooked.store(true, std::memory_order_release);
        return true;
    }

    auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    if (gMemorySoundHooked.load(std::memory_order_acquire)) {
        std::unique_lock originLock(gMemorySoundOriginMutex, deadline);
        if (!originLock) return false;
        bool removed = false;
        if constexpr (lookup == profiles::MemorySoundLookup::None) {
            if constexpr (HasDirectPlayFromMemory<T>) removed = SoundEnginePlayFromMemoryHook<T>::unhook();
        } else {
            auto* const target = gPlayFromMemoryTarget.load(std::memory_order_acquire);
            removed            = target && detour && ll::memory::unhook(target, detour);
        }
        if (!removed) {
            originLock.unlock();
            ports::logWarn("Unable to remove SoundEngine::playFromMemory hook");
            return false;
        }
        gMemorySoundHooked.store(false, std::memory_order_release);
        gMemorySoundDraining = true;
    }

    // A retry after timeout must finish the drain without unhooking twice.
    if (!gMemorySoundDraining) return true;
    while (gActiveMemorySoundDetours.load(std::memory_order_acquire) != 0) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    gPlayFromMemoryTarget.store(nullptr, std::memory_order_release);
    std::atomic_ref(gOriginalPlayFromMemorySlot).store(nullptr, std::memory_order_release);
    gMemorySoundDraining = false;
    return true;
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
            // Replay already suppresses capture; use the stable entry point across unhook.
            auto fn = reinterpret_cast<PlayFromMemory11ArgFn>(gPlayFromMemoryTarget.load(std::memory_order_acquire));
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

bool hookMemorySounds(bool enable) { return hookMemorySoundsImpl(enable); }

bool isMemorySoundHooked() noexcept {
    if (!gMemorySoundHooked.load(std::memory_order_acquire)) return false;
    auto lease = hooks::acquireCurrentSystemLease();
    if (!lease || !lease.soundSystem()) return false;
    auto client = game::clientInstance();
    if (!client) return false;
    auto const engine = client->getSoundEngine().get();
    if (!engine) return false;
    if constexpr (profiles::kActiveProfile.audioHooks.memorySound.memorySoundLookup
                  == profiles::MemorySoundLookup::PlayFromMemory4Arg) {
        if (liveMemorySoundSlots(*engine).soundSystem != lease.soundSystem()) return false;
    }
    auto const getMaster = hooks::fmodApi().getMasterChannelGroup;
    void*      master    = nullptr;
    return getMaster && getMaster(lease.system(), &master) == fmod::FMOD_OK && master;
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
