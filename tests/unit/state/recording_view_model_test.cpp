#include "playback/state/RecordingViewModel.h"

#include "fakes/FakeGame.h"
#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/recording/Recorder.h"
#include "playback/utils/PathUtf8.h"
#include "testing/scoped_temp_dir.h"
#include "testing/test_framework.h"

#include <filesystem>
#include <fstream>

namespace playback::state::recording {
namespace {

class RecordingViewModelTest : public ::testing::Test {
protected:
    testing::ScopedTempDir        dir_;
    game::fake::ScopedFakeContext ctx_;
    game::StoragePaths previous_ = std::get<game::StoragePaths>(game::system::storagePaths(game::activeContext()));
    core::recording::Recorder session_{ctx_, dir_.child("replays")};
    RecordingViewModel        vm_{&session_};
    game::SessionState        world_;
    uint64_t                  tick_{};

    void SetUp() override {
        game::fake::setStoragePaths(
            game::activeContext(),
            {core::util::pathToUtf8(dir_.path()), core::util::pathToUtf8(dir_.child("replays"))}
        );
        game::fake::setGameVersion(ctx_, "1.26.60");
        game::fake::setAllCapabilitiesAvailable(ctx_, true);
        auto caps                  = game::client::capabilities(ctx_);
        caps.asyncExport.available = caps.frameCapture.available = caps.persistentChunks.available = false;
        game::fake::setCapabilities(ctx_, caps);
        world_.guard        = {1, 42, 0};
        world_.connectionId = 5;
        world_.inWorld = world_.worldReady = world_.networkReady = true;
        world_.playerAvailable = world_.clientAvailable = world_.readyToRender = true;
        world_.worldName                                                       = "Recording";
        world_.localIdentityTrusted                                            = true;
        world_.localActorId                                                    = 42;
        world_.localRuntimeId                                                  = 7;
        game::fake::setSessionState(ctx_, world_);
        game::fake::RecordingInputs inputs;
        inputs.protocolVersion = 944;
        inputs.itemRegistry    = std::string("\x01\x0fminecraft:stone\x01\0\0\0\x0a\0\0", 24);
        core::format::PersistentChunkColumn column;
        column.dimensionId                     = 0;
        column.biomesAndBorders                = "biomes";
        column.subChunks.emplace_back().allAir = true;
        auto const packets                     = core::protocol::encodePersistentChunkPackets(column);
        inputs
            .columns[{
                0,
                0
        }]
            .data = {
            {core::protocol::PacketIds::FullChunkData, packets.levelChunkPayload},
            {{core::protocol::PacketIds::SubChunkPacket, packets.subChunkPayload}},
            core::format::encodePersistentChunkColumn(column)
        };
        game::PlayerPose pose{1.f, 64.f, 2.f, 90.f, 0.f, 75.f, true};
        pose.hasPosition = pose.hasRotation = pose.hasFov = true;
        inputs.playerPose                                 = pose;
        inputs.localActor                                 = game::ActorState{
                                            .uniqueId    = 42,
                                            .runtimeId   = 7,
                                            .typeId      = "minecraft:player",
                                            .displayName = "Local",
                                            .position    = {1.f, 64.f, 2.f},
                                            .isPlayer    = true
        };
        game::fake::setRecordingInputs(ctx_, inputs);
        session_.onSessionChanged(world_);
        session_.onTick({0, 0.05, 0, world_.guard, {}});
    }

    void TearDown() override {
        session_.discard();
        session_.discardPendingRecording();
        game::fake::setStoragePaths(game::activeContext(), previous_);
    }

    void stagePending() {
        std::string error;
        ASSERT_TRUE(session_.startRecording(&error)) << error;
        ++tick_;
        session_.onTick({tick_, 0.05, static_cast<int64_t>(tick_) * 50'000'000, world_.guard, {}});
        ASSERT_TRUE(session_.finishToPending(&error)) << error;
        ASSERT_TRUE(session_.hasPendingRecording());
    }
};

TEST_F(RecordingViewModelTest, ConfirmCancelCallsDiscardAndClosesDialog) {
    ASSERT_TRUE(session_.startRecording());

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
    EXPECT_TRUE(session_.isActive());

    vm_.tick();
    EXPECT_FALSE(session_.isActive());
    EXPECT_FALSE(vm_.isDialogVisible());
    EXPECT_EQ(vm_.snapshotState().activeDialog, RecordDialogKind::None);
}

TEST_F(RecordingViewModelTest, DismissClosesDialogWithoutDiscarding) {
    ASSERT_TRUE(session_.startRecording());
    vm_.openDialog(RecordDialogKind::ConfirmCancel);
    vm_.dispatch(actions::Dismiss{});
    vm_.tick();

    EXPECT_TRUE(session_.isActive());
    EXPECT_FALSE(vm_.isDialogVisible());
    EXPECT_EQ(vm_.snapshotState().activeDialog, RecordDialogKind::None);
}

TEST_F(RecordingViewModelTest, SaveNameLoadsDefaultRetriesOnFailureAndClosesOnSuccess) {
    stagePending();
    auto const blocked = dir_.child("blocked");
    ASSERT_TRUE(std::ofstream(blocked).good());
    session_.setReplaysDirectory(blocked);

    vm_.openDialog(RecordDialogKind::SaveName);
    auto ui = vm_.snapshotState();
    EXPECT_EQ(ui.activeDialog, RecordDialogKind::SaveName);
    EXPECT_TRUE(ui.openPopupPending);
    EXPECT_FALSE(ui.saveName.empty());
    EXPECT_EQ(ui.saveName, session_.pendingRecordingName());

    vm_.dispatch(actions::MarkPopupOpened{});
    EXPECT_FALSE(vm_.snapshotState().openPopupPending);

    vm_.dispatch(actions::UpdateSaveName{"RenamedClip"});
    EXPECT_EQ(vm_.snapshotState().saveName, "RenamedClip");
    vm_.dispatch(actions::ConfirmSave{});
    vm_.tick();

    // Failed save keeps SaveName open and re-arms openPopupPending.
    EXPECT_TRUE(session_.hasPendingRecording());
    EXPECT_EQ(session_.exportStatus().state, core::recording::RecordingExportState::Failed);
    EXPECT_TRUE(vm_.isDialogVisible());
    ui = vm_.snapshotState();
    EXPECT_EQ(ui.activeDialog, RecordDialogKind::SaveName);
    EXPECT_TRUE(ui.openPopupPending);
    EXPECT_EQ(ui.saveName, "RenamedClip");

    session_.setReplaysDirectory(dir_.child("replays"));
    vm_.dispatch(actions::UpdateSaveName{"FinalClip"});
    vm_.dispatch(actions::ConfirmSave{});
    vm_.tick();

    EXPECT_FALSE(session_.hasPendingRecording());
    EXPECT_EQ(session_.lastSavedPath().stem().string(), "FinalClip");
    EXPECT_TRUE(std::filesystem::is_regular_file(session_.lastSavedPath()));
    EXPECT_FALSE(vm_.isDialogVisible());
    EXPECT_EQ(vm_.snapshotState().activeDialog, RecordDialogKind::None);
}

TEST_F(RecordingViewModelTest, DeletePendingFlowSwitchesDialogsPreservesEditedNameAndDiscards) {
    stagePending();

    vm_.dispatch(actions::OpenDialog{RecordDialogKind::SaveName});
    vm_.tick();
    EXPECT_EQ(vm_.snapshotState().activeDialog, RecordDialogKind::SaveName);
    EXPECT_EQ(vm_.snapshotState().saveName, session_.pendingRecordingName());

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
    EXPECT_FALSE(session_.hasPendingRecording());
    EXPECT_FALSE(vm_.isDialogVisible());
    EXPECT_EQ(vm_.snapshotState().activeDialog, RecordDialogKind::None);
}

TEST_F(RecordingViewModelTest, ClosesOpenDialogWhenSessionBecomesStaleReplayModeOrNull) {
    // ConfirmCancel closes without discarding when recording stops.
    ASSERT_TRUE(session_.startRecording());
    vm_.openDialog(RecordDialogKind::ConfirmCancel);
    session_.discard();
    vm_.dispatch(actions::ConfirmCancelOrDelete{});
    vm_.tick();
    EXPECT_FALSE(session_.isActive());
    EXPECT_FALSE(vm_.isDialogVisible());

    // SaveName closes without saving when pending recording disappears.
    stagePending();
    vm_.openDialog(RecordDialogKind::SaveName);
    session_.discardPendingRecording();
    vm_.dispatch(actions::ConfirmSave{});
    vm_.tick();
    EXPECT_TRUE(session_.lastSavedPath().empty());
    EXPECT_FALSE(vm_.isDialogVisible());

    // ConfirmDelete closes when pending recording disappears.
    stagePending();
    vm_.openDialog(RecordDialogKind::SaveName);
    vm_.dispatch(actions::RequestDeletePending{});
    vm_.tick();
    EXPECT_EQ(vm_.snapshotState().activeDialog, RecordDialogKind::ConfirmDelete);
    session_.discardPendingRecording();
    vm_.tick();
    EXPECT_FALSE(vm_.isDialogVisible());

    // Entering replay mode closes active dialog.
    stagePending();
    vm_.openDialog(RecordDialogKind::SaveName);
    EXPECT_TRUE(vm_.isDialogVisible());
    world_.replayPreview = true;
    game::fake::setSessionState(ctx_, world_);
    vm_.tick();
    EXPECT_FALSE(vm_.isDialogVisible());

    // setSession(nullptr) clears open dialog and queued pending actions.
    world_.replayPreview = false;
    game::fake::setSessionState(ctx_, world_);
    session_.discardPendingRecording();
    ASSERT_TRUE(session_.startRecording());
    vm_.openDialog(RecordDialogKind::ConfirmCancel);
    vm_.dispatch(actions::ConfirmCancelOrDelete{});
    vm_.setSession(nullptr);
    EXPECT_FALSE(vm_.isDialogVisible());
    EXPECT_EQ(vm_.snapshotState().activeDialog, RecordDialogKind::None);

    vm_.setSession(&session_);
    vm_.tick();
    EXPECT_TRUE(session_.isActive());
}

} // namespace
} // namespace playback::state::recording
