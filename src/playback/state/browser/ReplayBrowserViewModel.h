#pragma once

#include "playback/core/util/StateStore.h"
#include "playback/state/EditorAction.h"
#include "playback/state/ReplayBrowserState.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <variant>
#include <vector>

namespace playback::state::browser {

enum class ReplayFilter : std::uint8_t { All, Playable, Broken };
enum class BrowserSort : std::uint8_t { LastModified, ReplayName, WorldName, Duration, FileSize };
enum class BrowserViewMode : std::uint8_t { Grid, Details };

struct ReplayBrowserUiState {
    state::ReplayBrowserState     domain{};
    std::uint64_t                 snapshotRevision{0};
    std::vector<std::size_t>      visibleIndices;
    std::unordered_set<std::string> selectedIds;
    std::optional<std::size_t>    selectionAnchor;
    std::string                   searchQuery;
    BrowserSort                   sortBy{BrowserSort::LastModified};
    bool                          sortDescending{true};
    ReplayFilter                  filter{ReplayFilter::All};
    BrowserViewMode               viewMode{BrowserViewMode::Grid};
    bool                          detailDrawerOpen{false};
    bool                          deleteDialogOpen{false};
    bool                          renameDialogOpen{false};
    std::string                   renameBuffer;

    [[nodiscard]] std::vector<state::ReplayBrowserEntry> const&   replays() const noexcept;
    [[nodiscard]] std::optional<state::ReplayBrowserEntry const*> selectedReplay() const noexcept;
    [[nodiscard]] std::vector<std::filesystem::path>              selectedPaths() const;
    [[nodiscard]] bool                                            isSelected(std::string_view replayId) const noexcept;
};

namespace actions {

struct SetSearch {
    std::string query;
};

struct SetFilter {
    ReplayFilter filter{ReplayFilter::All};
};

struct SetSort {
    BrowserSort sortBy{BrowserSort::LastModified};
    bool        descending{true};
};

struct SetViewMode {
    BrowserViewMode viewMode{BrowserViewMode::Grid};
};

struct SelectItem {
    std::string replayId;
    std::size_t visibleIndex{0};
    bool        toggle{false};
    bool        range{false};
};

struct SelectAll {};
struct ClearSelection {};

struct SetDetailDrawerOpen {
    bool open{false};
};

struct OpenRenameDialog {};

struct SetRenameBuffer {
    std::string text;
};

struct ConfirmRename {};
struct CancelRename {};

struct OpenDeleteDialog {};
struct ConfirmDelete {};
struct CancelDelete {};

struct OpenReplay {
    std::filesystem::path path;
};

struct OpenSelected {};
struct Refresh {};
struct Close {};

struct ShowInFolder {
    std::filesystem::path path;
};

struct ImportReplayPath {
    std::filesystem::path path;
};

struct ClearError {};

struct SetDisableServerResourcePacks {
    bool disabled{false};
};

} // namespace actions

using ReplayBrowserAction = std::variant<
    actions::SetSearch,
    actions::SetFilter,
    actions::SetSort,
    actions::SetViewMode,
    actions::SelectItem,
    actions::SelectAll,
    actions::ClearSelection,
    actions::SetDetailDrawerOpen,
    actions::OpenRenameDialog,
    actions::SetRenameBuffer,
    actions::ConfirmRename,
    actions::CancelRename,
    actions::OpenDeleteDialog,
    actions::ConfirmDelete,
    actions::CancelDelete,
    actions::OpenReplay,
    actions::OpenSelected,
    actions::Refresh,
    actions::Close,
    actions::ShowInFolder,
    actions::ImportReplayPath,
    actions::ClearError,
    actions::SetDisableServerResourcePacks>;

class ReplayBrowserViewModel {
public:
    using SubmitDomainAction = std::function<void(state::EditorAction)>;

    explicit ReplayBrowserViewModel(SubmitDomainAction submitDomainAction = {});

    void setDomainSubmitter(SubmitDomainAction submitDomainAction);
    void syncDomainState(state::ReplayBrowserState const& domain);
    void dispatch(ReplayBrowserAction const& action);

    [[nodiscard]] ReplayBrowserUiState const&                         uiState() const noexcept;
    [[nodiscard]] core::util::StateStore<ReplayBrowserUiState> const& store() const noexcept;

    [[nodiscard]] static std::string normalizeReplayBaseName(std::string_view raw);
    [[nodiscard]] std::string        renameInlineError() const;

private:
    SubmitDomainAction                           mSubmitDomainAction;
    core::util::StateStore<ReplayBrowserUiState> mStore{};
    bool                                         mHasSyncedSnapshot{false};
};

} // namespace playback::state::browser
