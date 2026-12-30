#include "playback/editor/ui/EditorRootView.h"

#include "playback/core/i18n/I18n.h"
#include "playback/editor/graphics/ReplayUILayout.h"
#include "playback/editor/input/EditorInput.h"
#include "playback/editor/input/KeyMap.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/components/FeedbackOverlay.h"
#include "playback/editor/ui/components/Widgets.h"
#include "playback/editor/ui/iconfont.h"
#include "playback/editor/ui/panels/InspectorCards.h"
#include "playback/editor/ui/shells/EditorShellPanels.h"
#include "playback/exporting/ExportTypes.h"
#include "playback/state/editing/TimelineNavigation.h"
#include "playback/ui/HostUi.h"

#include "imgui.h"
#include "imgui_internal.h"

#include <algorithm>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <format>
#include <utility>

namespace playback::editor::ui {

using namespace playback::i18n::literals;

namespace {

constexpr float  kExitHoldDuration      = 0.8f;
constexpr float  kExitHoldFeedbackDelay = 0.12f;
constexpr double kTouchBackWindowSec    = 2.0;

thread_local EditorRootView const* gCapturedView = nullptr;

struct PreviewTouchTakeover {
    state::editor::EditorViewModel const* vm{};
    std::uint64_t                        lastTakeoverTouchSeq{};
    bool                                 pendingTakeoverUntilPaused{};
};

thread_local PreviewTouchTakeover gPreviewTouch;

[[nodiscard]] bool usesOverlayInspectorDrawer(core::ui::LayoutClass layoutClass) noexcept {
    return layoutClass == core::ui::LayoutClass::Medium || layoutClass == core::ui::LayoutClass::Compact;
}

[[nodiscard]] std::string exportStateLabel(exporting::ExportState state) {
    switch (state) {
    case exporting::ExportState::Preparing:
        return "playback.refactorEditor.export.state.preparing"_tr();
    case exporting::ExportState::Running:
        return "playback.refactorEditor.export.state.running"_tr();
    case exporting::ExportState::Paused:
        return "playback.refactorEditor.export.state.paused"_tr();
    case exporting::ExportState::Finalizing:
        return "playback.refactorEditor.export.state.finalizing"_tr();
    case exporting::ExportState::Cancelling:
        return "playback.refactorEditor.export.state.cancelling"_tr();
    case exporting::ExportState::Completed:
        return "playback.refactorEditor.export.state.completed"_tr();
    case exporting::ExportState::Cancelled:
        return "playback.refactorEditor.export.state.cancelled"_tr();
    case exporting::ExportState::Faulted:
        return "playback.refactorEditor.export.state.faulted"_tr();
    case exporting::ExportState::Idle:
        return "playback.refactorEditor.export.state.idle"_tr();
    }
    return {};
}

void drawSpinner(ImDrawList* drawList, ImVec2 center, float radius, float thickness, ImU32 color) {
    constexpr float Pi    = 3.14159265358979323846f;
    float const     angle = std::fmod(static_cast<float>(ImGui::GetTime()) * 4.0f, Pi * 2.0f);
    drawList->PathArcTo(center, radius, angle, angle + Pi * 1.55f, 32);
    drawList->PathStroke(color, ImDrawFlags_None, thickness);
}

// h:mm:ss once past an hour, mm:ss below it.
[[nodiscard]] std::string formatDuration(double seconds) {
    auto const total = static_cast<long long>(std::max(0.0, seconds) + 0.5);
    char       value[32]{};
    if (total >= 3600) {
        std::snprintf(value, sizeof(value), "%lld:%02lld:%02lld", total / 3600, total / 60 % 60, total % 60);
    } else {
        std::snprintf(value, sizeof(value), "%02lld:%02lld", total / 60, total % 60);
    }
    return value;
}

[[nodiscard]] std::string pathUtf8(std::filesystem::path const& path) {
    auto const utf8 = path.generic_u8string();
    return {reinterpret_cast<char const*>(utf8.data()), utf8.size()};
}

struct ScopedTimelineActionHandler {
    explicit ScopedTimelineActionHandler(
        state::editor::EditorViewModel&                       vm,
        state::editor::EditorViewModel::TimelineActionHandler handler
    )
    : mVm(vm) {
        mVm.setTimelineActionHandler(std::move(handler));
    }

    ~ScopedTimelineActionHandler() { mVm.setTimelineActionHandler({}); }

    ScopedTimelineActionHandler(ScopedTimelineActionHandler const&)            = delete;
    ScopedTimelineActionHandler& operator=(ScopedTimelineActionHandler const&) = delete;

private:
    state::editor::EditorViewModel& mVm;
};

} // namespace

void EditorRootView::initializeInput() { input::KeyMap::initialize(); }

void EditorRootView::resetVisualState() {
    if (gCapturedView == this) gCapturedView = nullptr;
    gPreviewTouch = {};
    mViewportPanel.clearCameraPath();
    resetExportClock();
    mExportModeWasActive   = false;
    mFollowExitTapArmed    = false;
    mExitHoldBlocked       = false;
    mExitHoldArmed         = false;
    mExitHoldSeconds       = 0.0f;
    mLastTouchBackTimeSec  = -100.0;
    mEscapeConsumedByPopup = false;
    mConsumesEscape        = false;
    mShellOverlayRect      = {};
    mLastFocusSeq          = 0;
    mLastExportPresetSeq   = 0;
    mLastActiveReplayPath.clear();
    mLastEditorLayoutClass.reset();
    mEditorLayoutSolution = {};
    mCompactTouchShell.setSoftKeyboardHeightPx(0.0f);
}

void EditorRootView::setGameTexture(ImTextureID texture) { mViewportPanel.setGameTexture(texture); }

Rect EditorRootView::viewportVideoRect(state::editor::EditorUiState const& ui) const {
    if (ui.inspectorDrawerOpen && mEditorLayoutSolution.layoutClass == core::ui::LayoutClass::Compact) return {};
    return mViewportPanel.videoRect();
}

Rect EditorRootView::viewportOverlayRect() const {
    if (mShellOverlayRect.GetWidth() > 0.0f && mShellOverlayRect.GetHeight() > 0.0f) return mShellOverlayRect;
    return mViewportPanel.overlayRect();
}

void EditorRootView::setCameraProviders(CameraProviders providers) { mCameraProviders = std::move(providers); }

void EditorRootView::setRequestNativePauseHandler(std::function<void()> handler) {
    mRequestNativePause = std::move(handler);
}

void EditorRootView::resetExportClock() {
    mExportClock.reset(Clock::now());
    mFirstFrameActive = {};
    mFirstFrameCount  = 0;
    mHasFirstFrame    = false;
    mLastBatchIndex   = 0;
}

void EditorRootView::consumePendingRequests(state::editor::EditorUiState const& ui, bool) {
    if (ui.focusRequest.seq != mLastFocusSeq) {
        mLastFocusSeq = ui.focusRequest.seq;
        switch (ui.focusRequest.target) {
        case state::editor::InspectorFocusRequest::Target::CameraKeyframe:
            mTimelinePanel.queueCameraKeyframeSelection(ui.focusRequest.cameraId, ui.focusRequest.tick);
            break;
        case state::editor::InspectorFocusRequest::Target::SpeedKeyframe:
            mTimelinePanel.queueSpeedKeyframeSelection(ui.focusRequest.tick);
            break;
        case state::editor::InspectorFocusRequest::Target::FreezeKeyframe:
            mTimelinePanel.queueFreezeKeyframeSelection(ui.focusRequest.tick);
            break;
        case state::editor::InspectorFocusRequest::Target::TimelapseKeyframe:
            mTimelinePanel.queueTimelapseKeyframeSelection(ui.focusRequest.tick);
            break;
        case state::editor::InspectorFocusRequest::Target::TimeOfDayKeyframe:
            mTimelinePanel.queueTimeOfDayKeyframeSelection(ui.focusRequest.tick);
            break;
        case state::editor::InspectorFocusRequest::Target::WeatherKeyframe:
            mTimelinePanel.queueWeatherKeyframeSelection(ui.focusRequest.tick);
            break;
        case state::editor::InspectorFocusRequest::Target::None:
            break;
        }
    }

    if (ui.exportPresetRequest.seq != mLastExportPresetSeq) {
        mLastExportPresetSeq = ui.exportPresetRequest.seq;
        if (ui.exportPresetRequest.kind != state::editor::ExportPresetRequest::Kind::None
            && state::editor::canOpenExport(ui)) {
            auto const project = ui.domain.project;
            int const  inTick  = project ? project->exportInTick : -1;
            int const  outTick = project ? project->exportOutTick : -1;
            mDetailsPanel.exportPage()
                .prepare(ui.domain.totalTicks, ui.domain.capabilities.ffmpegVideoExport, inTick, outTick);
            if (ui.exportPresetRequest.kind == state::editor::ExportPresetRequest::Kind::SingleClip) {
                mDetailsPanel.exportPage().presetSingleClip(ui.exportPresetRequest.targetId);
            } else if (ui.exportPresetRequest.kind == state::editor::ExportPresetRequest::Kind::Scene) {
                mDetailsPanel.exportPage().presetScene(
                    ui.exportPresetRequest.targetId,
                    project ? project->activeSceneId : std::string{},
                    project ? project->scenes.size() : std::size_t{0}
                );
            }
        }
    }
}

void EditorRootView::draw(state::editor::EditorViewModel& vm) {
    auto const& ui           = vm.uiState();
    auto const& domain       = ui.domain;
    bool const  exportActive = exporting::isExportActive(domain.exportStatus.state);

    bool const wasCaptured = gCapturedView == this;
    bool const captured = domain.editorVisible && playback::ui::traits().hasDesktopWindow && input::isGameInputCaptured();
    if (captured || wasCaptured) gCapturedView = captured ? this : nullptr;

    if (!domain.editorVisible && !exportActive) {
        if (gPreviewTouch.vm == &vm) gPreviewTouch = {};
        EditorFrameContext const flushCtx{
            vm,
            ui,
            domain,
            vm.selection(),
            mCameraProviders.projection ? mCameraProviders.projection() : std::nullopt,
            mCameraProviders.rendererCamera ? mCameraProviders.rendererCamera() : std::nullopt,
            currentDisplayMetrics(),
            currentUiMetrics(),
            mEditorLayoutSolution,
            currentGestureOutput(),
        };
        mTimelinePanel.flushDebouncedSeek(flushCtx);
        if (ui.feedback.toast.visible) {
            vm.dispatch(state::editor::actions::ClearToast{});
        }
        mExportModeWasActive  = false;
        mExitHoldBlocked      = false;
        mExitHoldArmed        = false;
        mExitHoldSeconds      = 0.0f;
        mLastTouchBackTimeSec = -100.0;
        mConsumesEscape       = false;
        mLastActiveReplayPath.clear();
        return;
    }

    if (ui.activeReplayPath != mLastActiveReplayPath) {
        if (gPreviewTouch.vm == &vm) gPreviewTouch = {};
        mViewportPanel.clearCameraPath();
        mTimelinePanel.setViewPreferences(ui.trackListWidthRatio, ui.timelineZoomScale, ui.timelineHorizontalScroll);
        mExitHoldBlocked      = false;
        mExitHoldArmed        = false;
        mExitHoldSeconds      = 0.0f;
        mLastTouchBackTimeSec = -100.0;
        mLastActiveReplayPath = ui.activeReplayPath;
    }

    mTimelinePanel.setSnapEnabled(ui.snapEnabled);
    mTimelinePanel.setTool(ui.timelineTool);
    mDetailsPanel.setActivePage(ui.inspectorPage);

    theme::apply();

    auto        displayMetrics = currentDisplayMetrics();
    auto const& uiMetrics      = currentUiMetrics();
    if (displayMetrics.framebufferWidth <= 0.0f || displayMetrics.framebufferHeight <= 0.0f) {
        ImVec2 const displaySize         = ImGui::GetIO().DisplaySize;
        displayMetrics.framebufferWidth  = std::max(1.0f, displaySize.x);
        displayMetrics.framebufferHeight = std::max(1.0f, displaySize.y);
    }

    core::ui::EditorLayoutInput layoutIn{};
    layoutIn.displayMetrics      = displayMetrics;
    layoutIn.uiMetrics           = uiMetrics;
    layoutIn.previousClass       = mLastEditorLayoutClass;
    layoutIn.inspectorOpen       = ui.inspectorDrawerOpen;
    layoutIn.multiTrackOpen      = ui.compactTimelineExpanded;
    layoutIn.focusCleanMode      = ui.viewportMaximized;
    layoutIn.modalOpen           = ui.activeModal != state::editor::EditorModal::None;
    layoutIn.tickInputOpen       = ui.tickInput.open;
    layoutIn.inspectorWidthRatio = ui.detailsWidthRatio;
    layoutIn.timelineHeightRatio = ui.timelineHeightRatio;
    layoutIn.targetAspectRatio   = ui.videoAspectRatio;
    mEditorLayoutSolution        = core::ui::solveEditorLayout(layoutIn);
    mLastEditorLayoutClass       = mEditorLayoutSolution.layoutClass;
    mShellOverlayRect            = {};

    bool const isCompact  = mEditorLayoutSolution.layoutClass == core::ui::LayoutClass::Compact;
    bool const usesDrawer = usesOverlayInspectorDrawer(mEditorLayoutSolution.layoutClass);
    bool const popupOrTextOpen =
        ImGui::GetIO().WantTextInput || ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId);
    mEscapeConsumedByPopup = !exportActive && popupOrTextOpen;
    bool escapeConsumedByUi =
        !exportActive
        && (popupOrTextOpen || ui.activeModal != state::editor::EditorModal::None || ui.tickInput.open
            || ui.feedback.error.open || ui.viewportMaximized || (usesDrawer && ui.inspectorDrawerOpen)
            || (isCompact && ui.compactTimelineExpanded) || (uiMetrics.isTouch() && vm.selection().hasSelection()));
    if (escapeConsumedByUi && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        mLastTouchBackTimeSec = -100.0;
    }
    if (!exportActive && domain.editorVisible) widgets::closeTopPopupOnEscape();

    consumePendingRequests(ui, exportActive);

    EditorFrameContext const ctx{
        vm,
        vm.uiState(),
        vm.uiState().domain,
        vm.selection(),
        mCameraProviders.projection ? mCameraProviders.projection() : std::nullopt,
        mCameraProviders.rendererCamera ? mCameraProviders.rendererCamera() : std::nullopt,
        displayMetrics,
        uiMetrics,
        mEditorLayoutSolution,
        currentGestureOutput(),
    };

    bool const previewCameraActive = !ctx.state.paused && ctx.ui.autoPreviewEnabled && !ctx.state.previewFreeView
                                  && ctx.state.timelinePreviewActive;
    bool pauseForTouchTakeover = false;
    if (!playback::ui::traits().hasDesktopWindow) {
        auto const touchSeq = input::gameTouchDownSeq();
        bool const newTouch = gPreviewTouch.vm == &vm ? touchSeq != gPreviewTouch.lastTakeoverTouchSeq
                                                       : input::isGameTouchActive();
        if (gPreviewTouch.vm != &vm || ctx.state.paused) gPreviewTouch.pendingTakeoverUntilPaused = false;
        // Consume even blocked touches; a held finger must not pause a later playback session.
        gPreviewTouch.vm                   = &vm;
        gPreviewTouch.lastTakeoverTouchSeq = touchSeq;
        if (newTouch && !gPreviewTouch.pendingTakeoverUntilPaused && previewCameraActive && domain.editorVisible
            && !exportActive && ui.mode != state::editor::EditorWorkspaceMode::Render && !layoutIn.modalOpen
            && !layoutIn.tickInputOpen && !popupOrTextOpen) {
            gPreviewTouch.pendingTakeoverUntilPaused = true;
            pauseForTouchTakeover                    = true;
        }
    } else if (captured && !wasCaptured && !exportActive && previewCameraActive) {
        ctx.submitAction({.type = state::EditorActionType::TogglePause, .preserveLiveCameraInput = true});
    }

    ScopedTimelineActionHandler timelineHandlerScope(vm, [this, &ctx](state::editor::TimelineIntent const& intent) {
        using Kind = state::editor::TimelineIntent::Kind;
        switch (intent.kind) {
        case Kind::None:
            break;
        case Kind::SeekTo:
            mTimelinePanel.seekTo(ctx, intent.tickArg);
            break;
        case Kind::SeekRelative:
            mTimelinePanel.seekRelative(ctx, intent.tickArg);
            break;
        case Kind::DeleteSelection:
            (void)mTimelinePanel.deleteSelection(ctx);
            break;
        case Kind::AddKeyframeAtPlayhead:
            mTimelinePanel.flushDebouncedSeek(ctx);
            (void)mTimelinePanel.addKeyframeAtPlayhead(ctx);
            break;
        case Kind::AddCameraKeyframeAtPlayhead:
            (void)mTimelinePanel.addCameraKeyframeAtPlayhead(ctx);
            break;
        case Kind::SelectAllKeyframes:
            (void)mTimelinePanel.selectAllKeyframes(ctx);
            break;
        case Kind::CopySelection:
            (void)mTimelinePanel.copySelection(ctx);
            break;
        case Kind::PasteAtPlayhead:
            mTimelinePanel.flushDebouncedSeek(ctx);
            (void)mTimelinePanel.pasteAtPlayhead(ctx);
            break;
        case Kind::AddMarkerAtPlayhead:
            mTimelinePanel.flushDebouncedSeek(ctx);
            (void)mTimelinePanel.addMarkerAtPlayhead(ctx);
            break;
        case Kind::SplitClipAtPlayhead:
            mTimelinePanel.flushDebouncedSeek(ctx);
            (void)mTimelinePanel.splitClipAtPlayhead(ctx);
            break;
        case Kind::TrimClipInAtPlayhead:
            mTimelinePanel.flushDebouncedSeek(ctx);
            (void)mTimelinePanel.trimClipAtPlayhead(ctx, true);
            break;
        case Kind::TrimClipOutAtPlayhead:
            mTimelinePanel.flushDebouncedSeek(ctx);
            (void)mTimelinePanel.trimClipAtPlayhead(ctx, false);
            break;
        case Kind::ZoomIn:
            mTimelinePanel.zoomIn();
            break;
        case Kind::ZoomOut:
            mTimelinePanel.zoomOut();
            break;
        case Kind::ResetZoom:
            mTimelinePanel.resetZoom();
            break;
        }
    });

    mTimelinePanel.applyPendingSelection(ctx);

    if (ui.mode == state::editor::EditorWorkspaceMode::Render) {
        if (!mExportModeWasActive) {
            resetExportClock();
            mExportModeWasActive = true;
        }
        drawExportModal(ctx);
    } else {
        mExportModeWasActive = false;

        // The status bar shows the export readiness on every page, so it is kept current here.
        if (!exportActive) {
            mDetailsPanel.exportPage().updateReadiness(ctx);
        }

        auto const&        project = ctx.state.project;
        std::optional<int> startTick;
        std::optional<int> endTick;
        if (project) {
            if (project->exportInTick >= 0) startTick = project->exportInTick;
            if (project->exportOutTick >= 0) endTick = project->exportOutTick;
        }
        vm.dispatch(
            state::editor::actions::SyncExportState{
                .startTick = startTick,
                .endTick   = endTick,
                .fps       = mDetailsPanel.exportPage().fps(),
                .readiness = mDetailsPanel.exportPage().readiness(),
            }
        );
        vm.dispatch(
            state::editor::actions::SyncTimelineCapabilities{
                .capabilities = {
                                 .addCameraKeyframeBlockedReason = mTimelinePanel.addCameraKeyframeBlockedReason(ctx),
                                 .canSplitClipAtPlayhead         = mTimelinePanel.canSplitClipAtPlayhead(ctx),
                                 .canTrimClipInAtPlayhead        = mTimelinePanel.canTrimClipAtPlayhead(ctx, true),
                                 .canTrimClipOutAtPlayhead       = mTimelinePanel.canTrimClipAtPlayhead(ctx, false),
                                 },
        }
        );

        EditorShellPanels panels{
            .menuBar          = mMenuBar,
            .splitter         = mSplitter,
            .viewport         = mViewportPanel,
            .details          = mDetailsPanel,
            .timeline         = mTimelinePanel,
            .status           = mStatusPanel,
            .shellOverlayRect = mShellOverlayRect,
        };
        if (isCompact) {
            mCompactTouchShell.draw(panels, ctx);
        } else {
            auto const previousPage = ui.inspectorPage;
            mDesktopShell.draw(panels, ctx);
            // Medium auto-opens on page changes. A deferred press must leave its closed drawer unchanged.
            if (usesDrawer && !layoutIn.inspectorOpen && !ui.inspectorDrawerOpen && previousPage != ui.inspectorPage
                && ui.inspectorPage == state::editor::InspectorPage::Selection) {
                vm.dispatch(state::editor::actions::SetInspectorPage{previousPage});
            }
        }

        mModalHost.draw(
            ctx,
            mDetailsPanel.exportPage(),
            mDetailsPanel,
            mViewportPanel.gameTexture(),
            isCompact,
            &escapeConsumedByUi
        );

        if (mDetailsPanel.exportPage().takeAdjustClipRequest()) {
            vm.dispatch(state::editor::actions::CloseActiveModal{});
            if (auto const targetTick = mDetailsPanel.exportPage().adjustClipTargetTick()) {
                vm.dispatch(state::editor::actions::SeekTo{*targetTick});
            }
            if (isCompact || uiMetrics.isTouch()) {
                vm.dispatch(state::editor::actions::SetCompactTimelineExpanded{true});
            }
        }

        if (mDetailsPanel.exportPage().takeWorldPageRequest()) {
            vm.dispatch(state::editor::actions::CloseActiveModal{});
            vm.dispatch(state::editor::actions::SetInspectorPage{state::editor::InspectorPage::World});
            if (usesDrawer) {
                vm.dispatch(state::editor::actions::SetInspectorDrawerOpen{true});
            }
        }

        // Keep the live 3D preview running behind non-modal drawers while excluding the drawer rect from camera
        // capture.
        if (vm.uiState().activeModal != state::editor::EditorModal::None || vm.uiState().tickInput.open) {
            mShellOverlayRect = {
                {0.0f, 0.0f},
                ImGui::GetIO().DisplaySize
            };
        } else if (vm.uiState().inspectorDrawerOpen
                   && (mShellOverlayRect.GetWidth() <= 0.0f || mShellOverlayRect.GetHeight() <= 0.0f)) {
            char const* const drawerWindow = isCompact ? "##CompactDetailsDrawer" : "##MediumInspectorDrawer";
            if (ImGuiWindow const* drawer = ImGui::FindWindowByName(drawerWindow);
                drawer && drawer->Active && drawer->Size.x > 0.0f && drawer->Size.y > 0.0f) {
                mShellOverlayRect = {
                    drawer->Pos,
                    {drawer->Pos.x + drawer->Size.x, drawer->Pos.y + drawer->Size.y}
                };
            }
        }
    }

    if (!exportActive && domain.editorVisible) {
        ImVec2     toastPos{};
        ImVec2     toastSize{};
        Rect const vpRect = mViewportPanel.videoRect();
        if (vpRect.GetWidth() > 0.0f && vpRect.GetHeight() > 0.0f) {
            toastPos           = vpRect.min;
            toastSize          = {vpRect.GetWidth(), vpRect.GetHeight()};
            Rect const overlay = mViewportPanel.overlayRect();
            if (vm.uiState().viewportMaximized && overlay.GetHeight() > 0.0f && overlay.min.y > toastPos.y) {
                toastSize.y = std::min(toastSize.y, overlay.min.y - toastPos.y);
            }
        }
        drawFeedbackToast(vm.uiState().feedback.toast, toastPos, toastSize);
    }

    drawFeedbackErrorDialog(vm.uiState().feedback.error, [&vm] {
        vm.dispatch(state::editor::actions::DismissError{});
    });

    if (!exportActive) {
        if (!uiMetrics.isTouch()) {
            updateExitHold(ctx, escapeConsumedByUi);
        } else {
            mExitHoldBlocked = false;
            mExitHoldArmed   = false;
            mExitHoldSeconds = 0.0f;
        }
        handleKeyboardShortcuts(ctx);
        updateFollowExitTap(ctx);
    } else {
        mExitHoldBlocked      = false;
        mExitHoldArmed        = false;
        mExitHoldSeconds      = 0.0f;
        mLastTouchBackTimeSec = -100.0;
    }
    bool const postDrawPopupOrText =
        ImGui::GetIO().WantTextInput || ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId);
    bool const substateConsumesEscape =
        vm.uiState().activeModal != state::editor::EditorModal::None || vm.uiState().tickInput.open
        || vm.uiState().feedback.error.open || (usesDrawer && vm.uiState().inspectorDrawerOpen)
        || (isCompact && vm.uiState().compactTimelineExpanded) || vm.uiState().viewportMaximized;
    mConsumesEscape = !exportActive && domain.editorVisible && (postDrawPopupOrText || substateConsumesEscape);
    // Submit last so a transport button or shortcut in this frame cannot undo the takeover.
    if (pauseForTouchTakeover) {
        state::EditorAction action{};
        action.type                    = state::EditorActionType::SetPaused;
        action.value                   = true;
        action.preserveLiveCameraInput = true;
        ctx.submitAction(std::move(action));
    }
}

void EditorRootView::drawExportModal(EditorFrameContext const& ctx) {
    auto const&  status      = ctx.state.exportStatus;
    ImVec2 const displaySize = ImGui::GetIO().DisplaySize;

    auto* const background         = ImGui::GetBackgroundDrawList();
    auto const  texture            = mViewportPanel.gameTexture();
    bool const  overlayPassthrough = !texture && playback::ui::traits().usesOverlayViewport;
    if (!overlayPassthrough) {
        background->AddRectFilled({0.0f, 0.0f}, displaySize, IM_COL32(0, 0, 0, 255));
    }
    if (texture) {
        background->AddImage(ImTextureRef(texture), {0.0f, 0.0f}, displaySize);
    }

    ImGui::SetNextWindowPos({0.0f, 0.0f});
    ImGui::SetNextWindowSize(displaySize);
    // Only a light dim: the frame being rendered should stay readable behind the dialog.
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.0f, 0.0f, 0.0f, 0.10f));
    ImGui::Begin(
        "##ExportModalShield",
        nullptr,
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar
            | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav
            | ImGuiWindowFlags_NoBringToFrontOnFocus
    );
    ImGui::End();
    ImGui::PopStyleColor();

    float const     uiScale = metrics::scale();
    auto const&     style   = ImGui::GetStyle();
    ImVec2 const    padding{24.0f * uiScale, 22.0f * uiScale};
    core::ui::RectF safeRect = core::ui::computeSafeRect(ctx.displayMetrics);
    if (safeRect.empty()) {
        safeRect = {0.0f, 0.0f, displaySize.x, displaySize.y};
    }
    float const modalWidth = std::max(1.0f, std::min(480.0f * uiScale, safeRect.w - 24.0f));
    ImGui::SetNextWindowPos(
        {safeRect.x + safeRect.w * 0.5f, safeRect.y + safeRect.h * 0.5f},
        ImGuiCond_Always,
        {0.5f, 0.5f}
    );
    // Height fits the rows; every row is laid out in every state, so the height never changes.
    ImGui::SetNextWindowSize({modalWidth, 0.0f}, ImGuiCond_Always);
    ImGui::SetNextWindowSizeConstraints({modalWidth, 0.0f}, {modalWidth, std::max(1.0f, safeRect.h - 24.0f)});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 6.0f * uiScale);
    ImGui::SetNextWindowBgAlpha(0.84f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, padding);
    bool const progressVisible = ImGui::Begin(
        "##ExportProgress",
        nullptr,
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove
            | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoCollapse
    );
    ImGui::PopStyleVar(2);
    if (progressVisible) {
        // The usual dim grey washes out over a bright scene.
        constexpr ImU32 SecondaryText = IM_COL32(0xb4, 0xb4, 0xb4, 0xff);
        ImGui::PushStyleColor(ImGuiCol_TextDisabled, SecondaryText);
        bool const  cancelling = status.state == exporting::ExportState::Cancelling;
        ImU32 const tone       = cancelling ? theme::kWarning : theme::kAccent;

        auto const  capturedFrames = std::min(status.submittedFrames, status.totalFrames);
        auto const  writtenFrames  = std::min(status.writtenFrames, status.totalFrames);
        auto const  progressFrames = std::max(capturedFrames, writtenFrames);
        float const progress =
            status.totalFrames > 0 ? static_cast<float>(progressFrames) / static_cast<float>(status.totalFrames) : 0.0f;

        auto const now    = Clock::now();
        bool const paused = status.state == exporting::ExportState::Paused;
        if (status.batchIndex != mLastBatchIndex) {
            mExportClock.reset(now);
            mFirstFrameActive = {};
            mFirstFrameCount  = 0;
            mHasFirstFrame    = false;
            mLastBatchIndex   = status.batchIndex;
        }
        mExportClock.setPaused(paused, now);

        // Speed is measured from the first delivered frame so warm-up does not drag the estimate down.
        auto const active = mExportClock.activeElapsed(now);
        if (!mHasFirstFrame && progressFrames > 0) {
            mHasFirstFrame    = true;
            mFirstFrameActive = active;
            mFirstFrameCount  = progressFrames;
        }
        double const elapsed = std::chrono::duration<double>(active).count();
        double       speed   = 0.0;
        if (mHasFirstFrame && progressFrames > mFirstFrameCount) {
            double const span = std::chrono::duration<double>(active - mFirstFrameActive).count();
            if (span >= 1.0) speed = static_cast<double>(progressFrames - mFirstFrameCount) / span;
        }
        bool const   running   = status.state == exporting::ExportState::Running;
        double const remaining = speed > 0.0 ? static_cast<double>(status.totalFrames - progressFrames) / speed : 0.0;

        std::string const format   = status.format == exporting::ExportFormat::Mp4Video
                                       ? "playback.refactorEditor.export.mp4"_tr()
                                       : "playback.refactorEditor.export.pngSequence"_tr();
        std::string const fileName = status.outputPath.empty() ? format : pathUtf8(status.outputPath.filename());

        // Header: tinted tile with the activity spinner, state as the title and the output file beneath it.
        {
            float const  box    = metrics::iconButton() * 1.2f;
            ImVec2 const origin = ImGui::GetCursorScreenPos();
            auto*        dl     = ImGui::GetWindowDrawList();
            dl->AddRectFilled(
                origin,
                {origin.x + box, origin.y + box},
                theme::withAlpha(tone, 0x40),
                theme::kFrameRounding * 2.0f
            );
            drawSpinner(
                dl,
                {origin.x + box * 0.5f, origin.y + box * 0.5f},
                box * 0.28f,
                2.5f * uiScale,
                cancelling ? theme::kWarning : theme::kAccentHover
            );
            std::string const title = status.batchTotal > 1 ? "playback.refactorEditor.render.batchTitle"_tr(
                                                                  exportStateLabel(status.state),
                                                                  status.batchIndex,
                                                                  status.batchTotal
                                                              )
                                                            : exportStateLabel(status.state);
            float const       textX = origin.x + box + style.ItemSpacing.x * 3.0f;
            float const       lineH = ImGui::GetFontSize();
            float const       gap   = 3.0f * uiScale;
            float const       topY  = std::round(origin.y + (box - lineH) * 0.5f);
            float const       right = origin.x + ImGui::GetContentRegionAvail().x;
            dl->PushClipRect({textX, origin.y}, {right, origin.y + box}, true);
            dl->AddText({textX, topY}, cancelling ? theme::kWarning : theme::kText, title.c_str());
            std::string const subtitle = (status.batchTotal > 1 && !status.batchLabel.empty())
                                           ? (status.batchLabel + " - " + fileName)
                                           : fileName;
            float const       fileX    = textX + ImGui::CalcTextSize(title.c_str()).x + gap * 3.0f;
            dl->AddText({fileX, topY}, SecondaryText, ellipsizeEnd(subtitle, std::max(0.0f, right - fileX)).c_str());
            dl->PopClipRect();
            ImGui::Dummy({0.0f, box});
        }
        ImGui::Dummy({0.0f, 10.0f * uiScale});

        // Frames, elapsed and remaining time on one line, the bar under it, then the two controls.
        {
            std::string line = "playback.refactorEditor.render.progressLine"_tr(
                progressFrames,
                status.totalFrames,
                formatDuration(elapsed)
            );
            if (running) {
                line += speed > 0.0 ? "playback.refactorEditor.render.progressRemaining"_tr(formatDuration(remaining))
                                    : "playback.refactorEditor.render.progressEstimating"_tr();
            }
            ImGui::TextDisabled("%s", line.c_str());

            ImGui::PushStyleColor(ImGuiCol_PlotHistogram, tone);
            ImGui::PushStyleColor(ImGuiCol_FrameBg, theme::withAlpha(theme::kInputBg, 0xb0));
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f * uiScale);
            ImGui::ProgressBar(progress, {-FLT_MIN, std::round(8.0f * uiScale)}, "");
            ImGui::PopStyleVar();
            ImGui::PopStyleColor(2);
        }
        ImGui::Dummy({0.0f, 12.0f * uiScale});

        std::string const cancelLabel = "playback.refactorEditor.render.cancel"_tr();
        std::string const pauseLabel =
            paused ? "playback.refactorEditor.export.resume"_tr() : "playback.refactorEditor.export.pause"_tr();
        float const buttonHeight = std::round(28.0f * uiScale);
        float const gap          = style.ItemSpacing.x;
        float const availW       = ImGui::GetContentRegionAvail().x;
        float const halfW        = std::floor((availW - gap) * 0.5f);
        float const minW =
            std::max(ImGui::CalcTextSize(cancelLabel.c_str()).x, ImGui::CalcTextSize(pauseLabel.c_str()).x)
            + style.FramePadding.x * 2.0f;
        // Side by side when both labels fit, otherwise one above the other.
        bool const  stacked     = minW > halfW;
        float const buttonWidth = stacked ? availW : halfW;
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f * uiScale);
        ImGui::PushStyleVar(ImGuiStyleVar_DisabledAlpha, 0.4f);
        {
            // Disabled outside Running and Paused, so the pair keeps its place while the export starts or finishes.
            bool const canToggle = exporting::canPauseExport(status.state) || exporting::canResumeExport(status.state);
            ImGui::BeginDisabled(!canToggle);
            ImGui::PushStyleColor(ImGuiCol_Button, theme::kButtonSubtle);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, theme::kButtonSubtleHover);
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, theme::kButtonSubtleActive);
            if (ImGui::Button(pauseLabel.c_str(), {buttonWidth, buttonHeight})) {
                ctx.submitAction(
                    {paused ? state::EditorActionType::ResumeExport : state::EditorActionType::PauseExport}
                );
            }
            ImGui::PopStyleColor(3);
            ImGui::EndDisabled();
            if (!stacked) ImGui::SameLine(0.0f, gap);
        }
        if (cancelling) {
            // Same footprint as the button, holding only a spinner while the writer winds down.
            ImVec2 const min = ImGui::GetCursorScreenPos();
            ImVec2 const max{min.x + buttonWidth, min.y + buttonHeight};
            ImGui::Dummy({buttonWidth, buttonHeight});
            auto* dl = ImGui::GetWindowDrawList();
            dl->AddRectFilled(min, max, theme::withAlpha(theme::kButtonSubtle, 0xcc), 6.0f * uiScale);
            drawSpinner(
                dl,
                {(min.x + max.x) * 0.5f, (min.y + max.y) * 0.5f},
                ImGui::GetFontSize() * 0.45f,
                2.0f * uiScale,
                theme::kWarning
            );
        } else {
            ImGui::PushStyleColor(ImGuiCol_Button, theme::kButtonSubtle);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, theme::kButtonSubtleHover);
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, theme::kButtonSubtleActive);
            ImGui::PushStyleColor(ImGuiCol_Text, theme::kButtonDangerText);
            if (ImGui::Button(cancelLabel.c_str(), {buttonWidth, buttonHeight})) {
                ctx.submitAction({state::EditorActionType::CancelExport});
            }
            ImGui::PopStyleColor(4);
        }
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor();
    }
    ImGui::End();
}

// `escapeConsumedByUi` is sampled before panels draw: a press that closes a popup, modal, drawer or
// text field, clears touch selection, or leaves maximized viewport must not arm hold-to-exit or short-tap pause.
// Game input capture is excluded so Escape releases camera capture and pauses on the same press.
void EditorRootView::updateExitHold(EditorFrameContext const& ctx, bool escapeConsumedByUi) {
    ImGuiIO const& io = ImGui::GetIO();
    if (!ctx.state.editorVisible || io.WantTextInput) {
        mExitHoldArmed   = false;
        mExitHoldBlocked = ImGui::IsKeyDown(ImGuiKey_Escape);
        mExitHoldSeconds = 0.0f;
        return;
    }

    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        if (escapeConsumedByUi) {
            mExitHoldBlocked = true;
            mExitHoldArmed   = false;
            mExitHoldSeconds = 0.0f;
        } else {
            mExitHoldArmed   = true;
            mExitHoldBlocked = false;
            mExitHoldSeconds = 0.0f;
        }
    }

    if (ImGui::IsKeyReleased(ImGuiKey_Escape)) {
        bool const shortTap = mExitHoldArmed && !mExitHoldBlocked && mExitHoldSeconds < kExitHoldDuration;
        mExitHoldArmed      = false;
        mExitHoldBlocked    = false;
        mExitHoldSeconds    = 0.0f;
        if (shortTap && mRequestNativePause) {
            mRequestNativePause();
        }
        return;
    }

    if (!ImGui::IsKeyDown(ImGuiKey_Escape)) {
        mExitHoldArmed   = false;
        mExitHoldBlocked = false;
        mExitHoldSeconds = 0.0f;
        return;
    }
    if (!mExitHoldArmed || mExitHoldBlocked) {
        mExitHoldSeconds = 0.0f;
        return;
    }

    float const previous  = mExitHoldSeconds;
    mExitHoldSeconds     += io.DeltaTime;
    if (previous < kExitHoldDuration && mExitHoldSeconds >= kExitHoldDuration) {
        mExitHoldBlocked = true;
        mExitHoldArmed   = false;
        mExitHoldSeconds = 0.0f;
        ctx.submitAction({state::EditorActionType::StopReplay});
        return;
    }
    if (mExitHoldSeconds < kExitHoldFeedbackDelay) return;

    float const  progress = std::clamp(mExitHoldSeconds / kExitHoldDuration, 0.0f, 1.0f);
    auto const   label    = "playback.refactorEditor.menu.exitHoldPrompt"_tr();
    float const  pad      = 10.0f * metrics::scale();
    ImVec2 const textSize = ImGui::CalcTextSize(label.c_str());
    ImVec2 const size{textSize.x + pad * 2.0f, textSize.y + pad * 2.0f};
    ImVec2 const origin{
        ImGui::GetMainViewport()->Pos.x + (ImGui::GetMainViewport()->Size.x - size.x) * 0.5f,
        ImGui::GetMainViewport()->Pos.y + metrics::font() * 3.0f
    };
    float const barHeight = std::max(3.0f, 3.0f * metrics::scale());

    auto* drawList = ImGui::GetForegroundDrawList();
    drawList->AddRectFilled(origin, {origin.x + size.x, origin.y + size.y}, theme::kOverlayBg, size.y * 0.5f);
    drawList->AddText({origin.x + pad, origin.y + pad}, theme::kText, label.c_str());
    ImVec2 const barMin{origin.x + size.y * 0.5f, origin.y + size.y - barHeight - 3.0f};
    float const  barWidth = size.x - size.y;
    drawList->AddRectFilled(barMin, {barMin.x + barWidth, barMin.y + barHeight}, theme::kRangeTrack, barHeight * 0.5f);
    drawList->AddRectFilled(
        barMin,
        {barMin.x + barWidth * progress, barMin.y + barHeight},
        theme::kWarning,
        barHeight * 0.5f
    );
}

// A lone Shift tap leaves spectating, so Shift+click and Ctrl+Shift chords stay free.
void EditorRootView::updateFollowExitTap(EditorFrameContext const& ctx) {
    ImGuiIO const& io        = ImGui::GetIO();
    bool const     shiftDown = ImGui::IsKeyDown(ImGuiKey_LeftShift) || ImGui::IsKeyDown(ImGuiKey_RightShift);
    if (!shiftDown) {
        bool const tapped   = mFollowExitTapArmed;
        mFollowExitTapArmed = false;
        if (!tapped || !ctx.state.followingRecordedPlayer || input::isGameInputCaptured() || io.WantTextInput
            || ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId)) {
            return;
        }
        state::EditorAction action{state::EditorActionType::SetFollowRecordedPlayer};
        action.value = false;
        ctx.submitAction(std::move(action));
        return;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_LeftShift, false) || ImGui::IsKeyPressed(ImGuiKey_RightShift, false)) {
        mFollowExitTapArmed = !io.KeyCtrl && !io.KeyAlt && !ImGui::IsAnyMouseDown();
        return;
    }
    if (!mFollowExitTapArmed) return;
    if (io.KeyCtrl || io.KeyAlt || ImGui::IsAnyMouseDown() || io.MouseWheel != 0.0f || io.MouseWheelH != 0.0f) {
        mFollowExitTapArmed = false;
        return;
    }
    for (int key = ImGuiKey_NamedKey_BEGIN; key < ImGuiKey_ReservedForModCtrl; ++key) {
        if (key == ImGuiKey_LeftShift || key == ImGuiKey_RightShift) continue;
        if (ImGui::IsKeyPressed(static_cast<ImGuiKey>(key), false)) {
            mFollowExitTapArmed = false;
            return;
        }
    }
}

void EditorRootView::handleKeyboardShortcuts(EditorFrameContext const& ctx) {
    using input::EditorKeybind;
    namespace actions = state::editor::actions;

    // While the camera is being driven the game owns the keyboard.
    if (input::isGameInputCaptured()) return;
    if (ctx.ui.activeModal != state::editor::EditorModal::None || ctx.ui.tickInput.open) return;

    ImGuiIO& io = ImGui::GetIO();
    if (io.WantTextInput || ImGui::IsAnyItemActive() || ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId)) {
        return;
    }

    if (io.KeyCtrl && !io.KeyShift && !io.KeyAlt && !io.KeySuper && ImGui::IsKeyPressed(ImGuiKey_Comma, false)) {
        ctx.dispatch(actions::OpenSettingsModal{});
        return;
    }

    if (!mEscapeConsumedByPopup && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        if (ctx.ui.feedback.error.open) {
            mLastTouchBackTimeSec = -100.0;
            return;
        }
        if (usesOverlayInspectorDrawer(ctx.layoutSolution.layoutClass) && ctx.ui.inspectorDrawerOpen) {
            mLastTouchBackTimeSec = -100.0;
            ctx.dispatch(actions::SetInspectorDrawerOpen{false});
            return;
        }
        if (ctx.layoutSolution.layoutClass == core::ui::LayoutClass::Compact && ctx.ui.compactTimelineExpanded) {
            mLastTouchBackTimeSec = -100.0;
            ctx.dispatch(actions::SetCompactTimelineExpanded{false});
            return;
        }
        if (ctx.ui.viewportMaximized) {
            mLastTouchBackTimeSec = -100.0;
            ctx.dispatch(actions::SetViewportMaximized{false});
            return;
        }
        if (ctx.uiMetrics.isTouch() && ctx.selection.hasSelection()) {
            mLastTouchBackTimeSec = -100.0;
            ctx.selection.clear();
            return;
        }
        if (ctx.uiMetrics.isTouch()) {
            double const nowSec = ImGui::GetTime();
            if (nowSec - mLastTouchBackTimeSec <= kTouchBackWindowSec) {
                mLastTouchBackTimeSec = -100.0;
                ctx.submitAction({state::EditorActionType::StopReplay});
            } else {
                mLastTouchBackTimeSec = nowSec;
                ctx.dispatch(actions::ShowToast{"editor.toast.back_again_to_exit"_tr()});
            }
            return;
        }
    }
    bool const freeCameraActive =
        !ctx.state.followingRecordedPlayer && !exporting::isExportActive(ctx.state.exportStatus.state);
    bool const plainOrAlt = !io.KeyCtrl && !io.KeyShift && !io.KeySuper;
    if (freeCameraActive && plainOrAlt) {
        if (ctx.state.capabilities.supportsCameraRoll) {
            // Continuous roll sampled directly from current key state (no sticky press/release state).
            bool const rollLeftDown  = ImGui::IsKeyDown(ImGuiKey_Q);
            bool const rollRightDown = ImGui::IsKeyDown(ImGuiKey_E);
            if (rollLeftDown != rollRightDown) {
                constexpr float kRollDegPerSec   = 45.0f;
                constexpr float kFineRollScale   = 0.25f;
                constexpr float kMaxRollDeltaSec = 0.05f;
                float const     dt               = std::clamp(io.DeltaTime, 0.0f, kMaxRollDeltaSec);
                if (dt > 0.0f) {
                    float const speed     = kRollDegPerSec * (io.KeyAlt ? kFineRollScale : 1.0f);
                    float const direction = rollRightDown ? 1.0f : -1.0f;
                    ctx.dispatch(actions::AdjustFreeCamera{.deltaRoll = direction * speed * dt});
                }
            }
            if (input::KeyMap::pressed(EditorKeybind::ResetCameraRoll)) {
                ctx.dispatch(actions::AdjustFreeCamera{.resetRoll = true});
                return;
            }
        }
        // Bedrock convention: negative pitch looks up (forward.y = -sin(pitch)), negative yaw turns left.
        float const numpadStep = io.KeyAlt ? 5.0f : 15.0f;
        if ((!io.KeyAlt && input::KeyMap::pressed(EditorKeybind::RotateCameraLeft, true))
            || (io.KeyAlt && ImGui::IsKeyPressed(ImGuiKey_Keypad4, true))) {
            ctx.dispatch(actions::AdjustFreeCamera{.deltaYaw = -numpadStep});
            return;
        }
        if ((!io.KeyAlt && input::KeyMap::pressed(EditorKeybind::RotateCameraRight, true))
            || (io.KeyAlt && ImGui::IsKeyPressed(ImGuiKey_Keypad6, true))) {
            ctx.dispatch(actions::AdjustFreeCamera{.deltaYaw = numpadStep});
            return;
        }
        if ((!io.KeyAlt && input::KeyMap::pressed(EditorKeybind::RotateCameraUp, true))
            || (io.KeyAlt && ImGui::IsKeyPressed(ImGuiKey_Keypad8, true))) {
            ctx.dispatch(actions::AdjustFreeCamera{.deltaPitch = -numpadStep});
            return;
        }
        if ((!io.KeyAlt && input::KeyMap::pressed(EditorKeybind::RotateCameraDown, true))
            || (io.KeyAlt && ImGui::IsKeyPressed(ImGuiKey_Keypad2, true))) {
            ctx.dispatch(actions::AdjustFreeCamera{.deltaPitch = numpadStep});
            return;
        }
        if (io.KeyAlt) {
            constexpr float kFallbackStepDeg = 15.0f;
            if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow, true) || ImGui::IsKeyPressed(ImGuiKey_A, true)) {
                ctx.dispatch(actions::AdjustFreeCamera{.deltaYaw = -kFallbackStepDeg});
                return;
            }
            if (ImGui::IsKeyPressed(ImGuiKey_RightArrow, true) || ImGui::IsKeyPressed(ImGuiKey_D, true)) {
                ctx.dispatch(actions::AdjustFreeCamera{.deltaYaw = kFallbackStepDeg});
                return;
            }
            if (ImGui::IsKeyPressed(ImGuiKey_UpArrow, true) || ImGui::IsKeyPressed(ImGuiKey_W, true)) {
                ctx.dispatch(actions::AdjustFreeCamera{.deltaPitch = -kFallbackStepDeg});
                return;
            }
            if (ImGui::IsKeyPressed(ImGuiKey_DownArrow, true) || ImGui::IsKeyPressed(ImGuiKey_S, true)) {
                ctx.dispatch(actions::AdjustFreeCamera{.deltaPitch = kFallbackStepDeg});
                return;
            }
        }
    }
    if (input::KeyMap::pressed(EditorKeybind::ClearSelection)) {
        ctx.selection.clear();
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::SelectAll)) {
        ctx.dispatch(actions::SelectAllKeyframes{});
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::Copy)) {
        ctx.dispatch(actions::CopySelection{});
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::Paste)) {
        ctx.dispatch(actions::PasteAtPlayhead{});
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::InsertMarker)) {
        ctx.dispatch(actions::AddMarkerAtPlayhead{});
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::SelectTool)) {
        ctx.dispatch(actions::SetTimelineTool{state::editor::TimelineTool::Select});
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::BoxSelectTool)) {
        ctx.dispatch(actions::SetTimelineTool{state::editor::TimelineTool::BoxSelect});
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::RazorTool)) {
        ctx.dispatch(actions::SetTimelineTool{state::editor::TimelineTool::Razor});
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::PenTool)) {
        ctx.dispatch(actions::SetTimelineTool{state::editor::TimelineTool::Pen});
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::SplitClip)) {
        ctx.dispatch(actions::SplitClipAtPlayhead{});
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::ToggleClipExport)) {
        int const tick = std::clamp(mTimelinePanel.displayTick(ctx), 0, std::max(0, ctx.state.totalTicks));
        mTimelinePanel.flushDebouncedSeek(ctx);
        ctx.dispatch(actions::ToggleSelectedClipExport{tick});
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::TrimClipInToPlayhead)) {
        ctx.dispatch(actions::TrimClipAtPlayhead{true});
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::TrimClipOutToPlayhead)) {
        ctx.dispatch(actions::TrimClipAtPlayhead{false});
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::ClearExportRange)) {
        ctx.dispatch(actions::ClearExportRange{});
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::PreviousMarker, true)) {
        mTimelinePanel.seekAdjacentMarker(ctx, false);
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::NextMarker, true)) {
        mTimelinePanel.seekAdjacentMarker(ctx, true);
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::SaveProject)) {
        ctx.submitAction({state::EditorActionType::SaveProject});
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::Undo, true)) {
        ctx.dispatch(actions::Undo{});
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::Redo, true)) {
        ctx.dispatch(actions::Redo{});
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::ToggleViewportMaximized)) {
        ctx.dispatch(actions::ToggleViewportMaximized{});
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::ToggleEditorUi)) {
        ctx.submitAction({state::EditorActionType::ToggleEditorUi});
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::OpenExport)) {
        if (state::editor::canOpenExport(ctx.ui)) {
            ctx.dispatch(actions::OpenExportDialog{});
        }
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::DeleteSelection)) {
        ctx.dispatch(actions::DeleteSelection{});
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::AddKeyframe)) {
        ctx.dispatch(actions::AddKeyframeAtPlayhead{});
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::AddCameraTrack)) {
        ctx.submitAction({state::EditorActionType::AddFreeCamera});
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::ToggleFollowPerspective)) {
        if (ctx.state.followingRecordedPlayer) {
            state::EditorAction action{state::EditorActionType::SetFollowThirdPerson};
            action.value = !ctx.state.followThirdPerson;
            ctx.submitAction(std::move(action));
            return;
        }
        if (!ctx.state.allowFreeCamThirdPerson) {
            return;
        }
        // Free-cam with third-person allowed: let native perspective toggle handle F5.
    }
    if (input::KeyMap::pressed(EditorKeybind::SelectCamera1)) {
        ctx.dispatch(actions::SelectCameraByIndex{0});
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::SelectCamera2)) {
        ctx.dispatch(actions::SelectCameraByIndex{1});
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::SelectCamera3)) {
        ctx.dispatch(actions::SelectCameraByIndex{2});
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::JumpStart)) {
        mTimelinePanel.seekSmartEdge(ctx, false);
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::JumpEnd)) {
        mTimelinePanel.seekSmartEdge(ctx, true);
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::SeekTickLeft, true)) {
        mTimelinePanel.seekRelative(ctx, -1);
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::SeekTickRight, true)) {
        mTimelinePanel.seekRelative(ctx, 1);
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::SeekSecondLeft, true)) {
        mTimelinePanel.seekRelative(ctx, -20);
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::SeekSecondRight, true)) {
        mTimelinePanel.seekRelative(ctx, 20);
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::PreviousEditPoint, true)) {
        mTimelinePanel.seekAdjacentEditPoint(ctx, false);
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::NextEditPoint, true)) {
        mTimelinePanel.seekAdjacentEditPoint(ctx, true);
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::ZoomOutTimeline, true)) {
        ctx.dispatch(actions::ZoomTimelineOut{});
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::ZoomInTimeline, true)) {
        ctx.dispatch(actions::ZoomTimelineIn{});
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::ResetTimelineZoom)) {
        ctx.dispatch(actions::ResetTimelineZoom{});
        return;
    }
    auto stepUiScale = [&](int direction) {
        float const currentEffective =
            ctx.uiMetrics.isTouch()
                ? (ctx.ui.uiScaleFactor > 0.0f ? ctx.ui.uiScaleFactor : densityUiScaleTierFactor(ctx.ui.uiScaleTier))
                : calculateEffectiveReplayUIScale(
                      ctx.ui.uiScaleTier,
                      ctx.ui.uiScaleFactor,
                      ImGui::GetIO().DisplaySize.y
                  );
        float const next = stepUiScaleFactor(currentEffective, direction, core::ui::kUiScaleStepCoarse);
        ctx.dispatch(actions::SetUiScaleFactor{next});
        auto const percent = std::lround(next * 100.0f);
        ctx.dispatch(actions::ShowToast{
            std::format("{}: {}%", "playback.refactorEditor.inspector.uiScale"_tr(), percent),
            1.2f
        });
    };
    if (input::KeyMap::pressed(EditorKeybind::IncreaseUiScale)) {
        stepUiScale(1);
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::DecreaseUiScale)) {
        stepUiScale(-1);
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::ResetUiScale)) {
        ctx.dispatch(actions::SetUiScaleTier{core::ui::UiScaleTier::Auto});
        float const autoScale =
            ctx.uiMetrics.isTouch()
                ? densityUiScaleTierFactor(core::ui::UiScaleTier::Auto)
                : calculateReplayUIScale(core::ui::UiScaleTier::Auto, ImGui::GetIO().DisplaySize.y);
        ctx.dispatch(actions::ShowToast{
            std::format(
                "{}: {} ({}%)",
                "playback.refactorEditor.inspector.uiScale"_tr(),
                "playback.refactorEditor.inspector.uiScaleAuto"_tr(),
                std::lround(autoScale * 100.0f)
            ),
            1.2f
        });
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::TogglePlayback)) {
        mTimelinePanel.flushDebouncedSeek(ctx);
        ctx.submitAction({state::EditorActionType::TogglePause});
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::MarkExportIn)) {
        int const tick = std::clamp(mTimelinePanel.displayTick(ctx), 0, std::max(0, ctx.state.totalTicks));
        mTimelinePanel.flushDebouncedSeek(ctx);
        ctx.dispatch(actions::MarkExportPoint{true, tick});
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::MarkExportOut)) {
        int const tick = std::clamp(mTimelinePanel.displayTick(ctx), 0, std::max(0, ctx.state.totalTicks));
        mTimelinePanel.flushDebouncedSeek(ctx);
        ctx.dispatch(actions::MarkExportPoint{false, tick});
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::JumpExportIn)) {
        int const inTick  = ctx.ui.exportUi.startTick.value_or(-1);
        int const outTick = ctx.ui.exportUi.endTick.value_or(-1);
        mTimelinePanel.seekTo(
            ctx,
            state::editing::TimelineNavigation::resolveExportPointTick(ctx.state.totalTicks, inTick, outTick, false)
        );
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::JumpExportOut)) {
        int const inTick  = ctx.ui.exportUi.startTick.value_or(-1);
        int const outTick = ctx.ui.exportUi.endTick.value_or(-1);
        mTimelinePanel.seekTo(
            ctx,
            state::editing::TimelineNavigation::resolveExportPointTick(ctx.state.totalTicks, inTick, outTick, true)
        );
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::DecreaseSpeed, true)) {
        ctx.submitAction({state::EditorActionType::DecreaseSpeed});
        return;
    }
    if (input::KeyMap::pressed(EditorKeybind::IncreaseSpeed, true)) {
        ctx.submitAction({state::EditorActionType::IncreaseSpeed});
    }
}

} // namespace playback::editor::ui
