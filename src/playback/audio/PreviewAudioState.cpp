#include "playback/audio/PreviewAudio.h"

#include "playback/exporting/ExportActivity.h"
#include "playback/ports/GameAudioGainStage.h"
#include "playback/ports/PlatformHost.h"

#include <algorithm>
#include <atomic>
#include <cmath>

namespace playback::audio::preview {

namespace {

std::atomic_bool   gMuted{false};
std::atomic_bool   gClipMuted{false};
std::atomic<float> gVolume{1.0f};
std::atomic_bool   gSilentWhilePaused{true};
std::atomic_bool   gDropNewSounds{false};
std::atomic_bool   gGainUnavailable{false};

void checkGainResult(bool applied) {
    if (applied) {
        gGainUnavailable.store(false, std::memory_order_relaxed);
    } else if (!gGainUnavailable.exchange(true, std::memory_order_relaxed)) {
        ports::logMessage(
            ports::LogLevel::Warn,
            "Preview audio: game gain stage unavailable; gain changes not applied"
        );
    }
}

} // namespace

void setMuted(bool muted) { gMuted.store(muted, std::memory_order_relaxed); }

bool isMuted() { return gMuted.load(std::memory_order_relaxed); }

void setClipMuted(bool muted) { gClipMuted.store(muted, std::memory_order_relaxed); }

bool isClipMuted() { return gClipMuted.load(std::memory_order_relaxed); }

void setVolume(float volume) {
    float const clamped = std::isfinite(volume) ? std::clamp(volume, 0.0f, 1.0f) : 1.0f;
    gVolume.store(clamped, std::memory_order_relaxed);
}

float volume() { return gVolume.load(std::memory_order_relaxed); }

void setSilentWhilePaused(bool silent) { gSilentWhilePaused.store(silent, std::memory_order_relaxed); }

bool isSilentWhilePaused() { return gSilentWhilePaused.load(std::memory_order_relaxed); }

bool shouldDropNewSounds() {
    return gDropNewSounds.load(std::memory_order_relaxed) && !exporting::isExportActivityActive();
}

void setShouldDropNewSounds(bool drop) { gDropNewSounds.store(drop, std::memory_order_relaxed); }

void resetPlaybackState() {
    gClipMuted.store(false, std::memory_order_relaxed);
    gDropNewSounds.store(false, std::memory_order_relaxed);
}

void resetState() {
    gMuted.store(false, std::memory_order_relaxed);
    gClipMuted.store(false, std::memory_order_relaxed);
    gVolume.store(1.0f, std::memory_order_relaxed);
    gSilentWhilePaused.store(true, std::memory_order_relaxed);
    gDropNewSounds.store(false, std::memory_order_relaxed);
}

void update(bool replayActive, bool replayPaused, bool replaySeeking, bool exporting) {
    bool const previewing = replayActive && !exporting;
    bool const dropping   = previewing && (replayPaused || replaySeeking) && isSilentWhilePaused();
    setShouldDropNewSounds(dropping);
    bool const  muted = isMuted() || isClipMuted();
    float const gain  = !previewing ? 1.0f : muted ? 0.0f : volume();
    checkGainResult(ports::applyGameAudioGain(gain, !exporting));
}

[[nodiscard]] bool reset() {
    if (auto* stage = ports::tryGameAudioGainStage(); stage && !stage->reset()) {
        ports::logWarn("Preview audio: gain stage reset incomplete; retry before teardown");
        return false;
    }
    resetPlaybackState();
    checkGainResult(true);
    return true;
}

} // namespace playback::audio::preview
