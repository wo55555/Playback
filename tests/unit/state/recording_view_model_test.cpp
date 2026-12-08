#include "playback/state/recording/RecordingViewModel.h"

#include "testing/fakes/fake_recording_session.h"
#include "testing/test_framework.h"

namespace playback::state::recording {
namespace {

using playback::testing::fakes::FakeRecordingSession;

class RecordingViewModelTest : public ::testing::Test {
protected:
    FakeRecordingSession session_;
    RecordingViewModel   vm_{&session_};
};

TEST_F(RecordingViewModelTest, ConfirmCancelCallsDiscardAndClosesDialog) {
    session_.active = true;

    EXPECT_FALSE(vm_.isDialogVisible());
    EXPECT_EQ(vm_.snapshotState().activeDialog, RecordDialogKind::None);

    vm_.openDialog(RecordDialogKind::ConfirmCancel);
    EXPECT_TRUE(vm_.isDialogVisible());
    auto ui = vm_.snapshotState();
    EXPECT_TRUE(ui.isVisible());
    EXPECT_EQ(ui.activeDialog, RecordDialogKind::ConfirmCancel);
    EXPECT_TRUE(ui.openPopupPending);

    vm_.dispatch(actions::MarkPopupOpened{});
    EXPECT_FALSE(vm_.snapshotState().openPopupPending);

    vm_.dispatch(actions::ConfirmCancelOrDelete{});
    EXPECT_EQ(session_.discardCalls, 0);

    vm_.tick();
    EXPECT_EQ(session_.discardCalls, 1);
    EXPECT_FALSE(vm_.isDialogVisible());
    EXPECT_EQ(vm_.snapshotState().activeDialog, RecordDialogKind::None);
}

TEST_F(RecordingViewModelTest, DismissClosesDialogWithoutDiscarding) {
    session_.active = true;
    vm_.openDialog(RecordDialogKind::ConfirmCancel);
    vm_.dispatch(actions::Dismiss{});
    vm_.tick();

    EXPECT_EQ(session_.discardCalls, 0);
    EXPECT_FALSE(vm_.isDialogVisible());
    EXPECT_EQ(vm_.snapshotState().activeDialog, RecordDialogKind::None);
}

TEST_F(RecordingViewModelTest, SaveNameLoadsDefaultRetriesOnFailureAndClosesOnSuccess) {
    session_.pendingRecording = true;
    session_.pendingName      = "AutoClip_01";
    session_.saveResult       = false;

    vm_.openDialog(RecordDialogKind::SaveName);
    auto ui = vm_.snapshotState();
    EXPECT_EQ(ui.activeDialog, RecordDialogKind::SaveName);
    EXPECT_TRUE(ui.openPopupPending);
    EXPECT_EQ(ui.saveName, "AutoClip_01");

    vm_.dispatch(actions::MarkPopupOpened{});
    EXPECT_FALSE(vm_.snapshotState().openPopupPending);

    vm_.dispatch(actions::UpdateSaveName{"RenamedClip"});
    EXPECT_EQ(vm_.snapshotState().saveName, "RenamedClip");
    vm_.dispatch(actions::ConfirmSave{});
    vm_.tick();

    // Failed save keeps SaveName open and re-arms openPopupPending.
    ASSERT_EQ(session_.savedNames.size(), 1u);
    EXPECT_EQ(session_.savedNames.back(), "RenamedClip");
    EXPECT_TRUE(vm_.isDialogVisible());
    ui = vm_.snapshotState();
    EXPECT_EQ(ui.activeDialog, RecordDialogKind::SaveName);
    EXPECT_TRUE(ui.openPopupPending);
    EXPECT_EQ(ui.saveName, "RenamedClip");

    session_.saveResult = true;
    vm_.dispatch(actions::UpdateSaveName{"FinalClip"});
    vm_.dispatch(actions::ConfirmSave{});
    vm_.tick();

    ASSERT_EQ(session_.savedNames.size(), 2u);
    EXPECT_EQ(session_.savedNames.back(), "FinalClip");
    EXPECT_FALSE(vm_.isDialogVisible());
    EXPECT_EQ(vm_.snapshotState().activeDialog, RecordDialogKind::None);
}

TEST_F(RecordingViewModelTest, DeletePendingFlowSwitchesDialogsPreservesEditedNameAndDiscards) {
    session_.pendingRecording = true;
    session_.pendingName      = "DefaultName";

    vm_.dispatch(actions::OpenDialog{RecordDialogKind::SaveName});
    vm_.tick();
    EXPECT_EQ(vm_.snapshotState().activeDialog, RecordDialogKind::SaveName);
    EXPECT_EQ(vm_.snapshotState().saveName, "DefaultName");

    vm_.dispatch(actions::UpdateSaveName{"EditedBeforeDelete"});
    vm_.dispatch(actions::MarkPopupOpened{});
    vm_.dispatch(actions::RequestDeletePending{});
    vm_.tick();

    auto ui = vm_.snapshotState();
    EXPECT_EQ(ui.activeDialog, RecordDialogKind::ConfirmDelete);
    EXPECT_TRUE(ui.openPopupPending);

    vm_.dispatch(actions::MarkPopupOpened{});
    vm_.dispatch(actions::KeepPending{});
    vm_.tick();

    ui = vm_.snapshotState();
    EXPECT_EQ(ui.activeDialog, RecordDialogKind::SaveName);
    EXPECT_TRUE(ui.openPopupPending);
    EXPECT_EQ(ui.saveName, "EditedBeforeDelete");

    vm_.dispatch(actions::RequestDeletePending{});
    vm_.tick();
    EXPECT_EQ(vm_.snapshotState().activeDialog, RecordDialogKind::ConfirmDelete);

    vm_.dispatch(actions::ConfirmCancelOrDelete{});
    vm_.tick();
    EXPECT_EQ(session_.discardPendingCalls, 1);
    EXPECT_FALSE(vm_.isDialogVisible());
    EXPECT_EQ(vm_.snapshotState().activeDialog, RecordDialogKind::None);
}

TEST_F(RecordingViewModelTest, ClosesOpenDialogWhenSessionBecomesStaleReplayModeOrNull) {
    // ConfirmCancel closes without discarding when recording stops.
    session_.active = true;
    vm_.openDialog(RecordDialogKind::ConfirmCancel);
    session_.active = false;
    vm_.dispatch(actions::ConfirmCancelOrDelete{});
    vm_.tick();
    EXPECT_EQ(session_.discardCalls, 0);
    EXPECT_FALSE(vm_.isDialogVisible());

    // SaveName closes without saving when pending recording disappears.
    session_.pendingRecording = true;
    vm_.openDialog(RecordDialogKind::SaveName);
    session_.pendingRecording = false;
    vm_.dispatch(actions::ConfirmSave{});
    vm_.tick();
    EXPECT_TRUE(session_.savedNames.empty());
    EXPECT_FALSE(vm_.isDialogVisible());

    // ConfirmDelete closes when pending recording disappears.
    session_.pendingRecording = true;
    vm_.openDialog(RecordDialogKind::SaveName);
    vm_.dispatch(actions::RequestDeletePending{});
    vm_.tick();
    EXPECT_EQ(vm_.snapshotState().activeDialog, RecordDialogKind::ConfirmDelete);
    session_.pendingRecording = false;
    vm_.tick();
    EXPECT_FALSE(vm_.isDialogVisible());

    // Entering replay mode closes active dialog.
    session_.pendingRecording = true;
    session_.replayMode       = false;
    vm_.openDialog(RecordDialogKind::SaveName);
    EXPECT_TRUE(vm_.isDialogVisible());
    session_.replayMode = true;
    vm_.tick();
    EXPECT_FALSE(vm_.isDialogVisible());

    // setSession(nullptr) clears open dialog and queued pending actions.
    session_.replayMode = false;
    session_.active     = true;
    vm_.openDialog(RecordDialogKind::ConfirmCancel);
    vm_.dispatch(actions::ConfirmCancelOrDelete{});
    vm_.setSession(nullptr);
    EXPECT_FALSE(vm_.isDialogVisible());
    EXPECT_EQ(vm_.snapshotState().activeDialog, RecordDialogKind::None);

    vm_.setSession(&session_);
    vm_.tick();
    EXPECT_EQ(session_.discardCalls, 0);
}

} // namespace
} // namespace playback::state::recording
