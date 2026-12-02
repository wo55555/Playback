#pragma once

#include <cstdint>

class SoundEngine;

namespace Core {
class Path;
}

namespace playback::game::variants {

struct SoundSystemFmodTargets {
    void* updateFloat{};
    void* enable{};
    void* setOutputDevice{};
    void* streamPause{};
};

using SkipStreamPauseWaitCallback = bool (*)();

[[nodiscard]] SoundSystemFmodTargets resolveSoundSystemFmodTargets();

void setSkipStreamPauseWaitCallback(SkipStreamPauseWaitCallback callback) noexcept;

[[nodiscard]] bool installStreamPauseHook(void* target);

void uninstallStreamPauseHook();

using MemorySoundRecordCallback = void (*)(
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

void setMemorySoundRecordCallback(MemorySoundRecordCallback callback) noexcept;

[[nodiscard]] bool hookMemorySoundVariant(bool enable);

[[nodiscard]] uint64_t playMemorySoundVariant(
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
);

} // namespace playback::game::variants
