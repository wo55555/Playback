#include "RecordingViewModel.h"

#include "playback/core/recording/Recorder.h"

#include <utility>

namespace playback::state::recording {

namespace {

[[nodiscard]] bool isDialogStale(RecordDialogKind dialog, core::recording::Recorder const* session) {
    if (dialog == RecordDialogKind::None) return false;
    if (session == nullptr || session->isReplayMode()) return true;
    switch (dialog) {
    case RecordDialogKind::ConfirmCancel:
        return !session->isActive();
    case RecordDialogKind::SaveName:
    case RecordDialogKind::ConfirmDelete:
        return !session->hasPendingRecording();
    default:
        return false;
    }
}

} // namespace

RecordingViewModel::RecordingViewModel(core::recording::Recorder* session) : mSession(session) {}

void RecordingViewModel::setSession(core::recording::Recorder* session) {
    std::lock_guard lock(mMutex);
    mSession = session;
    if (session == nullptr) {
        mPendingActions.clear();
        mStore.update([](RecordingUiState& ui) {
            if (ui.activeDialog == RecordDialogKind::None && !ui.openPopupPending && ui.saveName.empty()) {
                return false;
            }
            ui.activeDialog     = RecordDialogKind::None;
            ui.openPopupPending = false;
            ui.saveName.clear();
            return true;
        });
        mVisible.store(false, std::memory_order_release);
    }
}

void RecordingViewModel::openDialog(RecordDialogKind kind) {
    core::recording::Recorder* session = nullptr;
    {
        std::lock_guard lock(mMutex);
        session = mSession;
    }
    // Query pendingRecordingName() on the client thread so the render thread never calls session methods.
    std::string initialName;
    if (kind == RecordDialogKind::SaveName && session != nullptr) {
        initialName = session->pendingRecordingName();
    }

    std::lock_guard lock(mMutex);
    mPendingActions.clear();
    mStore.update([&](RecordingUiState& ui) {
        ui.activeDialog = kind;
        if (kind == RecordDialogKind::None) {
            ui.openPopupPending = false;
            ui.saveName.clear();
        } else {
            ui.openPopupPending = true;
            if (kind == RecordDialogKind::SaveName) {
                ui.saveName = std::move(initialName);
            } else {
                ui.saveName.clear();
            }
        }
    });
    mVisible.store(kind != RecordDialogKind::None, std::memory_order_release);
}

void RecordingViewModel::dispatch(RecordingAction action) {
    std::lock_guard lock(mMutex);
    if (std::holds_alternative<actions::MarkPopupOpened>(action)) {
        mStore.update([](RecordingUiState& ui) {
            if (!ui.openPopupPending) return false;
            ui.openPopupPending = false;
            return true;
        });
        return;
    }
    if (auto* update = std::get_if<actions::UpdateSaveName>(&action)) {
        mStore.update([&](RecordingUiState& ui) {
            if (ui.saveName == update->name) return false;
            ui.saveName = std::move(update->name);
            return true;
        });
        return;
    }
    mPendingActions.push_back(std::move(action));
}

void RecordingViewModel::tick() {
    std::vector<RecordingAction> actions;
    core::recording::Recorder*   session = nullptr;
    RecordDialogKind             active  = RecordDialogKind::None;
    {
        std::lock_guard lock(mMutex);
        actions.swap(mPendingActions);
        session = mSession;
        active  = mStore.value().activeDialog;
    }

    auto closeDialog = [this]() {
        std::lock_guard lock(mMutex);
        mStore.update([](RecordingUiState& ui) {
            if (ui.activeDialog == RecordDialogKind::None && !ui.openPopupPending && ui.saveName.empty()) {
                return false;
            }
            ui.activeDialog     = RecordDialogKind::None;
            ui.openPopupPending = false;
            ui.saveName.clear();
            return true;
        });
        mVisible.store(false, std::memory_order_release);
    };

    if (isDialogStale(active, session)) {
        closeDialog();
        active = RecordDialogKind::None;
    }

    for (auto const& action : actions) {
        if (auto const* open = std::get_if<actions::OpenDialog>(&action)) {
            if (open->kind == RecordDialogKind::None) {
                closeDialog();
                active = RecordDialogKind::None;
                continue;
            }
            std::string initialName;
            if (open->kind == RecordDialogKind::SaveName && session != nullptr) {
                initialName = session->pendingRecordingName();
            }
            {
                std::lock_guard lock(mMutex);
                mStore.update([&](RecordingUiState& ui) {
                    ui.activeDialog     = open->kind;
                    ui.openPopupPending = true;
                    if (open->kind == RecordDialogKind::SaveName) {
                        ui.saveName = std::move(initialName);
                    } else {
                        ui.saveName.clear();
                    }
                });
                mVisible.store(true, std::memory_order_release);
            }
            active = open->kind;
            if (isDialogStale(active, session)) {
                closeDialog();
                active = RecordDialogKind::None;
            }
            continue;
        }

        if (active == RecordDialogKind::None) continue;
        if (isDialogStale(active, session)) {
            closeDialog();
            active = RecordDialogKind::None;
            continue;
        }

        if (std::holds_alternative<actions::ConfirmSave>(action)) {
            if (active != RecordDialogKind::SaveName) continue;
            std::string saveName;
            {
                std::lock_guard lock(mMutex);
                saveName = mStore.value().saveName;
            }
            if (session != nullptr && session->savePendingRecording(saveName)) {
                closeDialog();
                active = RecordDialogKind::None;
            } else {
                std::lock_guard lock(mMutex);
                if (mStore.value().activeDialog == RecordDialogKind::SaveName) {
                    mStore.update([](RecordingUiState& ui) {
                        if (ui.openPopupPending) return false;
                        ui.openPopupPending = true;
                        return true;
                    });
                }
            }
        } else if (std::holds_alternative<actions::RequestDeletePending>(action)) {
            if (active != RecordDialogKind::SaveName) continue;
            std::lock_guard lock(mMutex);
            mStore.update([](RecordingUiState& ui) {
                ui.activeDialog     = RecordDialogKind::ConfirmDelete;
                ui.openPopupPending = true;
            });
            mVisible.store(true, std::memory_order_release);
            active = RecordDialogKind::ConfirmDelete;
        } else if (std::holds_alternative<actions::ConfirmCancelOrDelete>(action)) {
            if (active == RecordDialogKind::ConfirmCancel) {
                if (session != nullptr) session->discard();
                closeDialog();
                active = RecordDialogKind::None;
            } else if (active == RecordDialogKind::ConfirmDelete) {
                if (session != nullptr) session->discardPendingRecording();
                closeDialog();
                active = RecordDialogKind::None;
            }
        } else if (std::holds_alternative<actions::KeepPending>(action)) {
            if (active != RecordDialogKind::ConfirmDelete) continue;
            std::lock_guard lock(mMutex);
            mStore.update([](RecordingUiState& ui) {
                ui.activeDialog     = RecordDialogKind::SaveName;
                ui.openPopupPending = true;
            });
            mVisible.store(true, std::memory_order_release);
            active = RecordDialogKind::SaveName;
        } else if (std::holds_alternative<actions::Dismiss>(action)) {
            closeDialog();
            active = RecordDialogKind::None;
        }
    }

    if (isDialogStale(active, session)) {
        closeDialog();
    }
}

RecordingUiState RecordingViewModel::snapshotState() const {
    std::lock_guard lock(mMutex);
    return mStore.value();
}

bool RecordingViewModel::isDialogVisible() const noexcept { return mVisible.load(std::memory_order_acquire); }

} // namespace playback::state::recording
