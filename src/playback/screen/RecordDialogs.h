#pragma once

#include <functional>
#include <string>
#include <string_view>

namespace playback::screen {

enum class RecordDialog { None, ConfirmCancel, SaveName, ConfirmDelete };

struct RecordDialogBackend {
    std::function<bool()>                 isReplayMode;
    std::function<bool()>                 isActive;
    std::function<bool()>                 hasPendingRecording;
    std::function<std::string()>          pendingRecordingName;
    std::function<bool(std::string_view)> savePendingRecording;
    std::function<void()>                 discard;
    std::function<void()>                 discardPendingRecording;
};

void setRecordDialogBackend(RecordDialogBackend backend);
void resetRecordDialogBackend();

// Client thread. SaveName takes its default name from the recorder's pending recording.
void               openRecordDialog(RecordDialog dialog);
[[nodiscard]] bool isRecordDialogVisible();

// Render thread, inside an ImGui frame.
void drawRecordDialogs();

// Client thread: applies the choices made in the dialogs and closes ones whose recording is gone.
void tickRecordDialogs();

} // namespace playback::screen
