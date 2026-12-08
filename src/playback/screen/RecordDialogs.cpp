#include "RecordDialogs.h"

#include "playback/core/i18n/I18n.h"
#include "playback/editor/graphics/ReplayUILayout.h"
#include "playback/editor/input/EditorInput.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/components/MessageDialog.h"
#include "playback/editor/ui/iconfont.h"
#include "playback/state/recording/RecordingViewModel.h"

#include "imgui.h"

#include <algorithm>
#include <array>
#include <cfloat>
#include <string>
#include <string_view>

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

// Escape picks the first secondary button; the save dialog offers none so it cannot drop the pending recording.

void drawConfirmCancelDialog(state::recording::RecordingViewModel& vm) {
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
    if (choice == 0) vm.dispatch(state::recording::actions::Dismiss{});
    else if (choice == 1) vm.dispatch(state::recording::actions::ConfirmCancelOrDelete{});
    editor::ui::endMessageDialog();
}

void drawSaveNameDialog(state::recording::RecordingViewModel& vm, std::string_view saveName) {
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
    std::copy_n(saveName.data(), std::min(saveName.size(), buffer.size() - 1), buffer.data());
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
        vm.dispatch(state::recording::actions::UpdateSaveName{std::string(buffer.data())});
    }

    int const choice = editor::ui::dialogButtons({
        {"playback.recordControls.dialog.delete"_tr(), editor::ui::DialogButtonKind::Danger },
        {"playback.recordControls.dialog.save"_tr(),   editor::ui::DialogButtonKind::Primary},
    });
    if (choice == 0) vm.dispatch(state::recording::actions::RequestDeletePending{});
    else if (choice == 1) vm.dispatch(state::recording::actions::ConfirmSave{});
    editor::ui::endMessageDialog();
}

void drawConfirmDeleteDialog(state::recording::RecordingViewModel& vm) {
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
    if (choice == 0) vm.dispatch(state::recording::actions::KeepPending{});
    else if (choice == 1) vm.dispatch(state::recording::actions::ConfirmCancelOrDelete{});
    editor::ui::endMessageDialog();
}

} // namespace

void drawRecordingDialogs(state::recording::RecordingViewModel& vm) {
    auto const ui = vm.snapshotState();
    if (!ui.isVisible()) return;

    if (ui.openPopupPending) {
        switch (ui.activeDialog) {
        case state::recording::RecordDialogKind::ConfirmCancel:
            ImGui::OpenPopup(kConfirmCancelPopupId);
            break;
        case state::recording::RecordDialogKind::SaveName:
            ImGui::OpenPopup(kSaveNamePopupId);
            break;
        case state::recording::RecordDialogKind::ConfirmDelete:
            ImGui::OpenPopup(kConfirmDeletePopupId);
            break;
        default:
            break;
        }
        vm.dispatch(state::recording::actions::MarkPopupOpened{});
    }

    RecordDialogEscapeGuard guard;
    switch (ui.activeDialog) {
    case state::recording::RecordDialogKind::ConfirmCancel:
        drawConfirmCancelDialog(vm);
        break;
    case state::recording::RecordDialogKind::SaveName:
        drawSaveNameDialog(vm, ui.saveName);
        break;
    case state::recording::RecordDialogKind::ConfirmDelete:
        drawConfirmDeleteDialog(vm);
        break;
    default:
        break;
    }
}

} // namespace playback::screen
