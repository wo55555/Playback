#include "playback/game/variants/audio/AudioHooksVariant.h"

#include "playback/game/variants/audio/FmodFallbackCommon.h"
#include "playback/game/variants/audio/MemorySoundHookCommon.h"

namespace playback::game::variants {

SoundSystemFmodTargets resolveSoundSystemFmodTargets() {
    return detail::resolveSoundSystemFmodTargetsFallback();
}

void setSkipStreamPauseWaitCallback(SkipStreamPauseWaitCallback callback) noexcept {
    detail::setSkipStreamPauseWaitCallbackFallback(callback);
}

bool installStreamPauseHook(void* target) { return detail::installStreamPauseHookFallback(target); }

void uninstallStreamPauseHook() { detail::uninstallStreamPauseHookFallback(); }

void setMemorySoundRecordCallback(MemorySoundRecordCallback callback) noexcept {
    detail::setMemorySoundRecordCallbackDirect(callback);
}

bool hookMemorySoundVariant(bool enable) { return detail::hookMemorySoundDirect(enable); }

uint64_t playMemorySoundVariant(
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
    return detail::playMemorySoundDirect(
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

} // namespace playback::game::variants
