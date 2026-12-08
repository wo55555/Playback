#define PLAYBACK_API_EXPORTS 1
#include "playback/CompatApi.h"

#include "playback/exporting/ExportActivity.h"
#include "playback/integration/CompatClock.h"
#include "playback/integration/ModDataRegistry.h"
#include "playback/visuals/ReplayHudVisibility.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <span>

namespace playback::integration {

namespace {

std::atomic<ICompatRecorderSource*> gRecorderSource{nullptr};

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
std::atomic<bool>     gSessionCatchingUp{false};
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

void unpackPartial(uint64_t packed, bool& outHasPartial, float& outPartial) noexcept {
    outHasPartial = (packed >> 32) != 0;
    if (!outHasPartial) {
        outPartial = 0.0f;
        return;
    }
    uint32_t const bits = static_cast<uint32_t>(packed & 0xFFFFFFFFULL);
    std::memcpy(&outPartial, &bits, sizeof(outPartial));
}

bool getStateImpl(PlaybackState* outState) {
    if (!outState) return false;

    uint32_t const callerSize =
        outState->structSize == 0 ? static_cast<uint32_t>(sizeof(PlaybackState)) : outState->structSize;
    constexpr size_t minSize = offsetof(PlaybackState, apiVersion) + sizeof(uint32_t);
    if (callerSize < minSize) return false;
    size_t const copySize = std::min(sizeof(PlaybackState), static_cast<size_t>(callerSize));

    auto* recorder = compatRecorderSource();

    uint64_t seekGen       = 0;
    int64_t  clockTick     = 0;
    bool     clockHeld     = false;
    uint64_t partialPacked = 0;
    readSeqlockTuple(gClockSeq, [&] {
        clockHeld     = gClockHeld.load(std::memory_order_relaxed);
        clockTick     = gClockTick.load(std::memory_order_relaxed);
        partialPacked = gPartialPacked.load(std::memory_order_relaxed);
        seekGen       = gSeekGeneration.load(std::memory_order_relaxed);
    });

    CompatSessionSnapshot snapshot{};
    readSeqlockTuple(gSessionSeq, [&] {
        snapshot.replayActive             = gSessionReplayActive.load(std::memory_order_relaxed);
        snapshot.previewing               = gSessionPreviewing.load(std::memory_order_relaxed);
        snapshot.paused                   = gSessionPaused.load(std::memory_order_relaxed);
        snapshot.catchingUp               = gSessionCatchingUp.load(std::memory_order_relaxed);
        snapshot.firstPersonFollow        = gSessionFirstPersonFollow.load(std::memory_order_relaxed);
        snapshot.thirdPersonFollow        = gSessionThirdPersonFollow.load(std::memory_order_relaxed);
        snapshot.firstPersonModHudVisible = gSessionFirstPersonModHudVisible.load(std::memory_order_relaxed);
        snapshot.wholeHudHidden           = gSessionWholeHudHidden.load(std::memory_order_relaxed);
        snapshot.currentTick              = gSessionCurrentTick.load(std::memory_order_relaxed);
        snapshot.totalTicks               = gSessionTotalTicks.load(std::memory_order_relaxed);
        snapshot.playbackSpeed            = gSessionPlaybackSpeed.load(std::memory_order_relaxed);
        snapshot.replayTimeSeconds        = gSessionReplayTimeSeconds.load(std::memory_order_relaxed);
        snapshot.recordedPlayerRuntimeId  = gSessionRecordedPlayerRuntimeId.load(std::memory_order_relaxed);
        snapshot.followedActorRuntimeId   = gSessionFollowedActorRuntimeId.load(std::memory_order_relaxed);
    });

    bool const isRecording       = recorder != nullptr && recorder->isRecordingActive();
    bool const isRecordingPaused = recorder != nullptr && recorder->isRecordingPaused();
    bool const replayActive      = snapshot.replayActive;
    bool const firstPersonFollow = replayActive && snapshot.firstPersonFollow;
    bool const thirdPersonFollow = replayActive && snapshot.thirdPersonFollow;

    uint32_t flags = PLAYBACK_STATE_NONE;
    if (isRecording) flags |= PLAYBACK_STATE_RECORDING;
    if (isRecordingPaused) flags |= PLAYBACK_STATE_RECORDING_PAUSED;
    if (replayActive) flags |= PLAYBACK_STATE_REPLAY_ACTIVE;
    if (replayActive && snapshot.paused) flags |= PLAYBACK_STATE_REPLAY_PAUSED;
    if (playback::exporting::isExportActivityActive()) flags |= PLAYBACK_STATE_EXPORTING;
    if (replayActive && snapshot.previewing) flags |= PLAYBACK_STATE_PREVIEWING;
    // Outside a replay or export context, Playback does not hide third-party mod HUDs.
    if (!playback::visuals::isReplayHudContextActive() || (replayActive && snapshot.firstPersonModHudVisible)) {
        flags |= PLAYBACK_STATE_SHOW_MOD_HUD;
    }
    if (replayActive && snapshot.wholeHudHidden) flags |= PLAYBACK_STATE_HIDE_HUD_ACTIVE;
    if ((replayActive && snapshot.catchingUp) || ModDataRegistry::instance().isDeliveringLateJoinCatchUp()) {
        flags |= PLAYBACK_STATE_CATCHING_UP;
    }

    uint32_t cameraMode = PLAYBACK_CAMERA_NONE;
    if (replayActive) {
        if (firstPersonFollow) {
            cameraMode = PLAYBACK_CAMERA_FIRST_PERSON;
        } else if (thirdPersonFollow) {
            cameraMode = PLAYBACK_CAMERA_THIRD_PERSON;
        } else {
            cameraMode = PLAYBACK_CAMERA_FREECAM;
        }
    }

    PlaybackState state{};
    state.structSize        = static_cast<uint32_t>(copySize);
    state.apiVersion        = PLAYBACK_API_VERSION;
    state.cameraMode        = cameraMode;
    state.playheadTick      = replayActive ? snapshot.currentTick : 0;
    state.totalTicks        = replayActive ? snapshot.totalTicks : 0;
    state.replaySpeed       = replayActive ? static_cast<float>(snapshot.playbackSpeed) : 0.0f;
    state.replayTimeSeconds = replayActive ? snapshot.replayTimeSeconds : 0.0;
    if (replayActive) {
        state.currentTick = clockHeld ? clockTick : static_cast<int64_t>(snapshot.currentTick);
        if (clockHeld) {
            bool  hasPartial = false;
            float partial    = 0.0f;
            unpackPartial(partialPacked, hasPartial, partial);
            if (hasPartial) {
                flags           |= PLAYBACK_STATE_HAS_TICK_ALPHA;
                state.tickAlpha  = partial;
            }
        }
    } else if (isRecording) {
        state.currentTick = recorder->recordingCurrentTick();
    }
    state.flags                   = flags;
    state.followedActorRuntimeId  = replayActive ? static_cast<int64_t>(snapshot.followedActorRuntimeId) : 0;
    state.recordedPlayerRuntimeId = replayActive ? static_cast<int64_t>(snapshot.recordedPlayerRuntimeId) : 0;
    state.seekGeneration          = seekGen;

    std::memcpy(outState, &state, copySize);
    return true;
}

uint32_t registerChannelImpl(PlaybackChannelDesc const* desc) {
    if (!desc) return 0;
    return ModDataRegistry::instance().registerChannel(*desc);
}

void unregisterChannelImpl(uint32_t channelHandle) {
    ModDataRegistry::instance().unregisterChannel(channelHandle);
}

bool writeRecordImpl(uint32_t channelHandle, int64_t actorRuntimeId, void const* data, uint32_t size) {
    if (size > PLAYBACK_MOD_DATA_MAX_RECORD_SIZE || (size > 0 && data == nullptr)) {
        return false;
    }
    auto const info = ModDataRegistry::instance().lookupChannel(channelHandle);
    if (!info) return false;
    auto* recorder = compatRecorderSource();
    if (!recorder) return false;
    std::span<uint8_t const> const bytes =
        size > 0 ? std::span<uint8_t const>(static_cast<uint8_t const*>(data), size) : std::span<uint8_t const>{};
    return recorder->recordModData(info->name, info->kind, info->version, actorRuntimeId, bytes);
}

PlaybackApiV1 const gApiV1{
    sizeof(PlaybackApiV1),
    PLAYBACK_API_VERSION,
    &getStateImpl,
    &registerChannelImpl,
    &unregisterChannelImpl,
    &writeRecordImpl,
};

} // namespace

void setCompatRecorderSource(ICompatRecorderSource* source) noexcept {
    gRecorderSource.store(source, std::memory_order_release);
}

ICompatRecorderSource* compatRecorderSource() noexcept { return gRecorderSource.load(std::memory_order_acquire); }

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
        gSessionCatchingUp.store(snapshot.catchingUp, std::memory_order_relaxed);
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

void clearCompatSessionSnapshot() noexcept { publishCompatSessionSnapshot(CompatSessionSnapshot{}); }

} // namespace playback::integration

extern "C" {

PLAYBACK_API PlaybackApiV1 const* playback_acquire_api(uint32_t requestedVersion) {
    if (requestedVersion != PLAYBACK_API_VERSION) return nullptr;
    return &playback::integration::gApiV1;
}

} // extern "C"
