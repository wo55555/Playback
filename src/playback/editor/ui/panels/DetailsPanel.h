#pragma once

#include "playback/editor/ui/EditorFrameContext.h"
#include "playback/editor/ui/panels/ExportPage.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>

namespace playback::editor::ui {

class DetailsPanel {
public:
    enum class ChromeMode : uint8_t { VerticalRail, CompactTabs, DrawerHeader, TopTabs };

    void draw(EditorFrameContext const& ctx);
    void draw(EditorFrameContext const& ctx, ChromeMode chrome, bool* closeRequested = nullptr);
    void drawSettingsBody(EditorFrameContext const& ctx);

    [[nodiscard]] state::editor::InspectorPage page() const { return mPage; }
    void                                       setPage(state::editor::InspectorPage page) { mPage = page; }
    [[nodiscard]] state::editor::InspectorPage activePage() const { return mPage; }
    void                                       setActivePage(state::editor::InspectorPage page) { mPage = page; }
    [[nodiscard]] ExportPage&                  exportPage() { return mExportPage; }
    [[nodiscard]] ExportPage const&            exportPage() const { return mExportPage; }

private:
    void drawRail(EditorFrameContext const& ctx, float width, float height);
    void drawTopTabs(EditorFrameContext const& ctx, float width, float height);
    void drawCompactHeader(EditorFrameContext const& ctx, float width, float height, bool* closeRequested);
    void drawDrawerHeader(EditorFrameContext const& ctx, float width, float height, bool* closeRequested);
    void drawSelectionPage(EditorFrameContext const& ctx);
    void drawWorldPage(EditorFrameContext const& ctx);
    void drawWorldEntitiesCard(EditorFrameContext const& ctx);
    void drawWorldRenderFilterCard(EditorFrameContext const& ctx);
    void drawWorldEnvironmentCard(EditorFrameContext const& ctx);
    void drawWorldHudCard(EditorFrameContext const& ctx);
    void drawSettingsPage(EditorFrameContext const& ctx);
    void resetAudioDrafts();
    void resetSelectionDrafts();

    // Each returns true when it owns the current selection and has drawn it.
    bool drawClip(EditorFrameContext const& ctx);
    bool drawClipCuts(EditorFrameContext const& ctx);
    bool drawCamera(EditorFrameContext const& ctx);
    bool drawKeyframes(EditorFrameContext const& ctx);
    bool drawKeyframe(EditorFrameContext const& ctx);
    bool drawMarker(EditorFrameContext const& ctx);
    bool drawSpeedKeyframe(EditorFrameContext const& ctx);
    bool drawSpeedTrack(EditorFrameContext const& ctx);
    bool drawFreezeKeyframe(EditorFrameContext const& ctx);
    bool drawFreezeTrack(EditorFrameContext const& ctx);
    bool drawTimelapseKeyframe(EditorFrameContext const& ctx);
    bool drawTimelapseTrack(EditorFrameContext const& ctx);
    bool drawTimeOfDayKeyframes(EditorFrameContext const& ctx);
    bool drawTimeOfDayKeyframe(EditorFrameContext const& ctx);
    bool drawTimeOfDayTrack(EditorFrameContext const& ctx);
    bool drawWeatherKeyframes(EditorFrameContext const& ctx);
    bool drawWeatherKeyframe(EditorFrameContext const& ctx);
    bool drawWeatherTrack(EditorFrameContext const& ctx);
    bool drawAudioTrack(EditorFrameContext const& ctx);
    bool drawAudioClip(EditorFrameContext const& ctx);
    void drawOverview(EditorFrameContext const& ctx);
    void drawKeyframeInterpolationRows(
        EditorFrameContext const&                          ctx,
        state::editing::model::CameraEntity const&   camera,
        int                                          originalTick,
        state::editing::model::CameraKeyframe const& keyframe
    );

    state::editor::InspectorPage mPage{state::editor::InspectorPage::Selection};
    state::editor::InspectorPage mLastDrawnPage{state::editor::InspectorPage::Selection};
    std::string          mLastSelectionKey;
    // Local label buffer so typing is not overwritten by project state each frame.
    std::string                 mMarkerLabelId;
    std::array<char, 128>       mMarkerLabelBuffer{};
    bool                        mMarkerLabelEditing{};
    std::string                 mBezierDragCameraId;
    int                         mBezierDragTick{-1};
    int                         mBezierDragHandle{};
    state::editing::model::Vec2 mBezierDraftCtrl1{0.42f, 0.0f};
    state::editing::model::Vec2 mBezierDraftCtrl2{0.58f, 1.0f};
    std::string                 mLookAtOffsetDragCameraId;
    int                         mLookAtOffsetDragTick{-1};
    bool                        mLookAtOffsetDragging{false};
    float                       mLookAtOffsetDragValue{0.0f};
    int                         mSpeedBezierDragTick{-1};
    int                         mSpeedBezierDragHandle{};
    state::editing::model::Vec2 mSpeedBezierDraftCtrl1{0.42f, 0.0f};
    state::editing::model::Vec2 mSpeedBezierDraftCtrl2{0.58f, 1.0f};
    int                         mSpeedKeyDragTick{-1};
    bool                        mSpeedKeyDragging{false};
    float                       mSpeedKeyDragValue{1.0f};
    int                         mFreezeDelayDragTick{-1};
    bool                        mFreezeDelayDragging{false};
    int                         mFreezeDelayDragValue{0};
    std::optional<int>          mTimelapseTextTick;
    std::array<char, 64>        mTimelapseTextBuffer{};
    bool                        mTimelapseTextEditing{false};
    int                         mTimeOfDayBezierDragTick{-1};
    int                         mTimeOfDayBezierDragHandle{};
    state::editing::model::Vec2 mTimeOfDayBezierDraftCtrl1{0.42f, 0.0f};
    state::editing::model::Vec2 mTimeOfDayBezierDraftCtrl2{0.58f, 1.0f};
    int                         mTimeOfDayKeyDragTick{-1};
    bool                        mTimeOfDayKeyDragging{false};
    int                         mTimeOfDayKeyDragValue{6000};
    bool                                                                mDaytimeOverrideDragging{false};
    int                                                                 mDaytimeOverrideDragValue{6000};
    bool                                                                mWorldEntitiesOpen{true};
    bool                                                                mWorldRenderFilterOpen{true};
    bool                                                                mWorldEnvironmentOpen{true};
    // Frames left for the export page link to scroll the world page to the environment card.
    int                                                                 mScrollToEnvironment{};
    float                                                               mScrollToEnvironmentY{-1.0f};
    bool                                                                mWorldHudOpen{false};
    bool                                                                mWorldAudioOpen{true};
    std::array<char, 128>                                               mWorldEntitySearch{};
    int                                                                 mWorldEntityFilter{0};
    std::string                 mAudioTrackNameId;
    std::array<char, 128>       mAudioTrackNameBuffer{};
    bool                        mAudioTrackNameEditing{false};
    std::string                 mAudioTrackVolumeDragId;
    bool                        mAudioTrackVolumeDragging{false};
    float                       mAudioTrackVolumeDragValue{1.0f};
    std::string                 mAudioClipPathId;
    std::array<char, 512>       mAudioClipPathBuffer{};
    bool                        mAudioClipPathEditing{false};
    std::string                                                         mAudioClipVolumeDragId;
    bool                                                                mAudioClipVolumeDragging{false};
    float                                                               mAudioClipVolumeDragValue{1.0f};
    std::unordered_map<std::string, state::editing::model::CameraShake> mCameraShakeDrafts;
    // Entity names seen during this session (name, is a mob), for hidden rows whose entity is absent now.
    std::unordered_map<std::string, std::pair<std::string, bool>>       mSeenEntities;
    ExportPage                                                          mExportPage;

    struct PendingAudioPick {
        enum class Kind : uint8_t { AddClip, ReplaceClipPath };

        struct Result {
            Kind                  kind{Kind::AddClip};
            std::string           trackId;
            std::string           clipId;
            int                   tick{0};
            std::filesystem::path path;
        };

        std::mutex            mutex;
        std::optional<Result> result;
    };
    std::shared_ptr<PendingAudioPick> mPendingAudioPick{std::make_shared<PendingAudioPick>()};
};

} // namespace playback::editor::ui
