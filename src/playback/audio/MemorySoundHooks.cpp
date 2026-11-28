#include "MemorySoundHooks.h"

#include "playback/Playback.h"
#include "playback/record/Recorder.h"

#include "ll/api/memory/Hook.h"

#include "mc/client/sound/SoundEngine.h"
#include "mc/deps/core/file/Path.h"

#include <cstddef>
#include <cstdint>

namespace playback::audio {

namespace {

constexpr uint64 MaxMemorySoundBytes = 16ull * 1024ull * 1024ull;

thread_local bool gReplayingMemorySound = false;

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

} // namespace

MemorySoundReplayScope::MemorySoundReplayScope() : mPrevious(gReplayingMemorySound) { gReplayingMemorySound = true; }

MemorySoundReplayScope::~MemorySoundReplayScope() { gReplayingMemorySound = mPrevious; }

bool hookMemorySounds(bool enable) {
    static bool installed = false;
    if (enable) {
        if (installed) return true;
        installed = SoundEnginePlayFromMemoryHook::hook() == 0;
        return installed;
    }
    if (!installed) return true;
    if (!SoundEnginePlayFromMemoryHook::unhook()) {
        Playback::getInstance().getSelf().getLogger().warn("Unable to remove SoundEngine::playFromMemory hook");
        return false;
    }
    installed = false;
    return true;
}

} // namespace playback::audio
