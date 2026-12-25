#pragma once

#include "playback/core/ui/AdaptiveLayoutSolver.h"
#include "playback/editor/ui/EditorFrameContext.h"
#include "playback/editor/ui/components/Splitter.h"
#include "playback/editor/ui/EditorMenuBar.h"
#include "playback/editor/ui/panels/DetailsPanel.h"
#include "playback/editor/ui/panels/EditorModalHost.h"
#include "playback/editor/ui/panels/StatusPanel.h"
#include "playback/editor/ui/panels/TimelinePanel.h"
#include "playback/editor/ui/panels/ViewportPanel.h"
#include "playback/editor/ui/shells/CompactTouchShell.h"
#include "playback/editor/ui/shells/DesktopWorkspaceShell.h"
#include "playback/exporting/ExportPauseClock.h"
#include "playback/state/editor/EditorUiState.h"
#include "playback/state/editor/EditorViewModel.h"

#include "imgui.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>

namespace playback::editor::ui {

class EditorRootView {
public:
    EditorRootView()                                 = default;
    EditorRootView(EditorRootView const&)            = delete;
    EditorRootView& operator=(EditorRootView const&) = delete;
    EditorRootView(EditorRootView&&)                 = delete;
    EditorRootView& operator=(EditorRootView&&)      = delete;

    void initializeInput();
    void resetVisualState();

    void                      setGameTexture(ImTextureID texture);
    [[nodiscard]] ImTextureID gameTexture() const noexcept { return mViewportPanel.gameTexture(); }
    [[nodiscard]] bool        hasGameTexture() const noexcept { return mViewportPanel.hasGameTexture(); }

    [[nodiscard]] Rect viewportVideoRect(state::editor::EditorUiState const& ui) const;
    [[nodiscard]] Rect viewportOverlayRect() const;

    [[nodiscard]] core::ui::EditorLayoutSolution const& layoutSolution() const noexcept {
        return mEditorLayoutSolution;
    }
    void setSoftKeyboardHeightPx(float heightPx) noexcept { mCompactTouchShell.setSoftKeyboardHeightPx(heightPx); }

    struct CameraProviders {
        std::function<std::optional<graphics::RenderCameraProjection>()> projection;
        std::function<std::optional<keyframe::CameraRenderState>()>      rendererCamera;
    };

    void setCameraProviders(CameraProviders providers);
    void setRequestNativePauseHandler(std::function<void()> handler);

    [[nodiscard]] bool consumesEscape() const noexcept { return mConsumesEscape; }

    void draw(state::editor::EditorViewModel& vm);

private:
    using Clock = std::chrono::steady_clock;

    void resetExportClock();
    void consumePendingRequests(state::editor::EditorUiState const& ui, bool exportActive);
    void drawExportModal(EditorFrameContext const& ctx);
    void updateExitHold(EditorFrameContext const& ctx, bool escapeConsumedByUi);
    void updateFollowExitTap(EditorFrameContext const& ctx);
    void handleKeyboardShortcuts(EditorFrameContext const& ctx);

    EditorMenuBar         mMenuBar;
    Splitter              mSplitter;
    ViewportPanel         mViewportPanel;
    DetailsPanel          mDetailsPanel;
    EditorModalHost       mModalHost;
    TimelinePanel         mTimelinePanel;
    StatusPanel           mStatusPanel;
    DesktopWorkspaceShell mDesktopShell;
    CompactTouchShell     mCompactTouchShell;

    core::ui::EditorLayoutSolution       mEditorLayoutSolution{};
    std::optional<core::ui::LayoutClass> mLastEditorLayoutClass;
    Rect                                 mShellOverlayRect{};

    exporting::ExportPauseClock mExportClock{Clock::now()};
    Clock::duration             mFirstFrameActive{};
    std::uint64_t               mFirstFrameCount{0};
    bool                        mHasFirstFrame{false};
    std::uint32_t               mLastBatchIndex{0};
    bool                        mExportModeWasActive{false};

    bool                  mFollowExitTapArmed{false};
    bool                  mExitHoldBlocked{false};
    bool                  mExitHoldArmed{false};
    float                 mExitHoldSeconds{0.0f};
    double                mLastTouchBackTimeSec{-100.0};
    bool                  mEscapeConsumedByPopup{false};
    bool                  mConsumesEscape{false};
    std::uint64_t         mLastFocusSeq{0};
    std::uint64_t         mLastExportPresetSeq{0};
    std::string           mLastActiveReplayPath;
    CameraProviders       mCameraProviders{};
    std::function<void()> mRequestNativePause{};
};

} // namespace playback::editor::ui
