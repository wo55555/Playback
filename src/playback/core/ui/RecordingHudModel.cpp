#include "playback/core/ui/RecordingHudModel.h"

#include <algorithm>
#include <cstdio>

namespace playback::core::ui {

RecordUiState computeRecordUiState(bool replayOrExportActive, bool recordingActive, bool recordingPaused) noexcept {
    if (replayOrExportActive) {
        return RecordUiState::Hidden;
    }
    if (!recordingActive) {
        return RecordUiState::Idle;
    }
    return recordingPaused ? RecordUiState::Paused : RecordUiState::Recording;
}

bool isRecordingActiveState(RecordUiState state) noexcept {
    return state == RecordUiState::Recording || state == RecordUiState::Paused;
}

bool isRecordingIndicatorVisible(RecordUiState state, RecordingIndicatorPosition pos, bool thumbnailPending) noexcept {
    return isRecordingActiveState(state) && pos != RecordingIndicatorPosition::Hidden && !thumbnailPending;
}

bool isRecordingIndicatorVisibleAt(
    RecordUiState              state,
    RecordingIndicatorPosition pos,
    RecordingIndicatorPosition targetPos,
    bool                       thumbnailPending
) noexcept {
    return isRecordingIndicatorVisible(state, pos, thumbnailPending) && pos == targetPos;
}

int recordedSecondsFromTicks(int ticks) noexcept { return std::max(0, ticks) / 20; }

std::string formatRecordedDuration(int ticks) {
    int const totalSec = recordedSecondsFromTicks(ticks);
    int const hours    = totalSec / 3600;
    int const mins     = (totalSec / 60) % 60;
    int const secs     = totalSec % 60;
    char      buf[32]{};
    if (hours > 0) {
        std::snprintf(buf, sizeof(buf), "%d:%02d:%02d", hours, mins, secs);
    } else {
        std::snprintf(buf, sizeof(buf), "%02d:%02d", mins, secs);
    }
    return buf;
}

std::string recordingStatusLabel(RecordUiState state, std::string_view pausedLabel, std::string_view recordingLabel) {
    return std::string(state == RecordUiState::Paused ? pausedLabel : recordingLabel);
}

RecordingHudSnapshot buildRecordingHudSnapshot(RecordingHudInputs const& in) {
    RecordingHudSnapshot snapshot{};
    snapshot.recordState      = computeRecordUiState(in.replayOrExportActive, in.recordingActive, in.recordingPaused);
    snapshot.indicatorPos     = in.indicatorPos;
    snapshot.recordedTicks    = in.recordedTicks;
    snapshot.thumbnailPending = in.thumbnailPending;
    snapshot.statusText       = recordingStatusLabel(snapshot.recordState, in.pausedLabel, in.recordingLabel);
    snapshot.timeText         = formatRecordedDuration(in.recordedTicks);
    snapshot.wholeHudHidden   = in.wholeHudHidden;
    snapshot.chatHidden       = in.chatHidden;
    snapshot.bossBarHidden    = in.bossBarHidden;
    snapshot.titleHidden      = in.titleHidden;
    snapshot.scoreboardHidden    = in.scoreboardHidden;
    snapshot.actionBarHidden     = in.actionBarHidden;
    snapshot.touchMovementHidden = in.touchMovementHidden;
    return snapshot;
}

int64_t computeRecordingHudSignature(
    RecordUiState              state,
    RecordingIndicatorPosition pos,
    int                        recordedTicks,
    bool                       thumbnailPending
) noexcept {
    if (!isRecordingIndicatorVisible(state, pos, thumbnailPending)) {
        return 0;
    }
    return int64_t{recordedSecondsFromTicks(recordedTicks)} * 16 + static_cast<int>(state) * 4 + static_cast<int>(pos);
}

} // namespace playback::core::ui
