#include "playback/game/variants/audio/AudioHooksVariant.h"

#include "playback/game/variants/audio/MemorySoundHookCommon.h"
#include "playback/ports/PlatformHost.h"

#include "ll/api/memory/Hook.h"
#include "mc/deps/audio/fmod/SoundSystemFMOD.h"

#include <atomic>
#include <cstdint>

namespace playback::game::variants {

namespace {

using StreamPauseFn = void (*)(void* soundSystem, uint64_t key);

std::atomic<SkipStreamPauseWaitCallback> gSkipStreamPauseWait{nullptr};
void*                                    gStreamPauseTarget{};
ll::memory::FuncPtr                      gStreamPauseOriginal{};
bool                                     gStreamPauseInstalled{};

void streamPauseDetour(void* soundSystem, uint64_t key) {
    auto const cb = gSkipStreamPauseWait.load(std::memory_order_acquire);
    if (cb && cb()) return;
    reinterpret_cast<StreamPauseFn>(gStreamPauseOriginal)(soundSystem, key);
}

} // namespace

SoundSystemFmodTargets resolveSoundSystemFmodTargets() {
    return SoundSystemFmodTargets{
        ll::memory::resolveIdentifier(&SoundSystemFMOD::$update),
        ll::memory::resolveIdentifier(&SoundSystemFMOD::$enable),
        ll::memory::resolveIdentifier(&SoundSystemFMOD::$setOutputDevice),
        ll::memory::resolveIdentifier(&SoundSystemFMOD::$pauseRawUISoundStream),
    };
}

void setSkipStreamPauseWaitCallback(SkipStreamPauseWaitCallback callback) noexcept {
    gSkipStreamPauseWait.store(callback, std::memory_order_release);
}

bool installStreamPauseHook(void* target) {
    if (gStreamPauseInstalled) return true;
    if (!target) {
        ports::logWarn("Export audio hooks: {} not found", "stream pause");
        return false;
    }
    if (ll::memory::hook(
            target,
            ll::memory::toFuncPtr(&streamPauseDetour),
            &gStreamPauseOriginal,
            ll::memory::HookPriority::Normal
        )
        != 0) {
        ports::logWarn("Export audio hooks: unable to hook {}", "stream pause");
        return false;
    }
    gStreamPauseTarget    = target;
    gStreamPauseInstalled = true;
    return true;
}

void uninstallStreamPauseHook() {
    if (gStreamPauseInstalled
        && ll::memory::unhook(gStreamPauseTarget, ll::memory::toFuncPtr(&streamPauseDetour))) {
        gStreamPauseInstalled = false;
    }
}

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
