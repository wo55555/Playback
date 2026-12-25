#pragma once

#include "playback/utils/StateStore.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <variant>
#include <vector>

namespace playback::core::recording {
class Recorder;
}

namespace playback::state::recording {

enum class RecordDialogKind : std::uint8_t {
    None,
    ConfirmCancel,
    SaveName,
    ConfirmDelete,
};

struct RecordingUiState {
    RecordDialogKind activeDialog{RecordDialogKind::None};
    bool             openPopupPending{false};
    std::string      saveName;

    [[nodiscard]] bool isVisible() const noexcept { return activeDialog != RecordDialogKind::None; }
};

namespace actions {

struct OpenDialog {
    RecordDialogKind kind{RecordDialogKind::None};
};

struct UpdateSaveName {
    std::string name;
};

struct ConfirmSave {};

struct RequestDeletePending {};

struct ConfirmCancelOrDelete {};

struct KeepPending {};

struct Dismiss {};

struct MarkPopupOpened {};

} // namespace actions

using RecordingAction = std::variant<
    actions::OpenDialog,
    actions::UpdateSaveName,
    actions::ConfirmSave,
    actions::RequestDeletePending,
    actions::ConfirmCancelOrDelete,
    actions::KeepPending,
    actions::Dismiss,
    actions::MarkPopupOpened>;

class RecordingViewModel {
public:
    explicit RecordingViewModel(core::recording::Recorder* session = nullptr);

    RecordingViewModel(RecordingViewModel const&)            = delete;
    RecordingViewModel& operator=(RecordingViewModel const&) = delete;
    RecordingViewModel(RecordingViewModel&&)                 = delete;
    RecordingViewModel& operator=(RecordingViewModel&&)      = delete;

    void setSession(core::recording::Recorder* session);

    // Client thread. SaveName takes its default name from the session's pending recording.
    void openDialog(RecordDialogKind kind);

    // Thread-safe; safe to call from the render/UI thread.
    void dispatch(RecordingAction action);

    // Client thread: executes queued dialog actions and closes dialogs whose recording is gone.
    void tick();

    [[nodiscard]] RecordingUiState snapshotState() const;
    [[nodiscard]] bool             isDialogVisible() const noexcept;

private:
    mutable std::mutex                       mMutex;
    core::recording::Recorder*               mSession{nullptr};
    core::util::StateStore<RecordingUiState> mStore;
    std::vector<RecordingAction>             mPendingActions;
    std::atomic<bool>                        mVisible{false};
};

} // namespace playback::state::recording
