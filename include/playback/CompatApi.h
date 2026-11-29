#ifndef PLAYBACK_COMPAT_API_H
#define PLAYBACK_COMPAT_API_H

#ifdef __cplusplus
#include <cstdint>
#else
#include <stdbool.h>
#include <stdint.h>
#endif

#if defined(_WIN32)
#ifdef PLAYBACK_COMPAT_API_EXPORTS
#define PLAYBACK_COMPAT_API __declspec(dllexport)
#else
#define PLAYBACK_COMPAT_API
#endif
#else
#ifdef PLAYBACK_COMPAT_API_EXPORTS
#define PLAYBACK_COMPAT_API __attribute__((visibility("default")))
#else
#define PLAYBACK_COMPAT_API
#endif
#endif

#define PLAYBACK_COMPAT_API_VERSION 1u

#ifdef __cplusplus
extern "C" {
#endif

typedef struct PlaybackCompatState {
    uint32_t structSize;
    uint32_t apiVersion;
    uint8_t  isRecording;
    uint8_t  isRecordingPaused;
    uint8_t  isReplayActive;
    uint8_t  isReplayPaused;
    uint8_t  isExporting;
    uint8_t  isPreviewing;
    uint8_t  isFirstPersonFollow;
    uint8_t  isThirdPersonFollow;
    uint8_t  isFreecam;
    uint8_t  shouldShowModHud;
    uint8_t  isHideHudActive;
    uint8_t  hasReplayPartial;
    uint8_t  reserved0[4];
    int32_t  currentTick;
    int32_t  totalTicks;
    float    replaySpeed;
    float    replayPartial;
    double   replayTimeSeconds;
    int64_t  followedActorRuntimeId;
    int64_t  recordedPlayerRuntimeId;
    uint64_t seekGeneration;
    int64_t  replayClockTick;
} PlaybackCompatState;

PLAYBACK_COMPAT_API uint32_t playback_get_compat_api_version(void);
PLAYBACK_COMPAT_API bool     playback_get_compat_state(PlaybackCompatState* outState);

#ifdef __cplusplus
}
#endif

#if defined(__cplusplus) && defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

namespace playback::compat {

inline bool queryState(PlaybackCompatState& out) noexcept {
    out               = PlaybackCompatState{};
    out.structSize    = static_cast<uint32_t>(sizeof(PlaybackCompatState));
    HMODULE const mod = ::GetModuleHandleW(L"playback.dll");
    if (!mod) return false;
    using GetCompatStateFn = bool (*)(PlaybackCompatState*);
    auto const fn          = reinterpret_cast<GetCompatStateFn>(::GetProcAddress(mod, "playback_get_compat_state"));
    if (!fn) return false;
    return fn(&out);
}

} // namespace playback::compat
#elif defined(__cplusplus) && (defined(__ANDROID__) || defined(__linux__))
#include <dlfcn.h>

namespace playback::compat {

inline bool queryState(PlaybackCompatState& out) noexcept {
    out                = PlaybackCompatState{};
    out.structSize     = static_cast<uint32_t>(sizeof(PlaybackCompatState));
    void* const handle = ::dlopen("libplayback.so", RTLD_NOLOAD | RTLD_LAZY);
    if (!handle) return false;
    using GetCompatApiVersionFn = uint32_t (*)(void);
    using GetCompatStateFn      = bool (*)(PlaybackCompatState*);
    auto const versionFn =
        reinterpret_cast<GetCompatApiVersionFn>(::dlsym(handle, "playback_get_compat_api_version"));
    auto const stateFn = reinterpret_cast<GetCompatStateFn>(::dlsym(handle, "playback_get_compat_state"));
    bool const ok      = versionFn && stateFn && versionFn() == PLAYBACK_COMPAT_API_VERSION && stateFn(&out);
    ::dlclose(handle);
    return ok;
}

} // namespace playback::compat
#endif

#endif // PLAYBACK_COMPAT_API_H
