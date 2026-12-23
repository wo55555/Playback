#include "playback/audio/PreviewAudio.h"

#include "playback/exporting/ExportActivity.h"
#include "playback/game/PlatformHost.h"
#include "playback/utils/Log.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>

namespace playback::audio::preview {

namespace {

std::atomic_bool   gMuted{false};
std::atomic_bool   gClipMuted{false};
std::atomic<float> gVolume{1.0f};
std::atomic_bool   gSilentWhilePaused{true};
std::atomic_bool   gDropNewSounds{false};
std::atomic_bool   gGainUnavailable{false};
using Clock = std::chrono::steady_clock;
std::atomic<Clock::time_point> gReleaseAt{Clock::time_point::min()};

void checkGainResult(bool applied) {
    if (applied) {
        gGainUnavailable.store(false, std::memory_order_relaxed);
    } else if (!gGainUnavailable.exchange(true, std::memory_order_relaxed)) {
        log::warn(game::activeContext(), "Preview audio: game gain stage unavailable; gain changes not applied");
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
    gReleaseAt.store(Clock::time_point::min());
    gClipMuted.store(false, std::memory_order_relaxed);
    gDropNewSounds.store(false, std::memory_order_relaxed);
}

void resetState() {
    resetPlaybackState();
    gMuted.store(false, std::memory_order_relaxed);
    gVolume.store(1.0f, std::memory_order_relaxed);
    gSilentWhilePaused.store(true, std::memory_order_relaxed);
}

void update(bool replayActive, bool replayPaused, bool replaySeeking, bool exporting) {
    bool const previewing = replayActive && !exporting;
    bool const dropping   = previewing && (replayPaused || replaySeeking) && isSilentWhilePaused();
    setShouldDropNewSounds(dropping);
    float const gain = isMuted() || isClipMuted() ? 0.0f : volume();
    std::optional<float> target;
    if (previewing && gain < 1.0f) {
        target = gain;
    } else if (previewing) {
        // Allow a mixer block and the 500-frame return to unity before detaching.
        auto const now = Clock::now();
        auto releaseAt = gReleaseAt.load();
        if (releaseAt == Clock::time_point::max()) {
            releaseAt = now + std::chrono::milliseconds(50);
            gReleaseAt.store(releaseAt);
        }
        if (now < releaseAt) target = 1.0f;
    }
    bool const applied = game::isOk(game::host(game::activeContext()).audio().setMasterGain(target));
    if (!target) gReleaseAt.store(Clock::time_point::min());
    else if (applied && *target < 1.0f) gReleaseAt.store(Clock::time_point::max());
    checkGainResult(applied);
}

[[nodiscard]] bool reset() {
    resetPlaybackState();
    if (!game::isOk(game::host(game::activeContext()).audio().setMasterGain(std::nullopt))) {
        log::warn(game::activeContext(), "Preview audio: gain stage reset incomplete; retry before teardown");
        return false;
    }
    checkGainResult(true);
    return true;
}

} // namespace playback::audio::preview
