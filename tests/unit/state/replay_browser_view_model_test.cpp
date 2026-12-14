#include "playback/state/browser/ReplayBrowserViewModel.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "testing/builders/test_data_builders.h"
#include "testing/test_framework.h"

namespace playback::state::browser {
namespace {

using playback::state::EditorAction;
using playback::state::EditorActionType;
using playback::testing::builders::makeSampleReplayItem;

class ReplayBrowserViewModelTest : public ::testing::Test {
protected:
    void SetUp() override {
        emitted_.clear();
        observed_version_in_submitter_ = 0;
        vm_.setDomainSubmitter([this](EditorAction act) {
            observed_version_in_submitter_ = vm_.store().version();
            emitted_.push_back(std::move(act));
        });

        auto snap      = std::make_shared<ReplayBrowserSnapshot>();
        snap->revision = 0;
        snap->replays  = {
            makeEntry("a.playback", "Alpha Run", "Overworld", 400, 300, 100, true),
            makeEntry("b.playback", "Beta Build", "Nether", 200, 100, 300, true),
            makeEntry("c.playback", "Corrupted", "End", 900, 500, 200, false),
        };
        domain_.visible  = true;
        domain_.snapshot = snap;
        vm_.syncDomainState(domain_);
    }

    static ReplayBrowserEntry makeEntry(
        std::string    id,
        std::string    name,
        std::string    world,
        int            ticks,
        std::uintmax_t size,
        std::int64_t   ageSec,
        bool           playable
    ) {
        ReplayBrowserEntry entry =
            makeSampleReplayItem(std::move(name), std::filesystem::path{"replays"} / id, ticks * 50);
        entry.replayId      = std::move(id);
        entry.worldName     = std::move(world);
        entry.totalTicks    = ticks;
        entry.durationTicks = ticks;
        entry.fileSize      = size;
        entry.lastModified  = std::filesystem::file_time_type{} + std::chrono::seconds(ageSec);
        entry.canOpen       = playable;
        return entry;
    }

    ReplayBrowserViewModel    vm_;
    ReplayBrowserState        domain_{};
    std::vector<EditorAction> emitted_;
    std::uint64_t             observed_version_in_submitter_{0};
};

TEST_F(ReplayBrowserViewModelTest, InitialSyncBuildsVisibleIndicesAndIgnoresDuplicateSync) {
    EXPECT_EQ(vm_.store().version(), 1ULL);
    EXPECT_EQ(vm_.uiState().replays().size(), 3u);
    ASSERT_EQ(vm_.uiState().visibleIndices.size(), 3u);

    // Default sort: LastModified descending -> b (300s), c (200s), a (100s).
    EXPECT_EQ(vm_.uiState().replays()[vm_.uiState().visibleIndices[0]].replayId, "b.playback");
    EXPECT_EQ(vm_.uiState().replays()[vm_.uiState().visibleIndices[1]].replayId, "c.playback");
    EXPECT_EQ(vm_.uiState().replays()[vm_.uiState().visibleIndices[2]].replayId, "a.playback");

    vm_.syncDomainState(domain_);
    EXPECT_EQ(vm_.store().version(), 1ULL);
}

TEST_F(ReplayBrowserViewModelTest, FiltersSearchesAndSortsReplays) {
    vm_.dispatch(actions::SetFilter{ReplayFilter::Playable});
    ASSERT_EQ(vm_.uiState().visibleIndices.size(), 2u);

    vm_.dispatch(actions::SetSearch{"nether"});
    ASSERT_EQ(vm_.uiState().visibleIndices.size(), 1u);
    EXPECT_EQ(vm_.uiState().replays()[vm_.uiState().visibleIndices[0]].replayId, "b.playback");

    vm_.dispatch(actions::SetSearch{});
    vm_.dispatch(actions::SetFilter{ReplayFilter::Broken});
    ASSERT_EQ(vm_.uiState().visibleIndices.size(), 1u);
    EXPECT_EQ(vm_.uiState().replays()[vm_.uiState().visibleIndices[0]].replayId, "c.playback");

    vm_.dispatch(actions::SetFilter{ReplayFilter::All});
    vm_.dispatch(actions::SetSort{BrowserSort::Duration, false});
    ASSERT_EQ(vm_.uiState().visibleIndices.size(), 3u);
    EXPECT_EQ(vm_.uiState().replays()[vm_.uiState().visibleIndices[0]].replayId, "b.playback");
    EXPECT_EQ(vm_.uiState().replays()[vm_.uiState().visibleIndices[1]].replayId, "a.playback");
    EXPECT_EQ(vm_.uiState().replays()[vm_.uiState().visibleIndices[2]].replayId, "c.playback");

    vm_.dispatch(actions::SetViewMode{BrowserViewMode::Details});
    EXPECT_EQ(vm_.uiState().viewMode, BrowserViewMode::Details);
}

TEST_F(ReplayBrowserViewModelTest, ManagesSingleToggleRangeSelectAllAndClearSelection) {
    vm_.dispatch(actions::SetSort{BrowserSort::ReplayName, false});
    // Ascending name order: a (0), b (1), c (2).
    vm_.dispatch(actions::SelectItem{"a.playback", 0, false, false});
    EXPECT_TRUE(vm_.uiState().isSelected("a.playback"));
    ASSERT_TRUE(vm_.uiState().selectedReplay().has_value());
    EXPECT_EQ((*vm_.uiState().selectedReplay())->replayId, "a.playback");

    vm_.dispatch(actions::SetDetailDrawerOpen{true});
    EXPECT_TRUE(vm_.uiState().detailDrawerOpen);

    // Range selection expands to multi-selection and closes single-item drawer.
    vm_.dispatch(actions::SelectItem{"c.playback", 2, false, true});
    EXPECT_EQ(vm_.uiState().selectedIds.size(), 3u);
    EXPECT_FALSE(vm_.uiState().detailDrawerOpen);
    EXPECT_FALSE(vm_.uiState().selectedReplay().has_value());

    // Toggle deselects c.playback.
    vm_.dispatch(actions::SelectItem{"c.playback", 2, true, false});
    EXPECT_EQ(vm_.uiState().selectedIds.size(), 2u);
    EXPECT_FALSE(vm_.uiState().isSelected("c.playback"));

    // ClearSelection resets everything.
    vm_.dispatch(actions::ClearSelection{});
    EXPECT_TRUE(vm_.uiState().selectedIds.empty());
    EXPECT_FALSE(vm_.uiState().selectionAnchor.has_value());

    // SelectAll selects all currently visible entries.
    vm_.dispatch(actions::SelectAll{});
    EXPECT_EQ(vm_.uiState().selectedIds.size(), 3u);
}

TEST_F(ReplayBrowserViewModelTest, RenameWorkflowTrimsNameRejectsBlankAndEmitsAfterStoreUpdate) {
    vm_.dispatch(actions::SelectItem{"a.playback", 0, false, false});
    vm_.dispatch(actions::OpenRenameDialog{});
    EXPECT_TRUE(vm_.uiState().renameDialogOpen);
    EXPECT_EQ(vm_.uiState().renameBuffer, "Alpha Run");

    vm_.dispatch(actions::SetRenameBuffer{"  Alpha Renamed  "});
    auto const versionBeforeRename = vm_.store().version();
    vm_.dispatch(actions::ConfirmRename{});

    EXPECT_FALSE(vm_.uiState().renameDialogOpen);
    ASSERT_EQ(emitted_.size(), 1u);
    EXPECT_EQ(observed_version_in_submitter_, versionBeforeRename + 1);
    EXPECT_EQ(emitted_.back().type, EditorActionType::RenameReplay);
    EXPECT_EQ(emitted_.back().replayId, "a.playback");
    EXPECT_EQ(emitted_.back().path, std::filesystem::path{"replays"} / "a.playback");
    EXPECT_EQ(emitted_.back().name, "Alpha Renamed");

    // Blank rename closes dialog without submitting a domain action.
    vm_.dispatch(actions::OpenRenameDialog{});
    vm_.dispatch(actions::SetRenameBuffer{"   \t "});
    vm_.dispatch(actions::ConfirmRename{});
    EXPECT_FALSE(vm_.uiState().renameDialogOpen);
    EXPECT_EQ(emitted_.size(), 1u);

    vm_.dispatch(actions::OpenRenameDialog{});
    EXPECT_TRUE(vm_.uiState().renameDialogOpen);
    vm_.dispatch(actions::CancelRename{});
    EXPECT_FALSE(vm_.uiState().renameDialogOpen);
}

TEST_F(ReplayBrowserViewModelTest, DeleteWorkflowHandlesCancelMultiSelectAndSingleSelect) {
    vm_.dispatch(actions::SelectAll{});
    vm_.dispatch(actions::OpenDeleteDialog{});
    EXPECT_TRUE(vm_.uiState().deleteDialogOpen);

    vm_.dispatch(actions::CancelDelete{});
    EXPECT_FALSE(vm_.uiState().deleteDialogOpen);
    EXPECT_TRUE(emitted_.empty());

    vm_.dispatch(actions::OpenDeleteDialog{});
    vm_.dispatch(actions::ConfirmDelete{});
    EXPECT_FALSE(vm_.uiState().deleteDialogOpen);
    ASSERT_EQ(emitted_.size(), 1u);
    EXPECT_EQ(emitted_.back().type, EditorActionType::DeleteReplays);
    EXPECT_EQ(emitted_.back().replayIds.size(), 3u);
    EXPECT_TRUE(emitted_.back().path.empty());

    // Single selection populates both replayIds and path and closes detail drawer.
    vm_.dispatch(actions::SelectItem{"b.playback", 0, false, false});
    vm_.dispatch(actions::SetDetailDrawerOpen{true});
    vm_.dispatch(actions::OpenDeleteDialog{});
    vm_.dispatch(actions::ConfirmDelete{});
    EXPECT_FALSE(vm_.uiState().detailDrawerOpen);
    ASSERT_EQ(emitted_.size(), 2u);
    EXPECT_EQ(emitted_.back().type, EditorActionType::DeleteReplays);
    EXPECT_EQ(emitted_.back().replayIds, std::vector<std::string>{"b.playback"});
    EXPECT_EQ(emitted_.back().path, std::filesystem::path{"replays"} / "b.playback");
}

TEST_F(ReplayBrowserViewModelTest, DispatchesOpenImportRefreshCloseAndPreferenceActions) {
    vm_.dispatch(actions::SelectItem{"b.playback", 0, false, false});
    vm_.dispatch(actions::OpenSelected{});
    ASSERT_EQ(emitted_.size(), 1u);
    EXPECT_EQ(emitted_.back().type, EditorActionType::OpenReplay);
    EXPECT_EQ(emitted_.back().replayId, "b.playback");

    vm_.dispatch(actions::OpenReplay{std::filesystem::path{"replays"} / "a.playback"});
    EXPECT_EQ(emitted_.back().type, EditorActionType::OpenReplay);
    EXPECT_EQ(emitted_.back().replayId, "a.playback");

    vm_.dispatch(actions::ShowInFolder{std::filesystem::path{"replays"} / "a.playback"});
    EXPECT_EQ(emitted_.back().type, EditorActionType::ShowReplayInFolder);
    EXPECT_EQ(emitted_.back().replayId, "a.playback");

    vm_.dispatch(actions::ImportReplayPath{std::filesystem::path{"incoming/test.playback"}});
    EXPECT_EQ(emitted_.back().type, EditorActionType::ImportReplay);
    EXPECT_EQ(emitted_.back().path, std::filesystem::path{"incoming/test.playback"});

    vm_.dispatch(actions::Refresh{});
    EXPECT_EQ(emitted_.back().type, EditorActionType::RefreshReplayBrowser);

    vm_.dispatch(actions::ClearError{});
    EXPECT_EQ(emitted_.back().type, EditorActionType::ClearReplayBrowserError);

    vm_.dispatch(actions::SetDisableServerResourcePacks{true});
    EXPECT_EQ(emitted_.back().type, EditorActionType::SetDisableServerResourcePacks);
    EXPECT_TRUE(emitted_.back().value);

    vm_.dispatch(actions::SetDetailDrawerOpen{true});
    vm_.dispatch(actions::Close{});
    EXPECT_FALSE(vm_.uiState().detailDrawerOpen);
    EXPECT_EQ(emitted_.back().type, EditorActionType::CloseReplayBrowser);
}

TEST_F(ReplayBrowserViewModelTest, SnapshotUpdatePrunesRemovedSelections) {
    vm_.dispatch(actions::SelectItem{"a.playback", 2, false, false});
    vm_.dispatch(actions::SelectItem{"b.playback", 0, true, false});
    EXPECT_EQ(vm_.uiState().selectedIds.size(), 2u);

    auto snap1       = std::make_shared<ReplayBrowserSnapshot>();
    snap1->revision  = 2;
    snap1->replays   = {makeEntry("a.playback", "Alpha Run", "Overworld", 400, 300, 100, true)};
    domain_.snapshot = snap1;
    vm_.syncDomainState(domain_);

    EXPECT_TRUE(vm_.uiState().isSelected("a.playback"));
    EXPECT_FALSE(vm_.uiState().isSelected("b.playback"));
    EXPECT_EQ(vm_.uiState().selectedIds.size(), 1u);
    ASSERT_TRUE(vm_.uiState().selectedReplay().has_value());
    EXPECT_EQ((*vm_.uiState().selectedReplay())->replayId, "a.playback");
}

TEST_F(ReplayBrowserViewModelTest, NormalizeReplayBaseNameTrimsAndStripsSingleExtensionCaseInsensitively) {
    EXPECT_EQ(ReplayBrowserViewModel::normalizeReplayBaseName("  Alpha Run  "), "Alpha Run");
    EXPECT_EQ(ReplayBrowserViewModel::normalizeReplayBaseName("  Alpha Run.playback  "), "Alpha Run");
    EXPECT_EQ(ReplayBrowserViewModel::normalizeReplayBaseName("Beta.PLAYBACK"), "Beta");
    EXPECT_EQ(ReplayBrowserViewModel::normalizeReplayBaseName("Gamma.Playback.playback"), "Gamma.Playback");
    EXPECT_EQ(ReplayBrowserViewModel::normalizeReplayBaseName("   .playback  "), "");
}

TEST_F(ReplayBrowserViewModelTest, RenameInlineErrorDetectsBlankDuplicateAndAllowsSelf) {
    vm_.dispatch(actions::SelectItem{"a.playback", 0, false, false});
    vm_.dispatch(actions::OpenRenameDialog{});

    // Keeping the selected replay's own name (ignoring case and .playback suffix) is valid.
    vm_.dispatch(actions::SetRenameBuffer{"  alpha run.PLAYBACK "});
    EXPECT_TRUE(vm_.renameInlineError().empty());

    // Blank or extension-only input reports the empty-name error key.
    vm_.dispatch(actions::SetRenameBuffer{"  \t .playback  "});
    EXPECT_EQ(vm_.renameInlineError(), "playback.replayBrowser.renameEmptyError");

    // Colliding case-insensitively with another replay reports the duplicate error key.
    vm_.dispatch(actions::SetRenameBuffer{"beta build.Playback"});
    EXPECT_EQ(vm_.renameInlineError(), "playback.replayBrowser.renameDuplicateError");

    vm_.dispatch(actions::SetRenameBuffer{"Unique Name"});
    EXPECT_TRUE(vm_.renameInlineError().empty());
}

} // namespace
} // namespace playback::state::browser
