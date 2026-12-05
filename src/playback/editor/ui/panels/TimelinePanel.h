#pragma once

#include "playback/editor/ui/PanelContext.h"
#include "playback/editor/ui/components/Animator.h"
#include "playback/editor/ui/components/TimelineScale.h"
#include "playback/editor/ui/components/TrackTreeModel.h"
#include "playback/editor/ui/panels/TimelineToolbarLayout.h"
#include "playback/state/EditorAction.h"

#include "imgui.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace playback::keyframe {
class SpeedTimeMapping;
}

namespace playback::editor::ui {

class TimelinePanel {
public:
    struct DisplayOptions {
        bool compactSheetMode{false};   // Hides desktop toolbar, V/B/C/P tool strip & track search bar for Mobile 42% BottomSheet
        bool showOverviewMinimap{true}; // Renders the thin full-replay overview minimap bar above the ruler
    };

    void draw(PanelContext const& ctx, bool allowInput);
    void draw(PanelContext const& ctx, bool allowInput, DisplayOptions const& options);

    void seekTo(PanelContext const& ctx, int tick);
    void seekRelative(PanelContext const& ctx, int tickDelta);
    void seekSmartEdge(PanelContext const& ctx, bool toEnd);
    void seekAdjacentEditPoint(PanelContext const& ctx, bool forward);
    bool addKeyframeAtPlayhead(PanelContext const& ctx);
    // Always a camera keyframe, even while a speed, freeze or other non-camera track is selected.
    bool                      addCameraKeyframeAtPlayhead(PanelContext const& ctx);
    [[nodiscard]] std::string addCameraKeyframeBlockedReason(PanelContext const& ctx) const;
    bool deleteSelection(PanelContext const& ctx);
    bool selectAllKeyframes(PanelContext const& ctx);
    // Copies the selected keyframes; paste keeps their spacing and lands the earliest one on the playhead.
    bool copySelection(PanelContext const& ctx);
    bool pasteAtPlayhead(PanelContext const& ctx);
    bool               addMarkerAtPlayhead(PanelContext const& ctx);
    [[nodiscard]] bool canSplitClipAtPlayhead(PanelContext const& ctx) const;
    bool               splitClipAtPlayhead(PanelContext const& ctx);
    [[nodiscard]] bool canTrimClipAtPlayhead(PanelContext const& ctx, bool trimIn) const;
    bool               trimClipAtPlayhead(PanelContext const& ctx, bool trimIn);
    void seekAdjacentMarker(PanelContext const& ctx, bool forward);
    void zoomIn();
    void zoomOut();
    void resetZoom();

    [[nodiscard]] float trackListWidthRatio() const { return mTrackListWidthRatio; }
    [[nodiscard]] float zoomScale() const { return mZoomScale; }
    // Height of the toolbar at this panel width: one row, or two once the groups have to wrap.
    [[nodiscard]] float toolbarHeight(PanelContext const& ctx, float width) const;
    [[nodiscard]] float horizontalScroll() const { return mScrollX; }
    void                setViewPreferences(float trackListWidthRatio, float zoomScale, float horizontalScroll);

    [[nodiscard]] bool isSnapEnabled() const { return mSnapEnabled; }
    void               setSnapEnabled(bool enabled) { mSnapEnabled = enabled; }
    void               toggleSnap() { mSnapEnabled = !mSnapEnabled; }

    [[nodiscard]] TimelineTool tool() const { return mTool; }
    void                       setTool(TimelineTool tool) { mTool = tool; }

    void              applyPendingSelection(PanelContext const& ctx);
    void              flushDebouncedSeek(PanelContext const& ctx);
    [[nodiscard]] int displayTick(PanelContext const& ctx) const;
    void queueCameraKeyframeSelection(std::string cameraId, int tick);
    void queueSpeedKeyframeSelection(int tick);
    void queueFreezeKeyframeSelection(int tick);
    void queueTimelapseKeyframeSelection(int tick);
    void queueTimeOfDayKeyframeSelection(int tick);
    void queueWeatherKeyframeSelection(int tick);

private:
    struct Layout {
        ImVec2                fullMin{};
        ImVec2                fullMax{};
        float                 titleBottom{};
        float                 sceneTabBottom{};
        float                 overviewTop{};
        float                 overviewHeight{};
        float                 rulerTop{};
        float                 headerHeight{};
        float                 bodyTop{};
        float                 camerasTop{};
        float                 bodyBottom{};
        float                 toolStripRight{};
        float                 listLeft{};
        float                 listWidth{};
        float                 canvasLeft{};
        float                 canvasWidth{};
        bool                  compactSheetMode{false};
        timeline_toolbar::Fit toolbarFit{};
    };

    struct DrawPass {
        PanelContext const&                                  ctx;
        Layout const&                                        layout;
        TimelineScale const&                                 scale;
        ImDrawList*                                          drawList{nullptr};
        bool                                                 allowInput{false};
        float                                                uiScale{1.0f};
        ImVec2                                               mouse{};
        bool                                                 shiftSnap{false};
        float                                                keyRadius{};
        float                                                keyHitRadius{};
        float                                                keyHitExtra{};
        ImVec2                                               boxMin{};
        ImVec2                                               boxMax{};
        int                                                  displayTick{};
        bool                                                 clickConsumed{false};
        std::vector<state::editing::model::SelectedKeyframe> boxHits;
        std::vector<state::editing::model::SelectedClipCut>  cutBoxHits;
        std::vector<int>                                     timeOfDayBoxHits;
        std::vector<int>                                     weatherBoxHits;
        state::editing::model::SelectedClip const*           selectedClip{nullptr};
        keyframe::SpeedTimeMapping const*                    audioTimeMapping{nullptr};

        [[nodiscard]] bool boxContains(float x, float centerY) const {
            return x + keyRadius >= boxMin.x && x - keyRadius <= boxMax.x && centerY + keyRadius >= boxMin.y
                && centerY - keyRadius <= boxMax.y;
        }

        [[nodiscard]] int tickFromMouse() const {
            return std::clamp(scale.tickAt(ImGui::GetMousePos().x), 0, ctx.state.totalTicks);
        }
    };

    struct RowMetrics {
        float rowTop{};
        float rowBottom{};
        float blockTop{};
        float blockBot{};
        float keyCenterY{};
        float cornerFontSize{};
        float cornerH{};
        float cornerCenterY{};
        float eyeIconSize{};
        float belowFontSize{};
    };

    struct ClipboardKey {
        std::string                           cameraId;
        int                                   offset{};
        state::editing::model::CameraKeyframe pose;
    };

    void                      submitSeek(PanelContext const& ctx, int tick);
    void                      submitSeekNow(PanelContext const& ctx, int tick);
    void                      syncSeekState(PanelContext const& ctx);
    void                      updatePendingSeek(PanelContext const& ctx);
    [[nodiscard]] bool        isSeekInFlight(PanelContext const& ctx) const;
    [[nodiscard]] std::string resolveKeyframeTargetCamera(PanelContext const& ctx) const;
    // Single-camera clips go to `targetCameraId` when given; multi-camera clips return to their own tracks.
    bool pasteKeyframes(PanelContext const& ctx, int anchorTick, std::string const& targetCameraId);
    // Shift-drag snapping onto keyframes, markers, the playhead, in/out and segment edges within a few pixels.
    // The thing being dragged is excluded so it does not stick to its own position.
    int snapToEditPoints(
        PanelContext const&                                 ctx,
        int                                                 tick,
        float                                               pixelsPerTick,
        bool                                                includePlayhead,
        bool                                                includeExportRange,
        std::function<bool(std::string const&, int)> const& skipKey,
        std::string_view                                    skipMarkerId,
        std::string_view                                    skipClipId           = {},
        std::optional<int>                                  skipSpeedKeyTick     = std::nullopt,
        std::optional<int>                                  skipFreezeKeyTick    = std::nullopt,
        std::optional<int>                                  skipTimelapseKeyTick = std::nullopt,
        std::string_view                                    skipAudioClipId      = {},
        std::function<bool(int)> const&                     skipTimeOfDayKey     = {},
        std::function<bool(int)> const&                     skipWeatherKey       = {}
    );
    bool addMarkerAt(PanelContext const& ctx, int tick);
    bool addFreezeKeyframeAt(PanelContext const& ctx, int tick);
    bool addTimelapseKeyframeAt(PanelContext const& ctx, int tick);
    bool addTimeOfDayKeyframeAt(PanelContext const& ctx, int tick);
    bool addWeatherKeyframeAt(PanelContext const& ctx, int tick);
    bool promptAndAddAudioClip(PanelContext const& ctx, std::string const& trackId, int tick);
    // Selections that point at objects an queued action has not created yet; applied once they exist.
    void                      clearPendingSelection();
    void queueKeyframeSelection(std::vector<state::editing::model::SelectedKeyframe> keys);
    void queueMarkerSelection(std::string markerId);
    void                      queueSpeedTrackSelection();
    void                      queueFreezeTrackSelection();
    void                      queueTimelapseTrackSelection();
    void                      queueTimeOfDayTrackSelection();
    void                      queueTimeOfDayKeyframesSelection(std::vector<int> ticks);
    void                      queueWeatherTrackSelection();
    void                      queueWeatherKeyframesSelection(std::vector<int> ticks);
    void                      queueAudioTrackSelection(std::string trackId);
    void                      queueAudioClipSelection(std::string trackId, std::string clipId);
    [[nodiscard]] std::string markerAt(
        PanelContext const&  ctx,
        Layout const&        layout,
        TimelineScale const& scale,
        ImVec2               mouse
    ) const;
    void drawMarkers(PanelContext const& ctx, Layout const& layout, TimelineScale const& scale);

    void drawTitleRow(PanelContext const& ctx, Layout const& layout, int displayTick);
    void drawSceneTabs(PanelContext const& ctx, Layout const& layout, bool allowInput);
    void drawOverviewMinimap(PanelContext const& ctx, Layout const& layout, int displayTick, bool allowInput);
    void drawToolStrip(PanelContext const& ctx, Layout const& layout, bool allowInput);
    void drawTrackHeaders(PanelContext const& ctx, Layout const& layout, bool allowInput);
    // Drawn after the track rows so the row bands do not cover it.
    void drawRuler(PanelContext const& ctx, Layout const& layout, TimelineScale const& scale, int displayTick);
    void drawTrackGrid(PanelContext const& ctx, Layout const& layout, TimelineScale const& scale);
    // In/out markers for the export range, drawn over the canvas and draggable by their handles.
    void drawExportRange(PanelContext const& ctx, Layout const& layout, TimelineScale const& scale, bool allowInput);

    void drawContextMenus(PanelContext const& ctx);

    [[nodiscard]] int snapTick(int tick, int totalTicks) const;

    void drawSpeedTrackRow(DrawPass& pass, RowMetrics const& rowMetrics);
    void drawFreezeTrackRow(DrawPass& pass, RowMetrics const& rowMetrics);
    void drawTimelapseTrackRow(DrawPass& pass, RowMetrics const& rowMetrics);
    void drawTimeOfDayTrackRow(DrawPass& pass, RowMetrics const& rowMetrics);
    void drawWeatherTrackRow(DrawPass& pass, RowMetrics const& rowMetrics);
    void drawAudioTrackRow(DrawPass& pass, TrackTreeRow const& row, RowMetrics const& rowMetrics);
    void drawCameraTrackRow(DrawPass& pass, TrackTreeRow const& row, RowMetrics const& rowMetrics);

    void handleCanvasLongPress(DrawPass& pass);
    void updateActiveDrags(DrawPass& pass);
    void updatePlayheadAndBoxSelect(DrawPass& pass);

    void drawRangeBar(PanelContext const& ctx, Layout const& layout, bool allowInput);
    [[nodiscard]] timeline_toolbar::GroupWidths toolbarWidths(PanelContext const& ctx) const;
    float drawTimecodeReadout(PanelContext const& ctx, float height, int displayTick, bool showTotal);
    void  drawTransportGroup(PanelContext const& ctx, float height, float startX);
    void  drawExportRangeGroup(PanelContext const& ctx, float rowY, float startX);

    TrackTreeModel mTrackTree;
    Animator       mAnimator;
    TimelineTool   mTool{TimelineTool::Select};
    std::string    mLastActiveSceneId;
    float          mZoomScale{1.0f};
    float          mScrollX{};
    float          mScrollY{};
    float                                 mTrackListWidthRatio{0.18f};
    int                                   mPendingSeekTick{-1};
    int                                   mSubmittedSeekTick{-1};
    int                                   mSeekSubmitFrame{-1};
    bool                                  mObservedSeekPending{false};
    bool                                  mHasDebouncedSeek{false};
    bool                                  mHasLastSeekSubmitTime{false};
    std::chrono::steady_clock::time_point mLastSeekSubmitTime{};
    std::chrono::steady_clock::time_point mDebouncedSeekDeadline{};
    bool                                  mHasLastPaused{false};
    bool                                  mLastPaused{false};
    std::string                           mLastProjectPath;
    int                                   mRulerDragTick{-1};
    std::string    mTrackSearch;
    bool           mSnapEnabled{true};
    bool           mDraggingPlayhead{};
    // 0 none, 1 in marker, 2 out marker.
    int         mExportMarkerDrag{};
    float       mExportMarkerDragStartMouseX{};
    bool        mExportMarkerDragMoved{false};
    int         mExportDragInTick{-1};
    int         mExportDragOutTick{-1};
    std::string mDraggingKeyframeCameraId;
    float       mDraggingKeyframeStartMouseX{};
    int         mDraggingKeyframeStartTick{};
    int         mDraggingKeyframeTick{};
    bool        mDraggingKeyframeMoved{};
    // Range-bar drag: 0 none, 1 left handle, 2 right handle, 3 whole window.
    int   mRangeDragMode{};
    float mRangeDragOriginX{};
    float mRangeDragOriginScroll{};
    float mRangeDragOriginZoom{1.0f};
    // Overview minimap window pan drag state.
    bool  mDraggingOverviewWindow{false};
    float mOverviewDragAnchorOffset{0.0f};
    // Right-click menus. The tick is captured when the menu opens so it does not follow the cursor.
    std::string                                           mKeyframeMenuCameraId;
    int                                                   mKeyframeMenuTick{-1};
    int                                                   mKeyframeMenuTickEdit{-1};
    bool                                                  mKeyframeMenuGroup{};
    std::vector<ClipboardKey>                             mKeyframeClipboard;
    std::string                                           mLaneMenuCameraId;
    int                                                   mLaneMenuTick{-1};
    std::string                                           mTrackMenuCameraId;
    // The camera whose track row is being dragged to a new priority; empty when no reorder is in progress.
    std::string mTrackDragCameraId;
    // Set after Escape cancels a track drag so holding the button down does not immediately start it again.
    bool                                                  mTrackDragCancelled{};
    int                                                   mRulerMenuTick{-1};
    // Inline rename field of the track menu; refilled whenever the menu targets another camera.
    std::string                                           mRenameCameraId;
    std::array<char, 128>                                 mRenameBuffer{};
    // Scene tabs, clip context menu, inline rename, and drag state.
    std::string           mSceneMenuId;
    std::string           mSceneRenameId;
    bool                  mFocusSceneRename{false};
    std::array<char, 128> mSceneRenameBuffer{};
    std::string           mClipMenuClipId;
    int                   mClipMenuTick{-1};
    std::string           mClipRenameId;
    bool                  mFocusClipRename{false};
    std::array<char, 128> mClipRenameBuffer{};
    // 0 none, 1 trim in, 2 trim out, 3 move.
    int         mClipDragMode{};
    std::string mClipDragCameraId;
    std::string mClipDragId;
    float       mClipDragStartMouseX{};
    int         mClipDragOrigInTick{};
    int         mClipDragOrigOutTick{};
    int         mClipDragInTick{};
    int         mClipDragOutTick{};
    bool        mClipDragMoved{};

    // Grabbing a key that is part of a multi-selection moves the whole set by one delta.
    bool mGroupDrag{};
    int  mGroupDragDelta{};
    // A press on empty canvas becomes a box select once it travels a few pixels; otherwise it is a click.
    bool        mBoxPending{};
    bool        mBoxSelecting{};
    bool        mBoxAdditive{};
    ImVec2      mBoxStart{};
    std::string mBoxClickCameraId;
    std::string mBoxClickClipId;
    int         mBoxClickKeyTick{-1};
    bool        mBoxClickTimeOfDay{};
    bool        mBoxClickWeather{};
    bool        mPenPendingAdd{};
    bool        mPenPendingTimeOfDay{};
    bool        mPenPendingWeather{};
    int         mPenPendingTick{-1};
    // Marker pins live in the ruler band: drag to move, right-click for the menu.
    std::string           mMarkerDragId;
    float                 mMarkerDragStartX{};
    int                   mMarkerDragTick{-1};
    bool                  mMarkerDragMoved{};
    std::string           mMarkerMenuId;
    std::string           mMarkerRenameId;
    std::array<char, 128> mMarkerRenameBuffer{};
    int                   mSnapGuideTick{-1};

    std::vector<state::editing::model::SelectedKeyframe> mPendingKeySelection;
    std::string                                          mPendingMarkerSelection;
    bool                                                 mPendingSpeedTrackSelection{false};
    std::optional<int>                                   mPendingSpeedKeyframeSelection;
    bool                                                 mPendingFreezeTrackSelection{false};
    std::optional<int>                                   mPendingFreezeKeyframeSelection;
    bool                                                 mPendingTimelapseTrackSelection{false};
    std::optional<int>                                   mPendingTimelapseKeyframeSelection;
    bool                                                 mPendingTimeOfDayTrackSelection{false};
    std::optional<int>                                   mPendingTimeOfDayKeyframeSelection;
    std::vector<int>                                     mPendingTimeOfDayKeyframesSelection;
    bool                                                 mPendingWeatherTrackSelection{false};
    std::optional<int>                                   mPendingWeatherKeyframeSelection;
    std::vector<int>                                     mPendingWeatherKeyframesSelection;
    std::string                                          mPendingAudioTrackSelection;
    std::string                                          mPendingAudioClipTrackId;
    std::string                                          mPendingAudioClipId;
    int                                                  mPendingSelectionFrames{};

    int   mDraggingSpeedKeyframeOriginTick{-1};
    float mDraggingSpeedKeyframeStartMouseX{};
    int   mDraggingSpeedKeyframeTick{-1};
    bool  mDraggingSpeedKeyframeMoved{};
    int   mSpeedKeyframeMenuTick{-1};
    int   mSpeedLaneMenuTick{-1};

    int   mDraggingFreezeKeyframeOriginTick{-1};
    float mDraggingFreezeKeyframeStartMouseX{};
    int   mDraggingFreezeKeyframeTick{-1};
    bool  mDraggingFreezeKeyframeMoved{};
    int   mFreezeKeyframeMenuTick{-1};
    int   mFreezeLaneMenuTick{-1};

    int   mDraggingTimelapseKeyframeOriginTick{-1};
    float mDraggingTimelapseKeyframeStartMouseX{};
    int   mDraggingTimelapseKeyframeTick{-1};
    bool  mDraggingTimelapseKeyframeMoved{};
    int   mTimelapseKeyframeMenuTick{-1};
    int   mTimelapseLaneMenuTick{-1};

    int   mDraggingTimeOfDayKeyframeOriginTick{-1};
    float mDraggingTimeOfDayKeyframeStartMouseX{};
    int   mDraggingTimeOfDayKeyframeTick{-1};
    bool  mDraggingTimeOfDayKeyframeMoved{};
    bool  mTimeOfDayGroupDrag{};
    int   mTimeOfDayGroupDragDelta{};
    int   mTimeOfDayKeyframeMenuTick{-1};
    bool  mTimeOfDayKeyframeMenuGroup{};
    int   mTimeOfDayLaneMenuTick{-1};

    int   mDraggingWeatherKeyframeOriginTick{-1};
    float mDraggingWeatherKeyframeStartMouseX{};
    int   mDraggingWeatherKeyframeTick{-1};
    bool  mDraggingWeatherKeyframeMoved{};
    bool  mWeatherGroupDrag{};
    int   mWeatherGroupDragDelta{};
    int   mWeatherKeyframeMenuTick{-1};
    bool  mWeatherKeyframeMenuGroup{};
    int   mWeatherLaneMenuTick{-1};

    std::string mDraggingAudioTrackId;
    std::string mDraggingAudioClipId;
    float       mDraggingAudioStartMouseX{};
    int         mDraggingAudioOriginTick{-1};
    int         mDraggingAudioDraftTick{-1};
    bool        mDraggingAudioMoved{};
    std::string mAudioTrackMenuId;
    int         mAudioLaneMenuTick{-1};
    std::string mAudioClipMenuTrackId;
    std::string mAudioClipMenuClipId;

    struct OutputDurationCache {
        bool                                  valid{};
        int                                   totalTicks{};
        bool                                  camerasEmpty{};
        state::editing::model::SpeedTrack     speedTrack;
        state::editing::model::TimelapseTrack timelapseTrack;
        std::vector<std::pair<int, int>>      slices;
        double                                outputSeconds{};
    } mOutputDurationCache;

    struct PendingAudioPick {
        struct Result {
            std::string           trackId;
            int                   tick{0};
            std::filesystem::path path;
        };

        std::mutex            mutex;
        std::optional<Result> result;
    };
    std::shared_ptr<PendingAudioPick> mPendingAudioPick{std::make_shared<PendingAudioPick>()};
};

} // namespace playback::editor::ui
