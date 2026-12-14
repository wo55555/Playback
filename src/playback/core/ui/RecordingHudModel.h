#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace playback::core::ui {

enum class RecordUiState : uint8_t { Hidden = 0, Idle = 1, Recording = 2, Paused = 3 };
enum class RecordingIndicatorPosition : uint8_t { Hidden = 0, TopRight = 1, TopLeft = 2 };

struct RecordingHudInputs {
    bool                       replayOrExportActive{false};
    bool                       recordingActive{false};
    bool                       recordingPaused{false};
    RecordingIndicatorPosition indicatorPos{RecordingIndicatorPosition::TopRight};
    int                        recordedTicks{0};
    bool                       thumbnailPending{false};
    std::string_view           pausedLabel;
    std::string_view           recordingLabel;
    bool                       wholeHudHidden{false};
    bool                       chatHidden{false};
    bool                       bossBarHidden{false};
    bool                       titleHidden{false};
    bool                       scoreboardHidden{false};
    bool                       actionBarHidden{false};
    bool                       touchMovementHidden{false};
};

struct RecordingHudSnapshot {
    RecordUiState              recordState{RecordUiState::Hidden};
    RecordingIndicatorPosition indicatorPos{RecordingIndicatorPosition::TopRight};
    int                        recordedTicks{0};
    bool                       thumbnailPending{false};
    std::string                statusText;
    std::string                timeText;
    bool                       wholeHudHidden{false};
    bool                       chatHidden{false};
    bool                       bossBarHidden{false};
    bool                       titleHidden{false};
    bool                       scoreboardHidden{false};
    bool                       actionBarHidden{false};
    bool                       touchMovementHidden{false};
};

[[nodiscard]] RecordUiState
computeRecordUiState(bool replayOrExportActive, bool recordingActive, bool recordingPaused) noexcept;

[[nodiscard]] bool isRecordingActiveState(RecordUiState state) noexcept;

[[nodiscard]] bool isRecordingIndicatorVisible(
    RecordUiState              state,
    RecordingIndicatorPosition pos,
    bool                       thumbnailPending = false
) noexcept;

[[nodiscard]] bool isRecordingIndicatorVisibleAt(
    RecordUiState              state,
    RecordingIndicatorPosition pos,
    RecordingIndicatorPosition targetPos,
    bool                       thumbnailPending = false
) noexcept;

[[nodiscard]] int         recordedSecondsFromTicks(int ticks) noexcept;
[[nodiscard]] std::string formatRecordedDuration(int ticks);
[[nodiscard]] std::string
recordingStatusLabel(RecordUiState state, std::string_view pausedLabel, std::string_view recordingLabel);
[[nodiscard]] RecordingHudSnapshot buildRecordingHudSnapshot(RecordingHudInputs const& in);

[[nodiscard]] int64_t computeRecordingHudSignature(
    RecordUiState              state,
    RecordingIndicatorPosition pos,
    int                        recordedTicks,
    bool                       thumbnailPending = false
) noexcept;

} // namespace playback::core::ui
