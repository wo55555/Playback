#pragma once

#include <cstdint>
#include <functional>
#include <memory>

namespace playback::audio::fmod {
struct CApi;
}

// Hooks on the game's FMOD system that let the export-audio capture drive the mixer itself.
namespace playback::audio::hooks {

struct FmodSystemSnapshot {
    void*    system{nullptr};
    uint64_t generation{0};
};
[[nodiscard]] FmodSystemSnapshot currentSystemSnapshot() noexcept;
enum class SystemStatus : uint8_t { Live, Releasing, ConfirmedReleased, Unhooked };
[[nodiscard]] SystemStatus systemStatus(void* system, uint64_t generation) noexcept;
// Only Live generations accept new leases.
[[nodiscard]] bool isSystemLive(void* system, uint64_t generation) noexcept;
// True iff `(system, generation)` was confirmed released (via System::release or same-address re-init), distinguishing
// confirmed destruction from multi-system switches or hook uninstall().
[[nodiscard]] bool hasConfirmedSystemRelease(void* system, uint64_t generation) noexcept;

namespace detail {
struct ThreadLeases;
struct SystemRegistry;
} // namespace detail

// Acquire on the thread making the native call. A reentrant release excludes that thread's own leases.
class SystemLease {
public:
    SystemLease() noexcept = default;
    SystemLease(SystemLease&& other) noexcept;
    SystemLease& operator=(SystemLease&& other) noexcept;
    ~SystemLease() noexcept;
    SystemLease(SystemLease const&)            = delete;
    SystemLease& operator=(SystemLease const&) = delete;

    explicit               operator bool() const noexcept { return mSystem != nullptr && mGeneration != 0; }
    [[nodiscard]] void*    system() const noexcept { return mSystem; }
    [[nodiscard]] uint64_t generation() const noexcept { return mGeneration; }
    [[nodiscard]] void*    soundSystem() const noexcept { return mSoundSystem; }
    void                   reset() noexcept;

private:
    friend struct detail::SystemRegistry;
    SystemLease(
        void*                                 system,
        uint64_t                              generation,
        void*                                 soundSystem,
        std::shared_ptr<detail::ThreadLeases> owner
    ) noexcept;

    void*                                 mSystem{};
    uint64_t                              mGeneration{};
    void*                                 mSoundSystem{};
    std::shared_ptr<detail::ThreadLeases> mOwner;
};

[[nodiscard]] SystemLease acquireSystemLease(void* system, uint64_t generation) noexcept;
[[nodiscard]] SystemLease acquireCurrentSystemLease() noexcept;
[[nodiscard]] void*       soundSystemFor(void* system, uint64_t generation) noexcept;

// Returns true only when every hook the audio export needs is installed.
bool install();
void uninstall();

// Callbacks the export-capture module registers so it can drive the game's FMOD system. All default to no-op.
struct Policy {
    // Return true to swallow a System::update call (gate it) instead of calling the original.
    std::function<bool(void* system, uint64_t generation)> shouldGateUpdate;
    // Called after System::init succeeds; a new system during an export means the export lost its output.
    std::function<void(void* system)> onSystemReady;
    // SoundSystemFMOD::enable (slot 6, mixerSuspend/Resume). Return true to swallow the call; the export replays it.
    std::function<bool(void* soundSystem, bool enabled)> deferEnable;
    // SoundSystemFMOD::setOutputDevice (slot 4, setDriver + setOutput). Return true to swallow; deviceId is 16 bytes.
    std::function<bool(void* soundSystem, void const* deviceId)> deferSetOutputDevice;
    // Ore UI stream pause helper busy-waits on Channel::getPosition, which never advances without a mixer thread.
    // Return true to skip it.
    std::function<bool()> skipStreamPauseWait;
    // Begin runs after other threads drain; complete sees the committed retirement or rollback.
    std::function<void(void* system, uint64_t generation)>                onSystemReleaseBegin;
    std::function<void(void* system, uint64_t generation, bool released)> onSystemReleaseComplete;
};

void setPolicy(Policy policy);

// origUpdate drives the gated FMOD mixer; currentSystem is the live system.
using OrigUpdateFn = int (*)(void* system);
OrigUpdateFn origUpdateFn();
void*        currentSystem();

// SoundSystemFMOD::update(float), the game layer's per-frame audio tick: it unpauses channels, submits 3D listeners,
// and cleans up dead sounds on top of the bare FMOD System::update. The export must drive this (not the bare update)
// so channels actually play.
using OrigUpdateFloatFn = void (*)(void* soundSystem, float dt);
OrigUpdateFloatFn origUpdateFloatFn();
void*             currentSoundSystem(); // live SoundSystemFMOD instance captured by the update(float) hook

// A non-null target gates only that game-layer wrapper.
void setGateUpdateFloat(bool gate, void* target = nullptr);
// RAII bypass so a manual drive through the detour runs the origin instead of being swallowed.
struct UpdateFloatDriveScope {
    UpdateFloatDriveScope();
    ~UpdateFloatDriveScope();
};

// Originals of the game-layer calls the export defers while it owns the FMOD output (null if the hook is missing).
using OrigEnableFn          = void (*)(void* soundSystem, bool enable);
using OrigSetOutputDeviceFn = void (*)(void* soundSystem, void const* deviceId);
OrigEnableFn          origEnableFn();
OrigSetOutputDeviceFn origSetOutputDeviceFn();

// fmod.dll C API entry points resolved by install().
fmod::CApi const& fmodApi();

} // namespace playback::audio::hooks

// Compiled once by the selected hook backend. Keep the registry and lease protocol identical on both platforms.
#if defined(PLAYBACK_AUDIO_HOOKS_IMPLEMENTATION)
#include "playback/audio/FmodMinimal.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace playback::audio::hooks {
namespace detail {

struct ThreadLeases {
    std::vector<FmodSystemSnapshot> held;
};

// The lease keeps its originating list alive even if reset runs after thread-local destruction.
thread_local std::shared_ptr<ThreadLeases> tlsLeases;
thread_local void*                         tlsUpdatingSoundSystem{};
thread_local unsigned                      driveDepth{};

struct UpdatingSoundSystem {
    void* previous;
    explicit UpdatingSoundSystem(void* wrapper) : previous(std::exchange(tlsUpdatingSoundSystem, wrapper)) {}
    ~UpdatingSoundSystem() { tlsUpdatingSoundSystem = previous; }
};

struct SystemRegistry {
    struct Entry {
        void*    system{};
        uint64_t generation{};
        void*    soundSystem{};
        uint32_t activeLeases{};
        bool     releasing{};
    };

    std::mutex                          mutex;
    std::condition_variable             cv;
    bool                                hooksActive{};
    bool                                gateFloat{};
    void*                               gateTarget{};
    FmodSystemSnapshot                  active{};
    uint64_t                            nextGeneration{};
    std::unordered_map<void*, Entry>    live;
    std::unordered_map<uint64_t, void*> released;

    // All entry access is under mutex. Never retain an entry across a wait or native call.
    Entry* find(void* system, uint64_t generation) noexcept {
        auto const it = live.find(system);
        return it != live.end() && it->second.generation == generation ? &it->second : nullptr;
    }

    uint64_t observe(void* system, void* wrapper) {
        if (!hooksActive || !system) return 0;
        auto& entry = live[system];
        if (!entry.system) entry = {system, ++nextGeneration};
        if (!entry.releasing) {
            if (wrapper) entry.soundSystem = wrapper;
            active = {system, entry.generation};
        }
        return entry.generation;
    }

    bool onInitialized(void* system) {
        if (!hooksActive || !system) return false;
        auto& entry = live[system];
        if (entry.releasing) return false;
        if (entry.system) released.emplace(entry.generation, system);
        entry  = {system, ++nextGeneration};
        active = {system, entry.generation};
        return true;
    }

    SystemLease acquire(void* system, uint64_t generation) noexcept {
        auto* entry = find(system, generation);
        if (!hooksActive || !entry || entry->releasing || entry->activeLeases == UINT32_MAX) return {};
        try {
            if (!tlsLeases) tlsLeases = std::make_shared<ThreadLeases>();
            tlsLeases->held.push_back({system, generation});
        } catch (...) {
            return {};
        }
        ++entry->activeLeases;
        return {system, generation, entry->soundSystem, tlsLeases};
    }

    static uint32_t localLeasesFor(void* system, uint64_t generation) noexcept {
        uint32_t count = 0;
        if (tlsLeases) {
            for (auto const& key : tlsLeases->held) {
                if (key.system == system && key.generation == generation) ++count;
            }
        }
        return count;
    }

    template <class LoadPolicy>
    int release(void* system, int (*original)(void*), LoadPolicy loadPolicy) {
        std::unique_lock lock(mutex);
        if (!system) {
            lock.unlock();
            return original(system);
        }
        auto       it     = live.find(system);
        bool const unseen = it == live.end();
        // Uninstall stops new leases, but tracked systems still need the release barrier while leases drain.
        if (!hooksActive && unseen) {
            lock.unlock();
            return original(system);
        }
        // Also reserve unseen addresses during release so a nested update cannot publish a dying handle.
        if (unseen) it = live.emplace(system, Entry{system, ++nextGeneration}).first;
        if (it->second.releasing) return -1; // A second native release could destroy the object twice.
        it->second.releasing  = true;
        auto const generation = it->second.generation;
        cv.wait(lock, [&] {
            auto const* entry = find(system, generation);
            return !entry || entry->activeLeases <= localLeasesFor(system, generation);
        });
        // Only the generation that reserved this release may call the original.
        if (!find(system, generation)) return -1;
        bool const notify = !unseen && hooksActive;
        lock.unlock();

        auto const policy = notify ? loadPolicy() : nullptr;
        if (policy && policy->onSystemReleaseBegin) policy->onSystemReleaseBegin(system, generation);
        int const  result = original(system);
        bool const ok     = result == fmod::FMOD_OK;

        lock.lock();
        if (auto* entry = find(system, generation)) {
            if (ok || unseen) {
                if (ok && !unseen) released.emplace(generation, system);
                live.erase(system);
                if (active.system == system && active.generation == generation) active = {};
            } else {
                entry->releasing = false;
            }
        }
        lock.unlock();
        cv.notify_all();
        if (policy && policy->onSystemReleaseComplete) policy->onSystemReleaseComplete(system, generation, ok);
        return result;
    }

    bool shouldGateFloat(void* wrapper) const noexcept {
        return gateFloat && !driveDepth && (!gateTarget || gateTarget == wrapper);
    }

    bool
    tryClearOnUninstall(std::unique_lock<std::mutex>& lock, std::chrono::steady_clock::time_point deadline) noexcept {
        hooksActive = false;
        // Keep admitted releases and their lease counts intact across a timed-out teardown.
        if (!cv.wait_until(lock, deadline, [&] {
                return std::ranges::none_of(live, [](auto const& kv) {
                    return kv.second.activeLeases > 0 || kv.second.releasing;
                });
            }))
            return false;
        gateFloat  = false;
        gateTarget = nullptr;
        active     = {};
        live.clear();
        return true;
    }
};

SystemRegistry& systems() noexcept {
    static auto& registry = *new SystemRegistry();
    return registry;
}

} // namespace detail

SystemLease::SystemLease(
    void*                                 system,
    uint64_t                              generation,
    void*                                 soundSystem,
    std::shared_ptr<detail::ThreadLeases> owner
) noexcept
: mSystem(system),
  mGeneration(generation),
  mSoundSystem(soundSystem),
  mOwner(std::move(owner)) {}

SystemLease::SystemLease(SystemLease&& other) noexcept { *this = std::move(other); }

SystemLease& SystemLease::operator=(SystemLease&& other) noexcept {
    if (this != &other) {
        reset();
        mSystem      = std::exchange(other.mSystem, nullptr);
        mGeneration  = std::exchange(other.mGeneration, 0);
        mSoundSystem = std::exchange(other.mSoundSystem, nullptr);
        mOwner       = std::move(other.mOwner);
    }
    return *this;
}

SystemLease::~SystemLease() noexcept { reset(); }

void SystemLease::reset() noexcept {
    if (!mOwner) return;
    auto& registry = detail::systems();
    {
        std::lock_guard lock(registry.mutex);
        auto&           held = mOwner->held;
        auto const      it   = std::find_if(held.begin(), held.end(), [&](auto const& key) {
            return key.system == mSystem && key.generation == mGeneration;
        });
        if (it != held.end()) held.erase(it);
        if (auto* entry = registry.find(mSystem, mGeneration)) {
            --entry->activeLeases;
            if (entry->releasing || (!registry.hooksActive && !entry->activeLeases)) registry.cv.notify_all();
        }
    }
    mOwner.reset();
    mSystem      = nullptr;
    mGeneration  = 0;
    mSoundSystem = nullptr;
}

SystemLease acquireSystemLease(void* system, uint64_t generation) noexcept {
    auto&           registry = detail::systems();
    std::lock_guard lock(registry.mutex);
    return registry.acquire(system, generation);
}

SystemLease acquireCurrentSystemLease() noexcept {
    auto&           registry = detail::systems();
    std::lock_guard lock(registry.mutex);
    return registry.acquire(registry.active.system, registry.active.generation);
}

SystemStatus systemStatus(void* system, uint64_t generation) noexcept {
    auto&           registry = detail::systems();
    std::lock_guard lock(registry.mutex);
    if (auto const* entry = registry.find(system, generation)) {
        return entry->releasing ? SystemStatus::Releasing : SystemStatus::Live;
    }
    auto const it = registry.released.find(generation);
    if (it != registry.released.end() && it->second == system) return SystemStatus::ConfirmedReleased;
    return SystemStatus::Unhooked;
}

bool isSystemLive(void* system, uint64_t generation) noexcept {
    return systemStatus(system, generation) == SystemStatus::Live;
}

bool hasConfirmedSystemRelease(void* system, uint64_t generation) noexcept {
    return systemStatus(system, generation) == SystemStatus::ConfirmedReleased;
}

FmodSystemSnapshot currentSystemSnapshot() noexcept {
    auto&           registry = detail::systems();
    std::lock_guard lock(registry.mutex);
    auto const*     entry = registry.find(registry.active.system, registry.active.generation);
    return entry && !entry->releasing ? registry.active : FmodSystemSnapshot{};
}

void* currentSystem() { return currentSystemSnapshot().system; }

void* soundSystemFor(void* system, uint64_t generation) noexcept {
    auto&           registry = detail::systems();
    std::lock_guard lock(registry.mutex);
    auto const*     entry = registry.find(system, generation);
    return entry ? entry->soundSystem : nullptr;
}

void* currentSoundSystem() {
    auto&           registry = detail::systems();
    std::lock_guard lock(registry.mutex);
    auto const*     entry = registry.find(registry.active.system, registry.active.generation);
    return entry && !entry->releasing ? entry->soundSystem : nullptr;
}

void setGateUpdateFloat(bool gate, void* target) {
    auto&           registry = detail::systems();
    std::lock_guard lock(registry.mutex);
    registry.gateFloat  = gate;
    registry.gateTarget = gate ? target : nullptr;
}

UpdateFloatDriveScope::UpdateFloatDriveScope() { ++detail::driveDepth; }
UpdateFloatDriveScope::~UpdateFloatDriveScope() { --detail::driveDepth; }

} // namespace playback::audio::hooks
#endif
