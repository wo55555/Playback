#pragma once

#include <string>
#include <utility>

namespace playback::core::recording {

enum class RecordingCommand {
    Toggle,
    Finish,
    Cancel,
};

enum class RecordingDialogAction {
    None,
    SaveName,
    ConfirmCancel,
};

struct RecordingCommandOptions {
    bool dialogsAvailable{true};
    bool openPendingSaveOnToggle{true};
};

struct RecordingCommandResult {
    bool                  handled{false};
    bool                  succeeded{false};
    RecordingDialogAction dialog{RecordingDialogAction::None};
    std::string           error;
};

template <class RecorderLike>
[[nodiscard]] RecordingCommandResult executeRecordingCommand(
    RecorderLike&           recorder,
    RecordingCommand        command,
    RecordingCommandOptions options = {}
) {
    switch (command) {
    case RecordingCommand::Toggle: {
        if (recorder.isActive()) return {.handled = true, .succeeded = recorder.togglePause()};
        if (options.openPendingSaveOnToggle && recorder.hasPendingRecording()) {
            return {.handled = true, .succeeded = true, .dialog = RecordingDialogAction::SaveName};
        }
        std::string error;
        bool const  ok = recorder.startRecording(&error);
        return {.handled = true, .succeeded = ok, .error = std::move(error)};
    }
    case RecordingCommand::Finish:
        if (!recorder.isActive()) return {};
        if (!options.dialogsAvailable) return {.handled = true, .succeeded = recorder.stopAndSave()};
        if (!recorder.finishToPending()) return {.handled = true};
        return {.handled = true, .succeeded = true, .dialog = RecordingDialogAction::SaveName};
    case RecordingCommand::Cancel:
        if (!recorder.isActive()) return {};
        if (options.dialogsAvailable) {
            return {.handled = true, .succeeded = true, .dialog = RecordingDialogAction::ConfirmCancel};
        }
        recorder.discard();
        return {.handled = true, .succeeded = true};
    }
    return {};
}

} // namespace playback::core::recording
