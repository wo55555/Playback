#pragma once

#include "playback/game/variants/audio/AudioHooksVariant.h"
#include "playback/ports/PlatformHost.h"

#include "ll/api/memory/Hook.h"
#include "mc/client/sound/SoundEngine.h"
#include "mc/deps/core/file/Path.h"

#include <atomic>
#include <cstdint>

namespace playback::game::variants::detail {

inline std::atomic<MemorySoundRecordCallback> gMemorySoundRecordCallbackDirect{nullptr};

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
    if (auto const cb = gMemorySoundRecordCallbackDirect.load(std::memory_order_acquire)) {
        cb(soundName,
           data,
           static_cast<uint64_t>(dataSize),
           is3D,
           minDistance,
           maxDistance,
           volume,
           pitch,
           useLegacyMaxDistance,
           isTTS);
    }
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

inline void setMemorySoundRecordCallbackDirect(MemorySoundRecordCallback callback) noexcept {
    gMemorySoundRecordCallbackDirect.store(callback, std::memory_order_release);
}

inline bool hookMemorySoundDirect(bool enable) {
    static bool installed = false;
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
}

inline uint64_t playMemorySoundDirect(
    ::SoundEngine&      soundEngine,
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
}

} // namespace playback::game::variants::detail
