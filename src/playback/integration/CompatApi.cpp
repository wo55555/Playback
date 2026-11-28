#define PLAYBACK_COMPAT_API_EXPORTS 1
#include "playback/CompatApi.h"

#include "playback/exporting/ExportActivity.h"
#include "playback/record/Recorder.h"
#include "playback/replay/ReplaySession.h"
#include "playback/visuals/ReplayHudHooks.h"
#include "playback/visuals/ReplayHudVisibility.h"

#include <algorithm>
#include <cstdint>
#include <cstring>

extern "C" {

__declspec(dllexport) uint32_t playback_get_compat_api_version(void) { return PLAYBACK_COMPAT_API_VERSION; }

__declspec(dllexport) bool playback_get_compat_state(PlaybackCompatState* outState) {
    if (!outState) return false;

    size_t const requestedSize =
        outState->structSize ? static_cast<size_t>(outState->structSize) : sizeof(PlaybackCompatState);
    size_t const copySize = std::min(sizeof(PlaybackCompatState), requestedSize);

    auto const& recorder = playback::record::Recorder::getInstance();
    auto const& replay   = playback::replay::ReplaySession::getInstance();

    bool const replayActive      = replay.isActive();
    bool const firstPersonFollow = replayActive && replay.isFirstPersonFollowView();
    bool const thirdPersonFollow = replayActive && replay.isThirdPersonFollowView();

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

    std::memcpy(outState, &state, copySize);
    return true;
}

} // extern "C"
