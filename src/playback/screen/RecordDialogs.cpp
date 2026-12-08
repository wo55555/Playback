#include "RecordDialogs.h"

#include "playback/core/i18n/I18n.h"
#include "playback/editor/graphics/ReplayUILayout.h"
#include "playback/editor/input/EditorInput.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/components/MessageDialog.h"
#include "playback/editor/ui/iconfont.h"

#include "imgui.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cfloat>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

namespace playback::screen {

namespace {

using namespace playback::i18n::literals;

// The dialog itself must not swallow Escape while a modal popup is open: input::routeKeyEvent
// keeps Escape with the UI, so the "record" game action never sees it and the pause menu cannot reopen.
class RecordDialogEscapeGuard {
public:
    RecordDialogEscapeGuard() { editor::input::setUiKeyboardCaptured(true); }
    ~RecordDialogEscapeGuard() { editor::input::setUiKeyboardCaptured(false); }

    RecordDialogEscapeGuard(RecordDialogEscapeGuard const&)            = delete;
    RecordDialogEscapeGuard& operator=(RecordDialogEscapeGuard const&) = delete;
};

constexpr char const* kConfirmCancelPopupId = "##record-confirm-cancel";
constexpr char const* kSaveNamePopupId      = "##record-save-name";
constexpr char const* kConfirmDeletePopupId = "##record-confirm-delete";

enum class Choice : int { None, Save, Delete, Confirm, Keep, Close };

struct RecordDialogState {
    std::mutex                backendMutex;
    RecordDialogBackend       backend;
    std::atomic<RecordDialog> dialog{RecordDialog::None};
    std::atomic_bool          opened{false};
    std::atomic<Choice>       choice{Choice::None};
    std::mutex                saveNameMutex;
    std::string               saveNameBuffer;
};

[[nodiscard]] RecordDialogState& dialogState() {
    static auto* state = new RecordDialogState();
    return *state;
}

[[nodiscard]] RecordDialogBackend copyBackend() {
    auto&           s = dialogState();
    std::lock_guard lock(s.backendMutex);
    return s.backend;
}

[[nodiscard]] RecordDialog currentDialog() { return dialogState().dialog.load(std::memory_order_acquire); }

// Escape picks the first secondary button; the save dialog offers none so it cannot drop the pending recording.

// ConfirmCancel runs with an active recording.
[[nodiscard]] bool expectActiveRecording(RecordDialogBackend const& backend) {
    if (backend.isReplayMode && backend.isReplayMode()) return false;
    return backend.isActive && backend.isActive();
}

// SaveName and ConfirmDelete run with a finished recording waiting for a name.
[[nodiscard]] bool expectPendingRecording(RecordDialogBackend const& backend) {
    if (backend.isReplayMode && backend.isReplayMode()) return false;
    return backend.hasPendingRecording && backend.hasPendingRecording();
}

void closeDialogIf(RecordDialog expected) {
    dialogState().dialog.compare_exchange_strong(
        expected,
        RecordDialog::None,
        std::memory_order_acq_rel,
        std::memory_order_acquire
    );
}

void drawConfirmCancelDialog() {
    auto& s = dialogState();
    if (!editor::ui::beginMessageDialog(
            kConfirmCancelPopupId,
            ICON_WARNING,
            editor::ui::theme::kWarning,
            "playback.recordControls.dialog.confirmCancelTitle"_tr(),
            18.0f / editor::ui::kBaseFontSize
        ))
        return;
    editor::ui::dialogText("playback.recordControls.dialog.confirmCancelMessage"_tr());
    int const choice = editor::ui::dialogButtons({
        {"playback.recordControls.dialog.keep"_tr(),    editor::ui::DialogButtonKind::Secondary},
        {"playback.recordControls.dialog.discard"_tr(), editor::ui::DialogButtonKind::Danger   },
    });
    if (choice == 0) s.choice.store(Choice::Close, std::memory_order_release);
    else if (choice == 1) s.choice.store(Choice::Confirm, std::memory_order_release);
    editor::ui::endMessageDialog();
}

void drawSaveNameDialog() {
    auto& s = dialogState();
    if (!editor::ui::beginMessageDialog(
            kSaveNamePopupId,
            ICON_SAVE,
            editor::ui::theme::kAccent,
            "playback.recordControls.dialog.saveTitle"_tr(),
            18.0f / editor::ui::kBaseFontSize
        ))
        return;
    editor::ui::dialogText("playback.recordControls.dialog.saveDescription"_tr(), true);

    std::array<char, 256> buffer{};
    {
        std::lock_guard lock(s.saveNameMutex);
        std::copy_n(s.saveNameBuffer.data(), std::min(s.saveNameBuffer.size(), buffer.size() - 1), buffer.data());
    }
    ImGui::PushStyleColor(ImGuiCol_FrameBg, editor::ui::theme::kButton);
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, editor::ui::theme::kButtonHover);
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, editor::ui::theme::kButtonActive);
    ImGui::PushStyleColor(ImGuiCol_Text, editor::ui::theme::kText);
    float const font = ImGui::GetFontSize();
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {font * 0.7f, font * 0.55f});
    if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
    ImGui::SetNextItemWidth(-FLT_MIN);
    bool const edited =
        ImGui::InputText("##record-save-name-input", buffer.data(), buffer.size(), ImGuiInputTextFlags_AutoSelectAll);
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(4);
    if (edited) {
        std::lock_guard lock(s.saveNameMutex);
        s.saveNameBuffer = buffer.data();
    }

    int const choice = editor::ui::dialogButtons({
        {"playback.recordControls.dialog.delete"_tr(), editor::ui::DialogButtonKind::Danger },
        {"playback.recordControls.dialog.save"_tr(),   editor::ui::DialogButtonKind::Primary},
    });
    if (choice == 0) s.choice.store(Choice::Delete, std::memory_order_release);
    else if (choice == 1) s.choice.store(Choice::Save, std::memory_order_release);
    editor::ui::endMessageDialog();
}

void drawConfirmDeleteDialog() {
    auto& s = dialogState();
    if (!editor::ui::beginMessageDialog(
            kConfirmDeletePopupId,
            ICON_TRASH,
            editor::ui::theme::kError,
            "playback.recordControls.dialog.confirmDeleteTitle"_tr(),
            18.0f / editor::ui::kBaseFontSize
        ))
        return;
    editor::ui::dialogText("playback.recordControls.dialog.confirmDeleteMessage"_tr());
    int const choice = editor::ui::dialogButtons({
        {"playback.recordControls.dialog.back"_tr()},
        {"playback.recordControls.dialog.delete"_tr(), editor::ui::DialogButtonKind::Danger},
    });
    if (choice == 0) s.choice.store(Choice::Keep, std::memory_order_release);
    else if (choice == 1) s.choice.store(Choice::Confirm, std::memory_order_release);
    editor::ui::endMessageDialog();
}

} // namespace

void setRecordDialogBackend(RecordDialogBackend backend) {
    auto&           s = dialogState();
    std::lock_guard lock(s.backendMutex);
    s.backend = std::move(backend);
}

void resetRecordDialogBackend() {
    auto& s = dialogState();
    {
        std::lock_guard lock(s.backendMutex);
        s.backend = {};
    }
    s.choice.store(Choice::None, std::memory_order_release);
    s.dialog.store(RecordDialog::None, std::memory_order_release);
    s.opened.store(false, std::memory_order_release);
    std::lock_guard lock(s.saveNameMutex);
    s.saveNameBuffer.clear();
}

void openRecordDialog(RecordDialog dialog) {
    auto& s = dialogState();
    // Each finished recording starts from its own timestamp name; query it here on the client thread
    // so drawSaveNameDialog() on the render thread never invokes backend callbacks.
    if (dialog == RecordDialog::SaveName) {
        auto const      backend     = copyBackend();
        std::string     initialName = backend.pendingRecordingName ? backend.pendingRecordingName() : std::string{};
        std::lock_guard lock(s.saveNameMutex);
        s.saveNameBuffer = std::move(initialName);
    }
    s.choice.store(Choice::None, std::memory_order_release);
    s.dialog.store(dialog, std::memory_order_release);
    s.opened.store(true, std::memory_order_release);
}

bool isRecordDialogVisible() { return currentDialog() != RecordDialog::None; }

void drawRecordDialogs() {
    auto&      s      = dialogState();
    auto const dialog = currentDialog();
    if (dialog == RecordDialog::None) return;

    if (s.opened.exchange(false, std::memory_order_acq_rel)) {
        switch (dialog) {
        case RecordDialog::ConfirmCancel:
            ImGui::OpenPopup(kConfirmCancelPopupId);
            break;
        case RecordDialog::SaveName:
            ImGui::OpenPopup(kSaveNamePopupId);
            break;
        case RecordDialog::ConfirmDelete:
            ImGui::OpenPopup(kConfirmDeletePopupId);
            break;
        default:
            break;
        }
    }

    RecordDialogEscapeGuard guard;
    switch (dialog) {
    case RecordDialog::ConfirmCancel:
        drawConfirmCancelDialog();
        break;
    case RecordDialog::SaveName:
        drawSaveNameDialog();
        break;
    case RecordDialog::ConfirmDelete:
        drawConfirmDeleteDialog();
        break;
    default:
        break;
    }
}

void tickRecordDialogs() {
    auto&      s      = dialogState();
    auto const dialog = currentDialog();
    if (dialog == RecordDialog::None) return;

    auto const backend = copyBackend();

    // The recording these dialogs act on is gone (level exit, /record stop or discard): drop them.
    bool const stale = (dialog == RecordDialog::ConfirmCancel && !expectActiveRecording(backend))
                    || (dialog == RecordDialog::ConfirmDelete && !expectPendingRecording(backend))
                    || (dialog == RecordDialog::SaveName && !expectPendingRecording(backend));
    if (stale) {
        closeDialogIf(dialog);
        return;
    }

    switch (s.choice.exchange(Choice::None, std::memory_order_acq_rel)) {
    case Choice::Save: {
        if (dialog != RecordDialog::SaveName) {
            break;
        }
        std::string saveName;
        {
            std::lock_guard lock(s.saveNameMutex);
            saveName = s.saveNameBuffer;
        }
        if (backend.savePendingRecording && backend.savePendingRecording(saveName)) {
            closeDialogIf(dialog);
        } else if (currentDialog() == dialog) {
            s.opened.store(true, std::memory_order_release);
        }
        break;
    }
    case Choice::Delete:
        if (expectPendingRecording(backend)) {
            s.dialog.store(RecordDialog::ConfirmDelete, std::memory_order_release);
            s.opened.store(true, std::memory_order_release);
        } else {
            closeDialogIf(dialog);
        }
        break;
    case Choice::Confirm:
        if (dialog == RecordDialog::ConfirmCancel) {
            if (backend.discard) backend.discard();
            closeDialogIf(dialog);
        } else if (dialog == RecordDialog::ConfirmDelete) {
            if (backend.discardPendingRecording) backend.discardPendingRecording();
            closeDialogIf(dialog);
        }
        break;
    case Choice::Keep:
        if (dialog == RecordDialog::ConfirmDelete) {
            s.dialog.store(RecordDialog::SaveName, std::memory_order_release);
            s.opened.store(true, std::memory_order_release);
        }
        break;
    case Choice::Close:
        closeDialogIf(dialog);
        break;
    default:
        break;
    }
}

} // namespace playback::screen
