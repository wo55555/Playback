#include "playback/audio/MemorySoundHooks.h"

#include "playback/game/variants/audio/AudioHooksVariant.h"
#include "playback/record/Recorder.h"

#include "mc/deps/core/file/Path.h"

#include <cstddef>
#include <cstdint>

namespace playback::audio {

namespace {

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
    auto& recorder = record::Recorder::getInstance();
    if (!recorder.isActive() || recorder.isPaused()) return;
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

} // namespace

MemorySoundReplayScope::MemorySoundReplayScope() : mPrevious(gReplayingMemorySound) { gReplayingMemorySound = true; }

MemorySoundReplayScope::~MemorySoundReplayScope() { gReplayingMemorySound = mPrevious; }

bool hookMemorySounds(bool enable) {
    if (enable) {
        game::variants::setMemorySoundRecordCallback(&recordMemorySoundIfActive);
    }
    bool const ok = game::variants::hookMemorySoundVariant(enable);
    if ((!enable && ok) || (enable && !ok)) {
        game::variants::setMemorySoundRecordCallback(nullptr);
    }
    return ok;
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
    return game::variants::playMemorySoundVariant(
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
