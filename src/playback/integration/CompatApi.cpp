#define PLAYBACK_COMPAT_API_EXPORTS 1
#include "playback/CompatApi.h"

#include "playback/exporting/ExportActivity.h"
#include "playback/integration/CompatClock.h"
#include "playback/record/Recorder.h"
#include "playback/replay/ReplaySession.h"
#include "playback/visuals/ReplayHudHooks.h"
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

template <class Fn>
void writeClockTuple(Fn&& fn) noexcept {
    std::lock_guard lock(gClockWriteMutex);
    uint64_t const  seq = gClockSeq.load(std::memory_order_relaxed);
    gClockSeq.store(seq + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    fn();
    gClockSeq.store(seq + 2, std::memory_order_release);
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
    writeClockTuple([&] {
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
    writeClockTuple([&] {
        if (!gClockHeld.load(std::memory_order_relaxed)) return;
        gPartialPacked.store(packPartial(partial), std::memory_order_relaxed);
    });
}

void clearCompatReplayClock() noexcept {
    if (!gClockHeld.load(std::memory_order_acquire)) return;
    writeClockTuple([&] {
        if (!gClockHeld.load(std::memory_order_relaxed)) return;
        gClockHeld.store(false, std::memory_order_release);
        gPartialPacked.store(0, std::memory_order_relaxed);
        gClockTick.store(0, std::memory_order_relaxed);
        gSeekGeneration.store(gSeekGeneration.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    });
}

} // namespace playback::integration

extern "C" {

__declspec(dllexport) uint32_t playback_get_compat_api_version(void) { return PLAYBACK_COMPAT_API_VERSION; }

__declspec(dllexport) bool playback_get_compat_state(PlaybackCompatState* outState) {
    if (!outState) return false;

    size_t const requestedSize =
        outState->structSize ? static_cast<size_t>(outState->structSize) : sizeof(PlaybackCompatState);
    if (requestedSize < offsetof(PlaybackCompatState, isRecording)) return false;
    size_t const copySize = std::min(sizeof(PlaybackCompatState), requestedSize);

    auto const& recorder = playback::record::Recorder::getInstance();
    auto const& replay   = playback::replay::ReplaySession::getInstance();

    bool const replayActive      = replay.isActive();
    bool const firstPersonFollow = replayActive && replay.isFirstPersonFollowView();
    bool const thirdPersonFollow = replayActive && replay.isThirdPersonFollowView();

    uint64_t seekGen       = 0;
    int64_t  clockTick     = 0;
    bool     clockHeld     = false;
    uint64_t partialPacked = 0;
    for (;;) {
        uint64_t const seq1 = playback::integration::gClockSeq.load(std::memory_order_acquire);
        if ((seq1 & 1ULL) != 0) continue;
        clockHeld     = playback::integration::gClockHeld.load(std::memory_order_relaxed);
        clockTick     = playback::integration::gClockTick.load(std::memory_order_relaxed);
        partialPacked = playback::integration::gPartialPacked.load(std::memory_order_relaxed);
        seekGen       = playback::integration::gSeekGeneration.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        uint64_t const seq2 = playback::integration::gClockSeq.load(std::memory_order_relaxed);
        if (seq1 == seq2) break;
    }

    PlaybackCompatState state{};
    state.structSize          = static_cast<uint32_t>(copySize);
    state.apiVersion          = PLAYBACK_COMPAT_API_VERSION;
    state.isRecording         = recorder.isActive() ? 1 : 0;
    state.isRecordingPaused   = recorder.isPaused() ? 1 : 0;
    state.isReplayActive      = replayActive ? 1 : 0;
    state.isReplayPaused      = (replayActive && replay.isPaused()) ? 1 : 0;
    state.isExporting         = playback::exporting::isExportActivityActive() ? 1 : 0;
    state.isPreviewing        = (replayActive && replay.isPreviewing()) ? 1 : 0;
    state.isFirstPersonFollow = firstPersonFollow ? 1 : 0;
    state.isThirdPersonFollow = thirdPersonFollow ? 1 : 0;
    state.isFreecam           = (replayActive && !firstPersonFollow && !thirdPersonFollow) ? 1 : 0;
    // Outside a replay or export context, Playback does not hide third-party mod HUDs.
    state.shouldShowModHud =
        (!playback::visuals::isReplayHudContextActive() || playback::visuals::shouldShowFirstPersonModHud()) ? 1 : 0;
    state.isHideHudActive         = playback::visuals::isWholeHudHiddenNow() ? 1 : 0;
    state.currentTick             = replayActive ? static_cast<int32_t>(replay.getCurrentTick()) : 0;
    state.totalTicks              = replayActive ? static_cast<int32_t>(replay.getTotalTicks()) : 0;
    state.replaySpeed             = replayActive ? replay.effectivePlaybackSpeed() : 0.0f;
    state.replayTimeSeconds       = replayActive ? replay.getCompatReplayTimeSeconds() : 0.0;
    state.followedActorRuntimeId  = replayActive ? replay.getFollowedActorRuntimeId() : 0;
    state.recordedPlayerRuntimeId = replayActive ? replay.getRecordedPlayerRuntimeId() : 0;
    state.seekGeneration          = seekGen;
    if (replayActive && clockHeld) {
        playback::integration::unpackPartial(partialPacked, state.hasReplayPartial, state.replayPartial);
        state.replayClockTick = clockTick;
    }

    std::memcpy(outState, &state, copySize);
    return true;
}

} // extern "C"
