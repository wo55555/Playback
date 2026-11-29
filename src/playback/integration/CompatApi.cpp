#define PLAYBACK_COMPAT_API_EXPORTS 1
#include "playback/CompatApi.h"

#include "playback/exporting/ExportActivity.h"
#include "playback/integration/CompatClock.h"
#include "playback/record/Recorder.h"
#include "playback/visuals/ReplayHudVisibility.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>

namespace playback::integration {

namespace {

std::mutex            gClockWriteMutex;
std::atomic<uint64_t> gClockSeq{0};
std::atomic<bool>     gClockHeld{false};
std::atomic<uint64_t> gSeekGeneration{0};
std::atomic<int64_t>  gClockTick{0};
// High 32 bits store hasReplayPartial (0 or 1); low 32 bits store IEEE-754 float bits of replayPartial.
std::atomic<uint64_t> gPartialPacked{0};

std::mutex            gSessionWriteMutex;
std::atomic<uint64_t> gSessionSeq{0};
std::atomic<bool>     gSessionReplayActive{false};
std::atomic<bool>     gSessionPreviewing{false};
std::atomic<bool>     gSessionPaused{false};
std::atomic<bool>     gSessionFirstPersonFollow{false};
std::atomic<bool>     gSessionThirdPersonFollow{false};
std::atomic<bool>     gSessionFirstPersonModHudVisible{false};
std::atomic<bool>     gSessionWholeHudHidden{false};
std::atomic<int32_t>  gSessionCurrentTick{0};
std::atomic<int32_t>  gSessionTotalTicks{0};
std::atomic<double>   gSessionPlaybackSpeed{0.0};
std::atomic<double>   gSessionReplayTimeSeconds{0.0};
std::atomic<uint64_t> gSessionRecordedPlayerRuntimeId{0};
std::atomic<uint64_t> gSessionFollowedActorRuntimeId{0};

template <class Fn>
void writeSeqlockTuple(std::mutex& writeMutex, std::atomic<uint64_t>& seqCounter, Fn&& fn) noexcept {
    std::lock_guard lock(writeMutex);
    uint64_t const  seq = seqCounter.load(std::memory_order_relaxed);
    seqCounter.store(seq + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    fn();
    seqCounter.store(seq + 2, std::memory_order_release);
}

template <class Fn>
void readSeqlockTuple(std::atomic<uint64_t> const& seqCounter, Fn&& fn) noexcept {
    for (;;) {
        uint64_t const seq1 = seqCounter.load(std::memory_order_acquire);
        if ((seq1 & 1ULL) != 0) continue;
        fn();
        std::atomic_thread_fence(std::memory_order_acquire);
        uint64_t const seq2 = seqCounter.load(std::memory_order_relaxed);
        if (seq1 == seq2) break;
    }
}

uint64_t packPartial(std::optional<float> partial) noexcept {
    if (!partial.has_value()) return 0;
    uint32_t bits = 0;
    std::memcpy(&bits, &*partial, sizeof(bits));
    return (1ULL << 32) | static_cast<uint64_t>(bits);
}

void unpackPartial(uint64_t packed, uint8_t& outHasPartial, float& outPartial) noexcept {
    outHasPartial = (packed >> 32) != 0 ? 1 : 0;
    if (!outHasPartial) {
        outPartial = 0.0f;
        return;
    }
    uint32_t const bits = static_cast<uint32_t>(packed & 0xFFFFFFFFULL);
    std::memcpy(&outPartial, &bits, sizeof(outPartial));
}

} // namespace

void setCompatReplayClock(int64_t tick, bool jumped) noexcept {
    writeSeqlockTuple(gClockWriteMutex, gClockSeq, [&] {
        gClockTick.store(tick, std::memory_order_relaxed);
        bool const wasHeld = gClockHeld.load(std::memory_order_relaxed);
        if (jumped || !wasHeld) {
            gSeekGeneration.store(gSeekGeneration.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        }
        gClockHeld.store(true, std::memory_order_release);
    });
}

void setCompatReplayPartial(std::optional<float> partial) noexcept {
    if (!gClockHeld.load(std::memory_order_acquire)) return;
    writeSeqlockTuple(gClockWriteMutex, gClockSeq, [&] {
        if (!gClockHeld.load(std::memory_order_relaxed)) return;
        gPartialPacked.store(packPartial(partial), std::memory_order_relaxed);
    });
}

void clearCompatReplayClock() noexcept {
    if (!gClockHeld.load(std::memory_order_acquire)) return;
    writeSeqlockTuple(gClockWriteMutex, gClockSeq, [&] {
        if (!gClockHeld.load(std::memory_order_relaxed)) return;
        gClockHeld.store(false, std::memory_order_release);
        gPartialPacked.store(0, std::memory_order_relaxed);
        gClockTick.store(0, std::memory_order_relaxed);
        gSeekGeneration.store(gSeekGeneration.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    });
}

void publishCompatSessionSnapshot(CompatSessionSnapshot const& snapshot) noexcept {
    writeSeqlockTuple(gSessionWriteMutex, gSessionSeq, [&] {
        gSessionReplayActive.store(snapshot.replayActive, std::memory_order_relaxed);
        gSessionPreviewing.store(snapshot.previewing, std::memory_order_relaxed);
        gSessionPaused.store(snapshot.paused, std::memory_order_relaxed);
        gSessionFirstPersonFollow.store(snapshot.firstPersonFollow, std::memory_order_relaxed);
        gSessionThirdPersonFollow.store(snapshot.thirdPersonFollow, std::memory_order_relaxed);
        gSessionFirstPersonModHudVisible.store(snapshot.firstPersonModHudVisible, std::memory_order_relaxed);
        gSessionWholeHudHidden.store(snapshot.wholeHudHidden, std::memory_order_relaxed);
        gSessionCurrentTick.store(snapshot.currentTick, std::memory_order_relaxed);
        gSessionTotalTicks.store(snapshot.totalTicks, std::memory_order_relaxed);
        gSessionPlaybackSpeed.store(snapshot.playbackSpeed, std::memory_order_relaxed);
        gSessionReplayTimeSeconds.store(snapshot.replayTimeSeconds, std::memory_order_relaxed);
        gSessionRecordedPlayerRuntimeId.store(snapshot.recordedPlayerRuntimeId, std::memory_order_relaxed);
        gSessionFollowedActorRuntimeId.store(snapshot.followedActorRuntimeId, std::memory_order_relaxed);
    });
}

void clearCompatSessionSnapshot() noexcept {
    publishCompatSessionSnapshot(CompatSessionSnapshot{});
}

} // namespace playback::integration

extern "C" {

PLAYBACK_COMPAT_API uint32_t playback_get_compat_api_version(void) { return PLAYBACK_COMPAT_API_VERSION; }

PLAYBACK_COMPAT_API bool playback_get_compat_state(PlaybackCompatState* outState) {
    if (!outState) return false;

    size_t const requestedSize =
        outState->structSize ? static_cast<size_t>(outState->structSize) : sizeof(PlaybackCompatState);
    if (requestedSize < offsetof(PlaybackCompatState, isRecording)) return false;
    size_t const copySize = std::min(sizeof(PlaybackCompatState), requestedSize);

    auto const& recorder = playback::record::Recorder::getInstance();

    uint64_t seekGen       = 0;
    int64_t  clockTick     = 0;
    bool     clockHeld     = false;
    uint64_t partialPacked = 0;
    playback::integration::readSeqlockTuple(playback::integration::gClockSeq, [&] {
        clockHeld     = playback::integration::gClockHeld.load(std::memory_order_relaxed);
        clockTick     = playback::integration::gClockTick.load(std::memory_order_relaxed);
        partialPacked = playback::integration::gPartialPacked.load(std::memory_order_relaxed);
        seekGen       = playback::integration::gSeekGeneration.load(std::memory_order_relaxed);
    });

    playback::integration::CompatSessionSnapshot snapshot{};
    playback::integration::readSeqlockTuple(playback::integration::gSessionSeq, [&] {
        snapshot.replayActive = playback::integration::gSessionReplayActive.load(std::memory_order_relaxed);
        snapshot.previewing   = playback::integration::gSessionPreviewing.load(std::memory_order_relaxed);
        snapshot.paused       = playback::integration::gSessionPaused.load(std::memory_order_relaxed);
        snapshot.firstPersonFollow =
            playback::integration::gSessionFirstPersonFollow.load(std::memory_order_relaxed);
        snapshot.thirdPersonFollow =
            playback::integration::gSessionThirdPersonFollow.load(std::memory_order_relaxed);
        snapshot.firstPersonModHudVisible =
            playback::integration::gSessionFirstPersonModHudVisible.load(std::memory_order_relaxed);
        snapshot.wholeHudHidden = playback::integration::gSessionWholeHudHidden.load(std::memory_order_relaxed);
        snapshot.currentTick    = playback::integration::gSessionCurrentTick.load(std::memory_order_relaxed);
        snapshot.totalTicks     = playback::integration::gSessionTotalTicks.load(std::memory_order_relaxed);
        snapshot.playbackSpeed  = playback::integration::gSessionPlaybackSpeed.load(std::memory_order_relaxed);
        snapshot.replayTimeSeconds =
            playback::integration::gSessionReplayTimeSeconds.load(std::memory_order_relaxed);
        snapshot.recordedPlayerRuntimeId =
            playback::integration::gSessionRecordedPlayerRuntimeId.load(std::memory_order_relaxed);
        snapshot.followedActorRuntimeId =
            playback::integration::gSessionFollowedActorRuntimeId.load(std::memory_order_relaxed);
    });

    bool const replayActive      = snapshot.replayActive;
    bool const firstPersonFollow = replayActive && snapshot.firstPersonFollow;
    bool const thirdPersonFollow = replayActive && snapshot.thirdPersonFollow;

    PlaybackCompatState state{};
    state.structSize          = static_cast<uint32_t>(copySize);
    state.apiVersion          = PLAYBACK_COMPAT_API_VERSION;
    state.isRecording         = recorder.isActive() ? 1 : 0;
    state.isRecordingPaused   = recorder.isPaused() ? 1 : 0;
    state.isReplayActive      = replayActive ? 1 : 0;
    state.isReplayPaused      = (replayActive && snapshot.paused) ? 1 : 0;
    state.isExporting         = playback::exporting::isExportActivityActive() ? 1 : 0;
    state.isPreviewing        = (replayActive && snapshot.previewing) ? 1 : 0;
    state.isFirstPersonFollow = firstPersonFollow ? 1 : 0;
    state.isThirdPersonFollow = thirdPersonFollow ? 1 : 0;
    state.isFreecam           = (replayActive && !firstPersonFollow && !thirdPersonFollow) ? 1 : 0;
    // Outside a replay or export context, Playback does not hide third-party mod HUDs.
    state.shouldShowModHud =
        (!playback::visuals::isReplayHudContextActive() || (replayActive && snapshot.firstPersonModHudVisible))
            ? 1
            : 0;
    state.isHideHudActive         = (replayActive && snapshot.wholeHudHidden) ? 1 : 0;
    state.currentTick             = replayActive ? snapshot.currentTick : 0;
    state.totalTicks              = replayActive ? snapshot.totalTicks : 0;
    state.replaySpeed             = replayActive ? static_cast<float>(snapshot.playbackSpeed) : 0.0f;
    state.replayTimeSeconds       = replayActive ? snapshot.replayTimeSeconds : 0.0;
    state.followedActorRuntimeId  = replayActive ? static_cast<int64_t>(snapshot.followedActorRuntimeId) : 0;
    state.recordedPlayerRuntimeId = replayActive ? static_cast<int64_t>(snapshot.recordedPlayerRuntimeId) : 0;
    state.seekGeneration          = seekGen;
    if (replayActive && clockHeld) {
        playback::integration::unpackPartial(partialPacked, state.hasReplayPartial, state.replayPartial);
        state.replayClockTick = clockTick;
    }

    std::memcpy(outState, &state, copySize);
    return true;
}

} // extern "C"
