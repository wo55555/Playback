#pragma once

#include "playback/core/ui/AdaptiveLayoutSolver.h"
#include "playback/editor/ui/components/Animator.h"
#include "playback/state/browser/ReplayBrowserViewModel.h"

#include "imgui.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace playback::screen::select_replay {

class SelectReplayScreen {
public:
    SelectReplayScreen() = default;

    void draw(state::browser::ReplayBrowserViewModel& vm);

private:
    void cancelPendingDetailOpen();
    void armPendingDetailOpen(std::string_view replayId);
    void handleKeyboardShortcuts(
        state::browser::ReplayBrowserViewModel& vm,
        core::ui::ListLayoutSolution const&     solution,
        core::ui::UiMetrics const&              uiMetrics
    );
    void drawTopBar(
        state::browser::ReplayBrowserViewModel& vm,
        core::ui::ListLayoutSolution const&     solution,
        core::ui::DisplayMetrics const&         dm,
        core::ui::UiMetrics const&              uiMetrics,
        bool                                    overlayActive
    );
    void drawContentArea(
        state::browser::ReplayBrowserViewModel& vm,
        core::ui::ListLayoutSolution const&     solution,
        core::ui::DisplayMetrics const&         dm,
        core::ui::UiMetrics const&              uiMetrics,
        bool                                    overlayActive
    );
    void drawMultiSelectBar(
        state::browser::ReplayBrowserViewModel& vm,
        core::ui::ListLayoutSolution const&     solution,
        core::ui::DisplayMetrics const&         dm,
        core::ui::UiMetrics const&              uiMetrics
    );
    void drawGrid(
        state::browser::ReplayBrowserViewModel& vm,
        core::ui::ListLayoutSolution const&     solution,
        core::ui::DisplayMetrics const&         dm,
        core::ui::UiMetrics const&              uiMetrics,
        bool                                    overlayActive
    );
    void drawList(
        state::browser::ReplayBrowserViewModel& vm,
        core::ui::ListLayoutSolution const&     solution,
        core::ui::DisplayMetrics const&         dm,
        core::ui::UiMetrics const&              uiMetrics,
        bool                                    overlayActive
    );
    void drawCard(
        state::browser::ReplayBrowserViewModel&    vm,
        playback::state::ReplayBrowserEntry const& replay,
        std::size_t                                visibleIndex,
        float                                      width,
        core::ui::ListLayoutSolution const&        solution,
        core::ui::DisplayMetrics const&            dm,
        core::ui::UiMetrics const&                 uiMetrics,
        bool                                       overlayActive
    );
    void drawListRow(
        state::browser::ReplayBrowserViewModel&    vm,
        playback::state::ReplayBrowserEntry const& replay,
        std::size_t                                visibleIndex,
        float                                      width,
        float                                      rowHeight,
        core::ui::ListLayoutSolution const&        solution,
        core::ui::DisplayMetrics const&            dm,
        core::ui::UiMetrics const&                 uiMetrics,
        bool                                       overlayActive
    );
    void drawItemContextMenu(
        state::browser::ReplayBrowserViewModel&    vm,
        char const*                                popupId,
        playback::state::ReplayBrowserEntry const& replay,
        core::ui::RectF const&                     safeRect
    );
    void drawDetailSurface(
        state::browser::ReplayBrowserViewModel& vm,
        core::ui::ListLayoutSolution const&     solution,
        core::ui::DisplayMetrics const&         dm,
        core::ui::UiMetrics const&              uiMetrics
    );
    void drawDetailContent(
        state::browser::ReplayBrowserViewModel& vm,
        core::ui::ListLayoutSolution const&     solution,
        core::ui::DisplayMetrics const&         dm,
        core::ui::UiMetrics const&              uiMetrics,
        bool                                    isCompact
    );
    void drawPreview(
        playback::state::ReplayBrowserEntry const& replay,
        ImVec2                                     size,
        float                                      rounding,
        ImDrawFlags                                roundFlags = ImDrawFlags_RoundCornersAll,
        float                                      dp         = 1.0f
    );
    void drawDeleteDialog(state::browser::ReplayBrowserViewModel& vm);
    void drawRenameDialog(state::browser::ReplayBrowserViewModel& vm);
    void importReplay();

    std::optional<core::ui::LayoutClass> mLastLayoutClass;
    std::string                          mPendingDetailReplayId;
    float                                mPendingDetailTimer{0.0f};
    bool                                 mWasInlineRenameOpen{false};
    playback::editor::ui::Animator       mAnimator;
    float                                mViewTransition{1.0f};
    float                                mBusyTime{};
    std::uint64_t                        mLastPrunedRevision{0};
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
