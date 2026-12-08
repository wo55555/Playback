#pragma once

#include "playback/configuration/Config.h"
#include "playback/core/ui/AdaptiveLayoutSolver.h"
#include "playback/editor/graphics/ReplayUILayout.h"
#include "playback/editor/ui/PanelContext.h"
#include "playback/state/EditorAction.h"
#include "playback/state/EditorState.h"
#include "playback/state/editing/models/SelectionModel.h"

#include "EditorTheme.h"
#include "modes/EditMode.h"
#include "modes/RenderMode.h"
#include "panels/DetailsPanel.h"
#include "panels/StatusPanel.h"
#include "panels/TimelinePanel.h"
#include "panels/ViewportPanel.h"
#include "playback/editor/ui/components/EditorToast.h"
#include "playback/editor/ui/components/Splitter.h"
#include "playback/editor/ui/components/TouchCameraRig.h"
#include "playback/editor/ui/menus/EditorMenuBar.h"
#include "playback/editor/ui/modes/ModeManager.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace playback::editor::ui {

class ReplayEditor : public EditorCommands {
public:
    static ReplayEditor& getInstance();

    void initialize();
    void shutdown();
    void saveLayoutPreferences() const;

    void draw(playback::state::EditorState const& state, SubmitAction const& submit);

    void handleKeyboardShortcuts();
    void updateFollowExitTap();

    [[nodiscard]] playback::state::EditorState const&          state() const;
    [[nodiscard]] state::editing::model::SelectionModel const& selection() const { return mSelection; }
    state::editing::model::SelectionModel&                     selection() { return mSelection; }
    void                                                       submitAction(playback::state::EditorAction action) const;

    void                       seekTo(int tick) override;
    void                       seekRelative(int tickDelta) override;
    void                       undo(std::size_t steps = 1) override;
    void                       redo(std::size_t steps = 1) override;
    void                       toggleViewportMaximized() override { mViewportMaximized = !mViewportMaximized; }
    [[nodiscard]] bool         isViewportMaximized() const override { return mViewportMaximized; }
    void                       toggleCameraPath() override;
    [[nodiscard]] bool         isCameraPathVisible() const override { return mCameraPathVisible; }
    bool                       deleteSelection() override;
    bool                       addKeyframeAtPlayhead() override;
    bool                       addCameraKeyframeAtPlayhead() override;
    [[nodiscard]] std::string  addCameraKeyframeBlockedReason() override;
    bool                       selectAllKeyframes() override;
    bool                       copySelection() override;
    bool                       pasteAtPlayhead() override;
    bool                       addMarkerAtPlayhead() override;
    bool                       canSplitClipAtPlayhead() override;
    bool                       splitClipAtPlayhead() override;
    bool                       canTrimClipAtPlayhead(bool trimIn) override;
    bool                       trimClipAtPlayhead(bool trimIn) override;
    bool                       toggleSelectedClipExport() override;
    [[nodiscard]] TimelineTool timelineTool() const override { return mTimelinePanel.tool(); }
    void                       setTimelineTool(TimelineTool tool) override { mTimelinePanel.setTool(tool); }
    bool                       selectCameraByIndex(std::size_t index);

    [[nodiscard]] bool isInfoOverlayVisible() const override { return mViewportPanel.isInfoOverlayVisible(); }
    void               setInfoOverlayVisible(bool visible) override;
    [[nodiscard]] bool isAutoPreviewEnabled() const override { return mViewportPanel.isAutoPreviewEnabled(); }
    void               setAutoPreviewEnabled(bool enabled) override;
    [[nodiscard]] guides::GuideSet compositionGuides() const override { return mViewportPanel.compositionGuides(); }
    void                           setCompositionGuides(guides::GuideSet set) override;
    [[nodiscard]] bool             isSnapEnabled() const override { return mTimelinePanel.isSnapEnabled(); }
    void                           setSnapEnabled(bool enabled) override;
    [[nodiscard]] float            videoAspectRatio() const override { return mVideoAspectRatio; }
    void                           setVideoAspectRatio(float ratio) override;
    void                           openExportDialog() override;
    void                           openExportSingleClip(std::string const& clipId) override;
    void                           openExportScene(std::string const& sceneId) override;
    [[nodiscard]] int              exportStartTick() const override;
    [[nodiscard]] int              exportEndTick() const override;
    [[nodiscard]] int              exportFps() const override { return mDetailsPanel.exportPage().fps(); }
    [[nodiscard]] exporting::ExportReadiness const& exportReadiness() const override {
        return mDetailsPanel.exportPage().readiness();
    }
    void                      setExportRange(int inTick, int outTick) override;
    void                      markExportPoint(bool isIn) override;
    void                      clearExportRange() override;
    [[nodiscard]] UiScaleTier uiScaleTier() const override { return mUiScaleTier; }
    void                      setUiScaleTier(UiScaleTier tier) override;

    [[nodiscard]] core::ui::LayoutPreference      layoutPreference() const override { return mLayoutPreference; }
    void                                          setLayoutPreference(core::ui::LayoutPreference pref) override;
    [[nodiscard]] std::optional<ports::InputMode> simulatedInputMode() const override;
    void                                          setSimulatedInputMode(std::optional<ports::InputMode> mode) override;
    [[nodiscard]] bool isInspectorDrawerOpen() const override { return mInspectorDrawerOpen; }
    void               setInspectorDrawerOpen(bool open) override { mInspectorDrawerOpen = open; }
    [[nodiscard]] bool isCompactTimelineExpanded() const override { return mCompactTimelineExpanded; }
    void               setCompactTimelineExpanded(bool expanded) override;
    [[nodiscard]] bool isTouchVirtualJoystickEnabled() const override { return mShowTouchVirtualJoystick; }
    void               setTouchVirtualJoystickEnabled(bool enabled) override;

    [[nodiscard]] bool  isHudElementShown(visuals::HudElement element) const override;
    void                setHudElementShown(visuals::HudElement element, bool shown) override;
    [[nodiscard]] bool  isPreviewAudioMuted() const override;
    void                setPreviewAudioMuted(bool muted) override;
    [[nodiscard]] float previewAudioVolume() const override;
    void                setPreviewAudioVolume(float volume, bool commit) override;
    [[nodiscard]] bool  isPreviewSilentWhilePaused() const override;
    void                setPreviewSilentWhilePaused(bool silent) override;

    [[nodiscard]] ShortcutKeyframeLensMode shortcutKeyframeLensMode() const override {
        return mShortcutKeyframeLensMode;
    }
    void setShortcutKeyframeLensMode(ShortcutKeyframeLensMode mode) override;
    void adjustThirdPersonOrbit(float deltaYaw, float deltaPitch, float deltaDistance) override;
    void resetThirdPersonOrbit() override;
    void adjustFreeCamera(float forward, float right, float up, float deltaYaw, float deltaPitch) override;
    void showSelectionInspector() override;
    void focusCameraKeyframe(std::string const& cameraId, int tick) override;
    void focusSpeedKeyframe(int tick) override;
    void focusFreezeKeyframe(int tick) override;
    void focusTimelapseKeyframe(int tick) override;
    void focusTimeOfDayKeyframe(int tick) override;
    void focusWeatherKeyframe(int tick) override;
    [[nodiscard]] std::optional<std::array<int, 3>> pickBlock(
        state::editing::model::Vec3 const& origin,
        state::editing::model::Vec3 const& direction,
        float                              maxDistance
    ) const override;
    [[nodiscard]] uint64_t requestBlockPick(
        state::editing::model::Vec3 const& origin,
        state::editing::model::Vec3 const& direction,
        float                              maxDistance
    ) override;
    [[nodiscard]] BlockPickResult pollBlockPick(uint64_t token) const override;

    using BlockPickerFn = std::function<std::optional<
        std::array<int, 3>>(state::editing::model::Vec3 const&, state::editing::model::Vec3 const&, float)>;
    using BlockPickRequesterFn =
        std::function<uint64_t(state::editing::model::Vec3 const&, state::editing::model::Vec3 const&, float)>;
    using BlockPickPollerFn = std::function<BlockPickResult(uint64_t)>;
    void setBlockPicker(BlockPickerFn fn) { mBlockPicker = std::move(fn); }
    void setBlockPickRequester(BlockPickRequesterFn fn) { mBlockPickRequester = std::move(fn); }
    void setBlockPickPoller(BlockPickPollerFn fn) { mBlockPickPoller = std::move(fn); }

    void                      setGameTexture(ImTextureID texture) { mViewportPanel.setGameTexture(texture); }
    [[nodiscard]] ImTextureID gameTexture() const { return mViewportPanel.gameTexture(); }
    [[nodiscard]] bool        hasGameTexture() const { return mViewportPanel.hasGameTexture(); }
    [[nodiscard]] Rect        viewportVideoRect() const {
        if (mInspectorDrawerOpen && mEditorLayoutSolution.layoutClass == core::ui::LayoutClass::Compact) return {};
        return mViewportPanel.videoRect();
    }
    [[nodiscard]] Rect viewportOverlayRect() const {
        if (mShellOverlayRect.GetWidth() > 0.0f && mShellOverlayRect.GetHeight() > 0.0f) return mShellOverlayRect;
        return mViewportPanel.overlayRect();
    }
    [[nodiscard]] bool                 thirdPersonOrbitModeActive() const { return mThirdPersonOrbitModeActive; }
    [[nodiscard]] TouchCameraRigBounds lastTouchCameraRigBounds() const noexcept {
        return mTouchCameraRig.lastDrawnBounds();
    }
    void clearTouchCameraRigBounds() noexcept { mTouchCameraRig.clearLastDrawnBounds(); }

private:
    // Presets the inspector export page and shows it; false when an export cannot start now.
    bool prepareExportPage();
    ReplayEditor() = default;

    [[nodiscard]] PanelContext frameContext();

    bool mViewportMaximized{false};
    bool mCameraPathVisible{true};

    ModeManager&   mModeManager{ModeManager::getInstance()};
    EditorMenuBar  mMenuBar;
    Splitter       mSplitter;
    TouchCameraRig mTouchCameraRig;

    ViewportPanel mViewportPanel;
    DetailsPanel  mDetailsPanel;
    TimelinePanel mTimelinePanel;
    StatusPanel   mStatusPanel;

    EditMode   mEditMode;
    RenderMode mRenderMode;

    playback::state::EditorState const*   mFrameState{};
    SubmitAction const*                   mSubmit{};
    state::editing::model::SelectionModel mSelection;
    exporting::ExportState                mLastExportState{exporting::ExportState::Idle};
    EditorToast                           mToast;
    std::uint64_t                         mLastHistoryEventSeq{0};

    bool   mFollowExitTapArmed{false};
    bool   mExitHoldBlocked{false};
    float  mExitHoldSeconds{};
    double mLastTouchBackTimeSec{-10.0};
    bool   mEscapeConsumedByPopup{false};

    float                                mDetailsWidthRatio{0.235f};
    float                                mTimelineHeightRatio{0.26f};
    float                                mVideoAspectRatio{16.0f / 9.0f};
    UiScaleTier                          mUiScaleTier{UiScaleTier::Auto};
    ShortcutKeyframeLensMode             mShortcutKeyframeLensMode{ShortcutKeyframeLensMode::MatchPreview};
    bool                                 mThirdPersonOrbitModeActive{false};
    Rect                                 mShellOverlayRect{};
    core::ui::LayoutPreference           mLayoutPreference{core::ui::LayoutPreference::Auto};
    std::optional<core::ui::LayoutClass> mLastEditorLayoutClass{};
    core::ui::EditorLayoutSolution       mEditorLayoutSolution{};
    std::optional<ports::InputMode>      mSimulatedInputMode{};
    bool                                 mInspectorDrawerOpen{false};
    bool                                 mCompactTimelineExpanded{false};
    bool                                 mShowTouchVirtualJoystick{true};
    BlockPickerFn                        mBlockPicker;
    BlockPickRequesterFn                 mBlockPickRequester;
    BlockPickPollerFn                    mBlockPickPoller;

    struct TimelineViewPreferences {
        float zoomScale{1.0f};
        float horizontalScroll{};
    };

    std::map<std::string, TimelineViewPreferences> mTimelineViewPreferences;
    std::string                                    mActiveReplayPath;

    void loadLayoutPreferences();
    void syncTimelineViewPreferences(std::string_view replayPath);
    void updateExitHold(bool escapeConsumedByUi);

    friend class EditMode;
    friend class RenderMode;
    friend class DesktopWorkspaceShell;
    friend class CompactTouchShell;
};

void loadIgnoredCustomPacketsPreference();
void loadRecordingIndicatorPreference();
void saveRecordingIndicatorPreference(configuration::RecordingIndicatorPosition position);

} // namespace playback::editor::ui
