#include "ReplayBrowserViewModel.h"

#include <algorithm>
#include <cctype>
#include <utility>

namespace playback::state::browser {

namespace {

[[nodiscard]] std::string_view trimView(std::string_view text) noexcept {
    auto isSpace = [](char ch) noexcept { return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n'; };
    while (!text.empty() && isSpace(text.front())) text.remove_prefix(1);
    while (!text.empty() && isSpace(text.back())) text.remove_suffix(1);
    return text;
}

[[nodiscard]] int compareText(std::string_view left, std::string_view right) {
    auto lower = [](std::string_view value) {
        std::string result(value);
        std::transform(result.begin(), result.end(), result.begin(), [](unsigned char ch) {
            return static_cast<char>(std::tolower(ch));
        });
        return result;
    };
    auto const normalizedLeft  = lower(left);
    auto const normalizedRight = lower(right);
    if (normalizedLeft < normalizedRight) return -1;
    if (normalizedLeft > normalizedRight) return 1;
    return 0;
}

[[nodiscard]] std::string pathToUtf8String(std::filesystem::path const& path) {
    auto const u8 = path.u8string();
    return std::string(reinterpret_cast<char const*>(u8.data()), u8.size());
}

[[nodiscard]] state::EditorAction makeDomainAction(state::EditorActionType type) {
    state::EditorAction action{};
    action.type = type;
    return action;
}

[[nodiscard]] state::ReplayBrowserEntry const*
findByPath(std::vector<state::ReplayBrowserEntry> const& items, std::filesystem::path const& path) noexcept {
    auto const it = std::find_if(items.begin(), items.end(), [&](state::ReplayBrowserEntry const& entry) {
        return entry.path == path;
    });
    return it == items.end() ? nullptr : &*it;
}

[[nodiscard]] std::string computeRenameInlineError(ReplayBrowserUiState const& s) {
    auto normalized = ReplayBrowserViewModel::normalizeReplayBaseName(s.renameBuffer);
    // Match the filename sanitization used by ReplayLibrary::renameReplay.
    std::erase_if(normalized, [](char ch) {
        return std::string_view("/\\:*?\"<>|").find(ch) != std::string_view::npos;
    });
    while (!normalized.empty() && (normalized.back() == '.' || normalized.back() == ' ')) normalized.pop_back();
    if (normalized.empty()) {
        return "playback.replayBrowser.renameEmptyError";
    }
    auto const selected = s.selectedReplay();
    auto const filename = normalized + ".playback";
    for (auto const& entry : s.replays()) {
        if (selected && &entry == *selected) {
            continue;
        }
        std::string const otherBase = ReplayBrowserViewModel::normalizeReplayBaseName(entry.displayName());
        if (compareText(otherBase, normalized) == 0 || compareText(pathToUtf8String(entry.path.stem()), normalized) == 0
            || compareText(entry.replayId, filename) == 0) {
            return "playback.replayBrowser.renameDuplicateError";
        }
    }
    return {};
}

void rebuildVisible(ReplayBrowserUiState& s) {
    auto const& items = s.replays();
    s.visibleIndices.clear();
    s.visibleIndices.reserve(items.size());
    for (std::size_t index = 0; index < items.size(); ++index) {
        auto const& replay = items[index];
        bool        pass   = replay.matches(s.searchQuery);
        if (pass && s.filter == ReplayFilter::Playable) pass = replay.canOpen;
        if (pass && s.filter == ReplayFilter::Broken) pass = !replay.canOpen;
        if (pass) s.visibleIndices.push_back(index);
    }

    auto less = [&](std::size_t leftIndex, std::size_t rightIndex) {
        auto const& left  = items[leftIndex];
        auto const& right = items[rightIndex];
        int         result{};
        switch (s.sortBy) {
        case BrowserSort::ReplayName:
            result = compareText(left.displayName(), right.displayName());
            break;
        case BrowserSort::WorldName:
            result = compareText(left.worldName, right.worldName);
            break;
        case BrowserSort::Duration: {
            auto const leftTicks  = left.totalTicks > 0 ? left.totalTicks : left.durationTicks;
            auto const rightTicks = right.totalTicks > 0 ? right.totalTicks : right.durationTicks;
            result                = leftTicks < rightTicks ? -1 : leftTicks > rightTicks ? 1 : 0;
            break;
        }
        case BrowserSort::FileSize:
            result = left.fileSize < right.fileSize ? -1 : left.fileSize > right.fileSize ? 1 : 0;
            break;
        case BrowserSort::LastModified:
        default:
            result = left.lastModified < right.lastModified ? -1 : left.lastModified > right.lastModified ? 1 : 0;
            break;
        }
        if (result == 0) result = compareText(left.replayId, right.replayId);
        return s.sortDescending ? result > 0 : result < 0;
    };
    std::stable_sort(s.visibleIndices.begin(), s.visibleIndices.end(), less);
}

template <typename... Ts>
struct Overloaded : Ts... {
    using Ts::operator()...;
};

template <typename... Ts>
Overloaded(Ts...) -> Overloaded<Ts...>;

} // namespace

std::vector<state::ReplayBrowserEntry> const& ReplayBrowserUiState::replays() const noexcept {
    static std::vector<state::ReplayBrowserEntry> const empty;
    return domain.snapshot ? domain.snapshot->replays : empty;
}

std::optional<state::ReplayBrowserEntry const*> ReplayBrowserUiState::selectedReplay() const noexcept {
    if (selectedIds.size() != 1) return std::nullopt;
    auto const& items  = replays();
    auto const& target = *selectedIds.begin();
    auto const  it     = std::find_if(items.begin(), items.end(), [&](state::ReplayBrowserEntry const& replay) {
        return replay.replayId == target;
    });
    return it == items.end() ? std::nullopt : std::optional<state::ReplayBrowserEntry const*>{&*it};
}

std::vector<std::filesystem::path> ReplayBrowserUiState::selectedPaths() const {
    std::vector<std::filesystem::path> paths;
    if (selectedIds.empty()) return paths;
    auto const& items = replays();
    paths.reserve(selectedIds.size());
    for (auto const& item : items) {
        if (selectedIds.contains(item.replayId)) {
            paths.push_back(item.path);
        }
    }
    return paths;
}

bool ReplayBrowserUiState::isSelected(std::string_view replayId) const noexcept {
    if (selectedIds.empty()) return false;
    if (selectedIds.size() <= 32) {
        for (auto const& id : selectedIds) {
            if (id == replayId) return true;
        }
        return false;
    }
    try {
        return selectedIds.contains(std::string(replayId));
    } catch (...) {
        return false;
    }
}

ReplayBrowserViewModel::ReplayBrowserViewModel(SubmitDomainAction submitDomainAction)
    : mSubmitDomainAction(std::move(submitDomainAction)) {}

void ReplayBrowserViewModel::setDomainSubmitter(SubmitDomainAction submitDomainAction) {
    mSubmitDomainAction = std::move(submitDomainAction);
}

void ReplayBrowserViewModel::syncDomainState(state::ReplayBrowserState const& domain) {
    mStore.update([&](ReplayBrowserUiState& s) {
        std::uint64_t const revision = domain.snapshot ? domain.snapshot->revision : 0;
        bool const snapshotChanged =
            !mHasSyncedSnapshot || revision != s.snapshotRevision || s.domain.snapshot != domain.snapshot;
        bool const domainMetaChanged = s.domain.visible != domain.visible || s.domain.operation != domain.operation
                                    || s.domain.error != domain.error;

        if (!snapshotChanged && !domainMetaChanged) {
            return false;
        }

        s.domain = domain;
        if (!domain.visible) {
            s.detailDrawerOpen = false;
        }

        if (snapshotChanged) {
            mHasSyncedSnapshot = true;
            s.snapshotRevision = revision;

            std::unordered_set<std::string_view> present;
            for (auto const& replay : s.replays()) {
                present.insert(replay.replayId);
            }
            std::erase_if(s.selectedIds, [&](std::string const& id) { return !present.contains(id); });

            s.selectionAnchor.reset();
            s.deleteDialogOpen = false;
            if (s.selectedIds.size() != 1) {
                s.detailDrawerOpen = false;
                s.renameDialogOpen = false;
            }
            rebuildVisible(s);
        }

        return true;
    });
}

void ReplayBrowserViewModel::dispatch(ReplayBrowserAction const& action) {
    std::optional<state::EditorAction> pendingDomainAction;

    mStore.update([&](ReplayBrowserUiState& s) {
        return std::visit(
            Overloaded{
                [&](actions::SetSearch const& act) {
                    if (s.searchQuery == act.query) return false;
                    s.searchQuery = act.query;
                    s.selectionAnchor.reset();
                    rebuildVisible(s);
                    return true;
                },
                [&](actions::SetFilter const& act) {
                    if (s.filter == act.filter) return false;
                    s.filter = act.filter;
                    s.selectionAnchor.reset();
                    rebuildVisible(s);
                    return true;
                },
                [&](actions::SetSort const& act) {
                    if (s.sortBy == act.sortBy && s.sortDescending == act.descending) return false;
                    s.sortBy         = act.sortBy;
                    s.sortDescending = act.descending;
                    s.selectionAnchor.reset();
                    rebuildVisible(s);
                    return true;
                },
                [&](actions::SetViewMode const& act) {
                    if (s.viewMode == act.viewMode) return false;
                    s.viewMode = act.viewMode;
                    return true;
                },
                [&](actions::SelectItem const& act) {
                    auto const& items = s.replays();
                    if (act.range && s.selectionAnchor && *s.selectionAnchor < s.visibleIndices.size()
                        && act.visibleIndex < s.visibleIndices.size()) {
                        auto const first = std::min(*s.selectionAnchor, act.visibleIndex);
                        auto const last  = std::max(*s.selectionAnchor, act.visibleIndex);
                        for (auto index = first; index <= last; ++index) {
                            auto const itemIdx = s.visibleIndices[index];
                            if (itemIdx < items.size()) {
                                s.selectedIds.insert(items[itemIdx].replayId);
                            }
                        }
                    } else if (act.toggle) {
                        if (!s.selectedIds.erase(act.replayId)) {
                            s.selectedIds.insert(act.replayId);
                        }
                        s.selectionAnchor = act.visibleIndex;
                    } else {
                        s.selectedIds     = {act.replayId};
                        s.selectionAnchor = act.visibleIndex;
                    }

                    if (s.selectedIds.size() != 1) {
                        s.detailDrawerOpen = false;
                        s.renameDialogOpen = false;
                    }
                    return true;
                },
                [&](actions::SelectAll const&) {
                    auto const& items = s.replays();
                    s.selectedIds.clear();
                    for (std::size_t idx : s.visibleIndices) {
                        if (idx < items.size()) {
                            s.selectedIds.insert(items[idx].replayId);
                        }
                    }
                    if (!s.visibleIndices.empty()) {
                        s.selectionAnchor = 0;
                    } else {
                        s.selectionAnchor.reset();
                    }
                    if (s.selectedIds.size() != 1) {
                        s.detailDrawerOpen = false;
                        s.renameDialogOpen = false;
                    }
                    return true;
                },
                [&](actions::ClearSelection const&) {
                    if (s.selectedIds.empty() && !s.selectionAnchor && !s.detailDrawerOpen && !s.deleteDialogOpen
                        && !s.renameDialogOpen) {
                        return false;
                    }
                    s.selectedIds.clear();
                    s.selectionAnchor.reset();
                    s.detailDrawerOpen = false;
                    s.deleteDialogOpen = false;
                    s.renameDialogOpen = false;
                    return true;
                },
                [&](actions::SetDetailDrawerOpen const& act) {
                    bool const nextOpen = act.open && (s.selectedIds.size() == 1);
                    if (s.detailDrawerOpen == nextOpen) return false;
                    s.detailDrawerOpen = nextOpen;
                    return true;
                },
                [&](actions::OpenRenameDialog const&) {
                    auto const replay = s.selectedReplay();
                    if (!replay || !(*replay)->canOpen) return false;
                    s.renameBuffer     = normalizeReplayBaseName((*replay)->displayName());
                    s.renameDialogOpen = true;
                    return true;
                },
                [&](actions::SetRenameBuffer const& act) {
                    if (s.renameBuffer == act.text) return false;
                    s.renameBuffer = act.text;
                    return true;
                },
                [&](actions::ConfirmRename const&) {
                    bool const wasOpen = s.renameDialogOpen;
                    s.renameDialogOpen = false;

                    auto const        replay     = s.selectedReplay();
                    std::string const normalized = normalizeReplayBaseName(s.renameBuffer);
                    std::string const errorKey   = computeRenameInlineError(s);
                    if (replay && (*replay)->canOpen && errorKey.empty()) {
                        auto domainAct      = makeDomainAction(state::EditorActionType::RenameReplay);
                        domainAct.replayId  = (*replay)->replayId;
                        domainAct.path      = (*replay)->path;
                        domainAct.name      = normalized;
                        pendingDomainAction = std::move(domainAct);
                    }
                    return wasOpen || pendingDomainAction.has_value();
                },
                [&](actions::CancelRename const&) {
                    if (!s.renameDialogOpen) return false;
                    s.renameDialogOpen = false;
                    return true;
                },
                [&](actions::OpenDeleteDialog const&) {
                    if (s.selectedIds.empty() || s.deleteDialogOpen) return false;
                    s.deleteDialogOpen = true;
                    return true;
                },
                [&](actions::ConfirmDelete const&) {
                    bool const changed = s.deleteDialogOpen || s.detailDrawerOpen || !s.selectedIds.empty();
                    if (!s.selectedIds.empty()) {
                        auto domainAct = makeDomainAction(state::EditorActionType::DeleteReplays);
                        for (auto const& item : s.replays()) {
                            if (s.selectedIds.contains(item.replayId)) {
                                domainAct.replayIds.push_back(item.replayId);
                            }
                        }
                        if (domainAct.replayIds.empty()) {
                            domainAct.replayIds.assign(s.selectedIds.begin(), s.selectedIds.end());
                        }
                        auto const paths = s.selectedPaths();
                        if (paths.size() == 1) {
                            domainAct.path = paths.front();
                        }
                        pendingDomainAction = std::move(domainAct);
                    }
                    s.deleteDialogOpen = false;
                    s.detailDrawerOpen = false;
                    return changed;
                },
                [&](actions::CancelDelete const&) {
                    if (!s.deleteDialogOpen) return false;
                    s.deleteDialogOpen = false;
                    return true;
                },
                [&](actions::OpenReplay const& act) {
                    if (act.path.empty()) return false;
                    bool const drawerWasOpen = s.detailDrawerOpen;
                    s.detailDrawerOpen       = false;
                    auto domainAct           = makeDomainAction(state::EditorActionType::OpenReplay);
                    domainAct.path           = act.path;
                    if (auto const* entry = findByPath(s.replays(), act.path)) {
                        domainAct.replayId = entry->replayId;
                    }
                    pendingDomainAction = std::move(domainAct);
                    return drawerWasOpen;
                },
                [&](actions::OpenSelected const&) {
                    auto const replay = s.selectedReplay();
                    if (!replay || !(*replay)->canOpen) return false;
                    bool const drawerWasOpen = s.detailDrawerOpen;
                    s.detailDrawerOpen       = false;
                    auto domainAct           = makeDomainAction(state::EditorActionType::OpenReplay);
                    domainAct.path           = (*replay)->path;
                    domainAct.replayId       = (*replay)->replayId;
                    pendingDomainAction      = std::move(domainAct);
                    return drawerWasOpen;
                },
                [&](actions::Refresh const&) {
                    pendingDomainAction = makeDomainAction(state::EditorActionType::RefreshReplayBrowser);
                    return false;
                },
                [&](actions::Close const&) {
                    bool const changed = s.detailDrawerOpen || s.deleteDialogOpen || s.renameDialogOpen;
                    s.detailDrawerOpen = false;
                    s.deleteDialogOpen = false;
                    s.renameDialogOpen = false;
                    pendingDomainAction = makeDomainAction(state::EditorActionType::CloseReplayBrowser);
                    return changed;
                },
                [&](actions::ShowInFolder const& act) {
                    if (act.path.empty()) return false;
                    auto domainAct = makeDomainAction(state::EditorActionType::ShowReplayInFolder);
                    domainAct.path = act.path;
                    if (auto const* entry = findByPath(s.replays(), act.path)) {
                        domainAct.replayId = entry->replayId;
                    } else {
                        domainAct.replayId = pathToUtf8String(act.path.filename());
                    }
                    pendingDomainAction = std::move(domainAct);
                    return false;
                },
                [&](actions::ImportReplayPath const& act) {
                    if (act.path.empty()) return false;
                    auto domainAct      = makeDomainAction(state::EditorActionType::ImportReplay);
                    domainAct.path      = act.path;
                    pendingDomainAction = std::move(domainAct);
                    return false;
                },
                [&](actions::ClearError const&) {
                    pendingDomainAction = makeDomainAction(state::EditorActionType::ClearReplayBrowserError);
                    return false;
                },
                [&](actions::SetDisableServerResourcePacks const& act) {
                    auto domainAct      = makeDomainAction(state::EditorActionType::SetDisableServerResourcePacks);
                    domainAct.value     = act.disabled;
                    pendingDomainAction = std::move(domainAct);
                    return false;
                },
            },
            action
        );
    });

    if (pendingDomainAction && mSubmitDomainAction) {
        mSubmitDomainAction(std::move(*pendingDomainAction));
    }
}

ReplayBrowserUiState const& ReplayBrowserViewModel::uiState() const noexcept { return mStore.value(); }

core::util::StateStore<ReplayBrowserUiState> const& ReplayBrowserViewModel::store() const noexcept { return mStore; }

std::string ReplayBrowserViewModel::normalizeReplayBaseName(std::string_view raw) {
    std::string_view           trimmed = trimView(raw);
    constexpr std::string_view kSuffix = ".playback";
    if (trimmed.size() >= kSuffix.size()) {
        std::string_view const tail = trimmed.substr(trimmed.size() - kSuffix.size());
        if (compareText(tail, kSuffix) == 0) {
            trimmed.remove_suffix(kSuffix.size());
            trimmed = trimView(trimmed);
        }
    }
    return std::string(trimmed);
}

std::string ReplayBrowserViewModel::renameInlineError() const { return computeRenameInlineError(mStore.value()); }

} // namespace playback::state::browser
