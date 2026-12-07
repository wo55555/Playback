#pragma once

#include "playback/core/ui/AdaptiveLayoutSolver.h"
#include "playback/editor/ui/components/Animator.h"
#include "playback/state/EditorAction.h"
#include "playback/state/ReplayBrowserState.h"

#include "imgui.h"

#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace playback::screen::select_replay {

enum class ReplayFilter { All, Playable, Broken };
enum class BrowserSort { LastModified, ReplayName, WorldName, Duration, FileSize };

class SelectReplayScreen {
public:
    using SubmitAction = std::function<void(playback::state::EditorAction)>;

    static SelectReplayScreen& getInstance();

    void draw(playback::state::ReplayBrowserState const& state, SubmitAction const& submit);

private:
    enum class ViewMode { Grid, Details };

    void syncSnapshot();
    void rebuildVisible();
    void cancelPendingDetailOpen();
    void armPendingDetailOpen(std::string_view replayId);
    void handleKeyboardShortcuts(core::ui::ListLayoutSolution const& solution, core::ui::UiMetrics const& uiMetrics);
    void drawTopBar(
        core::ui::ListLayoutSolution const& solution,
        core::ui::DisplayMetrics const&     dm,
        core::ui::UiMetrics const&           uiMetrics,
        bool                                overlayActive
    );
    void drawContentArea(
        core::ui::ListLayoutSolution const& solution,
        core::ui::DisplayMetrics const&     dm,
        core::ui::UiMetrics const&           uiMetrics,
        bool                                overlayActive
    );
    void drawMultiSelectBar(
        core::ui::ListLayoutSolution const& solution,
        core::ui::DisplayMetrics const&     dm,
        core::ui::UiMetrics const&           uiMetrics
    );
    void drawGrid(
        core::ui::ListLayoutSolution const& solution,
        core::ui::DisplayMetrics const&     dm,
        core::ui::UiMetrics const&           uiMetrics,
        bool                                overlayActive
    );
    void drawList(
        core::ui::ListLayoutSolution const& solution,
        core::ui::DisplayMetrics const&     dm,
        core::ui::UiMetrics const&           uiMetrics,
        bool                                overlayActive
    );
    void drawCard(
        playback::state::ReplayBrowserEntry const& replay,
        std::size_t                                visibleIndex,
        float                                      width,
        core::ui::ListLayoutSolution const&        solution,
        core::ui::DisplayMetrics const&            dm,
        core::ui::UiMetrics const&                  uiMetrics,
        bool                                       overlayActive
    );
    void drawListRow(
        playback::state::ReplayBrowserEntry const& replay,
        std::size_t                                visibleIndex,
        float                                      width,
        float                                      rowHeight,
        core::ui::ListLayoutSolution const&        solution,
        core::ui::DisplayMetrics const&            dm,
        core::ui::UiMetrics const&                  uiMetrics,
        bool                                       overlayActive
    );
    void drawItemContextMenu(
        char const*                                popupId,
        playback::state::ReplayBrowserEntry const& replay,
        core::ui::RectF const&                     safeRect
    );
    void drawDetailSurface(
        core::ui::ListLayoutSolution const& solution,
        core::ui::DisplayMetrics const&     dm,
        core::ui::UiMetrics const&           uiMetrics
    );
    void drawDetailContent(
        core::ui::ListLayoutSolution const& solution,
        core::ui::DisplayMetrics const&     dm,
        core::ui::UiMetrics const&           uiMetrics,
        bool                                isCompact
    );
    void drawPreview(
        playback::state::ReplayBrowserEntry const& replay,
        ImVec2                                     size,
        float                                      rounding,
        ImDrawFlags                                roundFlags = ImDrawFlags_RoundCornersAll,
        float                                      dp         = 1.0f
    );
    void drawDeleteDialog();
    void drawRenameDialog();
    void openRenameDialog();
    void select(std::string_view replayId, std::size_t visibleIndex, bool toggle, bool range);
    void openSelected();
    void importReplay();
    [[nodiscard]] std::vector<playback::state::ReplayBrowserEntry> const&   replays() const;
    [[nodiscard]] std::optional<playback::state::ReplayBrowserEntry const*> selectedReplay() const;
    void submit(playback::state::EditorAction action) const;

    playback::state::ReplayBrowserState const* mState{};
    SubmitAction const*                        mSubmit{};
    std::uint64_t                              mSnapshotRevision{};
    std::vector<std::size_t>                   mVisible;
    std::unordered_set<std::string>            mSelectedIds;
    std::optional<std::size_t>                 mSelectionAnchor;
    std::string                                mSearch;
    BrowserSort                                mSort       = BrowserSort::LastModified;
    bool                                       mDescending = true;
    ReplayFilter                               mFilter     = ReplayFilter::All;
    ViewMode                                   mViewMode   = ViewMode::Grid;
    std::optional<core::ui::LayoutClass>       mLastLayoutClass;
    bool                                       mDetailDrawerOpen{false};
    std::string                                mPendingDetailReplayId;
    float                                      mPendingDetailTimer{0.0f};
    bool                                       mShowDeleteDialog{};
    bool                                       mRenameDialogOpen{};
    std::string                                mRenameBuffer;
    playback::editor::ui::Animator             mAnimator;
    float                                      mViewTransition{1.0f};
    float                                      mBusyTime{};
    struct PreviewLoad {
        float wait{};
        float fade{};
    };
    // Thumbnails still loading or fading in, keyed by replay id.
    std::unordered_map<std::string, PreviewLoad> mPreviewLoads;
    struct PendingImport {
        std::mutex                           mutex;
        std::optional<std::filesystem::path> path;
    };
    std::shared_ptr<PendingImport> mPendingImport{std::make_shared<PendingImport>()};
};

} // namespace playback::screen::select_replay
