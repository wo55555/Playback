#include "TimelinePanel.h"
#include "TimelinePanelInternal.h"

#include "playback/core/i18n/I18n.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/components/TimelineScale.h"
#include "playback/editor/ui/components/Widgets.h"
#include "playback/state/editing/ClipOps.h"

#include "imgui.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <iterator>
#include <limits>
#include <optional>
#include <ranges>
#include <string>
#include <utility>
#include <vector>

namespace playback::editor::ui {
using namespace playback::state;
using namespace playback::i18n::literals;
using namespace timeline_detail;

void TimelinePanel::handleCanvasLongPress(DrawPass& pass) {
    auto const& ctx         = pass.ctx;
    auto const& state       = ctx.state;
    auto const& project     = state.project;
    auto const& layout      = pass.layout;
    auto const& scale       = pass.scale;
    bool const  allowInput  = pass.allowInput;
    float const uiScale     = pass.uiScale;
    float const keyRadius   = pass.keyRadius;
    float const keyHitExtra = pass.keyHitExtra;

    if (allowInput && ctx.gesture.longPressTriggered && !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId)) {
        ImVec2 const lpPos{ctx.gesture.longPressX, ctx.gesture.longPressY};
        if (contains({layout.canvasLeft, layout.rulerTop}, {layout.fullMax.x, layout.bodyBottom}, lpPos)) {
            mBoxPending    = false;
            mBoxSelecting  = false;
            mRulerDragTick = -1;
            mMarkerDragId.clear();
            mGroupDrag = false;
            mDraggingKeyframeCameraId.clear();
            mClipDragMode = 0;
            mClipDragCameraId.clear();
            mClipDragId.clear();
            mDraggingSpeedKeyframeOriginTick     = -1;
            mDraggingFreezeKeyframeOriginTick    = -1;
            mDraggingTimelapseKeyframeOriginTick = -1;
            mDraggingTimeOfDayKeyframeOriginTick = -1;
            mTimeOfDayGroupDrag                  = false;
            mDraggingWeatherKeyframeOriginTick   = -1;
            mWeatherGroupDrag                    = false;
            mDraggingAudioClipId.clear();
            mDraggingAudioTrackId.clear();

            if (lpPos.y < layout.bodyTop) {
                std::string const hitMarker = markerAt(ctx, layout, scale, lpPos);
                if (!hitMarker.empty()) {
                    auto const marker =
                        std::ranges::find(project->markers, hitMarker, &state::editing::model::Marker::id);
                    if (marker != project->markers.end()) {
                        ctx.selection.select(state::editing::model::SelectedMarker{hitMarker});
                        ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
                        mMarkerMenuId = hitMarker;
                        mMarkerRenameId.clear();
                        float const x = scale.xAt(static_cast<float>(marker->tick));
                        widgets::openAnchoredPopup("##timeline-marker-menu", {x, layout.rulerTop}, {x, layout.bodyTop});
                    }
                } else {
                    mRulerMenuTick = std::clamp(scale.tickAt(lpPos.x), 0, state.totalTicks);
                    ImVec2 const anchor{scale.xAt(static_cast<float>(mRulerMenuTick)), layout.rulerTop};
                    widgets::openAnchoredPopup("##timeline-ruler-menu", anchor, {anchor.x, layout.bodyTop});
                }
            } else {
                float       rowY    = layout.camerasTop - mScrollY;
                bool        handled = false;
                for (auto const& row : mTrackTree.rows()) {
                    float const rowPad    = cameraClipVPad(row.height, uiScale);
                    float const rowBottom = rowY + row.height;
                    if (lpPos.y >= rowY && lpPos.y < rowBottom) {
                        float const lpBlockTop = rowY + rowPad;
                        float const lpBlockBot = rowBottom - rowPad;
                        int         tick       = std::clamp(scale.tickAt(lpPos.x), 0, state.totalTicks);
                        if (mSnapEnabled) tick = snapTick(tick, state.totalTicks);
                        float const anchorX = scale.xAt(static_cast<float>(tick));
                        switch (row.kind) {
                        case TrackRowKind::Camera: {
                            if (row.cameraIndex >= 0 && row.cameraIndex < static_cast<int>(project->cameras.size())) {
                                auto const& camera     = project->cameras[row.cameraIndex];
                                float const        keyCenterY = cameraKeyframeCenterY(lpBlockTop, lpBlockBot);
                                std::optional<int> hitKeyTick;
                                float              hitKeyX      = 0.0f;
                                float              hitKeyRadius = keyRadius;
                                bool               hitKeySel    = false;
                                float              bestDist     = std::numeric_limits<float>::max();
                                for (auto const& [keyTick, _] : camera.keysByTick) {
                                    bool const  sel       = ctx.selection.isKeyframeSelected(camera.id, keyTick);
                                    float const kx        = scale.xAt(static_cast<float>(keyTick));
                                    float const radius    = sel ? keyRadius + 1.0f : keyRadius;
                                    float const hitRadius = radius + keyHitExtra;
                                    float const distX     = std::abs(lpPos.x - kx);
                                    if (distX <= hitRadius + 4.0f && std::abs(lpPos.y - keyCenterY) <= hitRadius + 5.0f
                                        && distX < bestDist) {
                                        bestDist     = distX;
                                        hitKeyTick   = keyTick;
                                        hitKeyX      = kx;
                                        hitKeyRadius = radius;
                                        hitKeySel    = sel;
                                    }
                                }
                                if (hitKeyTick.has_value()) {
                                    mKeyframeMenuCameraId = camera.id;
                                    mKeyframeMenuTick     = *hitKeyTick;
                                    mKeyframeMenuTickEdit = *hitKeyTick;
                                    mKeyframeMenuGroup    = hitKeySel && ctx.selection.keyframeCount() > 1;
                                    if (!mKeyframeMenuGroup) {
                                        ctx.selection.select(
                                            state::editing::model::SelectedKeyframe{camera.id, *hitKeyTick}
                                        );
                                        ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
                                    }
                                    widgets::openAnchoredPopup(
                                        "##timeline-keyframe-menu",
                                        {hitKeyX - hitKeyRadius, keyCenterY - hitKeyRadius},
                                        {hitKeyX + hitKeyRadius, keyCenterY + hitKeyRadius}
                                    );
                                } else {
                                    state::editing::model::Clip const* hitClip   = nullptr;
                                    float                              hitClipX0 = 0.0f;
                                    float                              hitClipX1 = 0.0f;
                                    for (auto const& clip : camera.clips) {
                                        float const cx0 =
                                            std::max(layout.canvasLeft, scale.xAt(static_cast<float>(clip.inTick)));
                                        float const cx1 =
                                            std::min(layout.fullMax.x, scale.xAt(static_cast<float>(clip.outTick)));
                                        if (cx1 > cx0 && lpPos.x >= cx0 && lpPos.x <= cx1) {
                                            hitClip   = &clip;
                                            hitClipX0 = cx0;
                                            hitClipX1 = cx1;
                                            break;
                                        }
                                    }
                                    if (hitClip) {
                                        ctx.selection.select(state::editing::model::SelectedClip{hitClip->id});
                                        ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
                                        mClipMenuClipId = hitClip->id;
                                        mClipMenuTick =
                                            std::clamp(scale.tickAt(lpPos.x), hitClip->inTick, hitClip->outTick);
                                        mClipRenameId.clear();
                                        mFocusClipRename = false;
                                        widgets::openAnchoredPopup(
                                            "##timeline-clip-menu",
                                            {hitClipX0, lpBlockTop},
                                            {hitClipX1, lpBlockBot}
                                        );
                                    } else {
                                        mLaneMenuCameraId = camera.id;
                                        mLaneMenuTick     = tick;
                                        widgets::openAnchoredPopup(
                                            "##timeline-lane-menu",
                                            {anchorX, lpBlockTop},
                                            {anchorX, lpBlockBot}
                                        );
                                    }
                                }
                            }
                            break;
                        }
                        case TrackRowKind::Speed:
                            mSpeedLaneMenuTick = tick;
                            ctx.selection.selectSpeedTrack();
                            ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
                            widgets::openAnchoredPopup(
                                "##timeline-speed-menu",
                                {anchorX, lpBlockTop},
                                {anchorX, lpBlockBot}
                            );
                            break;
                        case TrackRowKind::Freeze:
                            mFreezeLaneMenuTick = tick;
                            ctx.selection.selectFreezeTrack();
                            ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
                            widgets::openAnchoredPopup(
                                "##timeline-freeze-menu",
                                {anchorX, lpBlockTop},
                                {anchorX, lpBlockBot}
                            );
                            break;
                        case TrackRowKind::Timelapse:
                            mTimelapseLaneMenuTick = tick;
                            ctx.selection.selectTimelapseTrack();
                            ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
                            widgets::openAnchoredPopup(
                                "##timeline-timelapse-menu",
                                {anchorX, lpBlockTop},
                                {anchorX, lpBlockBot}
                            );
                            break;
                        case TrackRowKind::TimeOfDay:
                            mTimeOfDayLaneMenuTick = tick;
                            ctx.selection.selectTimeOfDayTrack();
                            ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
                            widgets::openAnchoredPopup(
                                "##timeline-time-of-day-menu",
                                {anchorX, lpBlockTop},
                                {anchorX, lpBlockBot}
                            );
                            break;
                        case TrackRowKind::Weather:
                            mWeatherLaneMenuTick = tick;
                            ctx.selection.selectWeatherTrack();
                            ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
                            widgets::openAnchoredPopup(
                                "##weather-lane-menu",
                                {anchorX, lpBlockTop},
                                {anchorX, lpBlockBot}
                            );
                            break;
                        case TrackRowKind::Audio:
                            mAudioTrackMenuId  = row.id;
                            mAudioLaneMenuTick = tick;
                            ctx.selection.selectAudioTrack(row.id);
                            ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
                            widgets::openAnchoredPopup(
                                "##timeline-audio-menu",
                                {anchorX, lpBlockTop},
                                {anchorX, lpBlockBot}
                            );
                            break;
                        }
                        handled = true;
                        break;
                    }
                    rowY = rowBottom;
                }
                if (!handled) {
                    mRulerMenuTick           = std::clamp(scale.tickAt(lpPos.x), 0, state.totalTicks);
                    float const rulerAnchorX = scale.xAt(static_cast<float>(mRulerMenuTick));
                    widgets::openAnchoredPopup(
                        "##timeline-ruler-menu",
                        {rulerAnchorX, lpPos.y},
                        {rulerAnchorX, lpPos.y}
                    );
                }
            }
        }
    }
}

void TimelinePanel::updateActiveDrags(DrawPass& pass) {
    auto const& ctx        = pass.ctx;
    auto const& state      = ctx.state;
    auto const& project    = state.project;
    auto const& layout     = pass.layout;
    auto const& scale      = pass.scale;
    auto* const drawList   = pass.drawList;
    bool const  allowInput = pass.allowInput;
    bool const  shiftSnap  = pass.shiftSnap;

    bool const touch = layout.compactSheetMode || ctx.uiMetrics.isTouch();
    // Effect rows request focus on press. Keep a closed drawer closed for adds and possible drags.
    if (allowInput && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && ctx.ui.inspectorDrawerOpen
        && ctx.layoutSolution.inspectorPresentation == core::ui::SurfacePresentation::Hidden) {
        bool const addingSpeed = mPendingSpeedKeyframeSelection
                              && !project->speedTrack.keysByTick.contains(*mPendingSpeedKeyframeSelection);
        bool const effectDrag = mDraggingSpeedKeyframeOriginTick >= 0 || mDraggingFreezeKeyframeOriginTick >= 0
                             || mDraggingTimelapseKeyframeOriginTick >= 0 || mDraggingTimeOfDayKeyframeOriginTick >= 0
                             || mDraggingWeatherKeyframeOriginTick >= 0;
        if (addingSpeed || (touch && effectDrag)) ctx.dispatch(state::editor::actions::SetInspectorDrawerOpen{false});
    }

    auto const& io             = ImGui::GetIO();
    float const touchThreshold = std::max(io.MouseDragThreshold, ctx.uiMetrics.touchExtraPaddingPx);
    auto const  keyframeMoved  = [&](float startX, float desktopThreshold) {
        float const dx = std::abs(pass.mouse.x - startX);
        return dx > 0.0f && dx >= (touch ? touchThreshold : desktopThreshold);
    };
    auto const clickKeyframe = [&](int tick, bool group = false) {
        if (touch) {
            if (!ImGui::IsMouseReleased(ImGuiMouseButton_Left) || ctx.gesture.suppressSinglePointer) return;
            if (io.MouseDragMaxDistanceSqr[ImGuiMouseButton_Left] >= touchThreshold * touchThreshold) return;
        }
        submitSeek(ctx, tick);
        if (touch || group) ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
    };

    auto boundedKeyframeTick = [&](int tick) {
        auto const camera =
            std::ranges::find(project->cameras, mDraggingKeyframeCameraId, &state::editing::model::CameraEntity::id);
        if (camera == project->cameras.end()) return tick;
        auto const key = camera->keysByTick.find(mDraggingKeyframeStartTick);
        if (key == camera->keysByTick.end()) return tick;

        int minimum = 0;
        int maximum = state.totalTicks;
        if (key != camera->keysByTick.begin()) minimum = std::min(state.totalTicks, std::prev(key)->first + 1);
        auto const next = std::next(key);
        if (next != camera->keysByTick.end()) maximum = std::max(0, next->first - 1);
        if (minimum > maximum) return mDraggingKeyframeStartTick;
        return std::clamp(tick, minimum, maximum);
    };

    // Shift snaps a drag onto nearby edit points; otherwise the whole-second grid applies when enabled.
    auto const dragTarget = [&](std::function<bool(std::string const&, int)> const& skipKey) {
        int const raw = pass.tickFromMouse();
        return shiftSnap ? snapToEditPoints(ctx, raw, scale.pixelsPerTick, true, true, skipKey, {})
                         : snapTick(raw, state.totalTicks);
    };

    if (allowInput && mGroupDrag) {
        if (keyframeMoved(mDraggingKeyframeStartMouseX, 0.0f)) mDraggingKeyframeMoved = true;
        auto const& keys  = ctx.selection.keyframes();
        int         delta = 0;
        if (mDraggingKeyframeMoved && !keys.empty()) {
            int const target =
                dragTarget([&](std::string const& id, int tick) { return ctx.selection.isKeyframeSelected(id, tick); });
            delta = target - mDraggingKeyframeStartTick;
            // Clamp the whole set into the replay, then refuse deltas that would land on a key outside the set.
            int minTick = std::numeric_limits<int>::max();
            int maxTick = std::numeric_limits<int>::min();
            for (auto const& key : keys) {
                minTick = std::min(minTick, key.tick);
                maxTick = std::max(maxTick, key.tick);
            }
            delta               = std::clamp(delta, -minTick, state.totalTicks - maxTick);
            bool const collides = std::ranges::any_of(keys, [&](auto const& key) {
                auto const camera =
                    std::ranges::find(project->cameras, key.trackId, &state::editing::model::CameraEntity::id);
                if (camera == project->cameras.end()) return false;
                int const moved = key.tick + delta;
                return camera->keysByTick.contains(moved) && !ctx.selection.isKeyframeSelected(key.trackId, moved);
            });
            if (collides) delta = mGroupDragDelta;
        }
        mGroupDragDelta     = delta;
        float const markerX = scale.xAt(static_cast<float>(mDraggingKeyframeStartTick + delta));
        drawList->AddLine(
            {markerX, layout.bodyTop},
            {markerX, layout.bodyBottom},
            theme::withAlpha(theme::kKeyframeSelected, 180),
            1.0f
        );
        if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            if (mDraggingKeyframeMoved && delta != 0) {
                EditorAction action{EditorActionType::MoveCameraKeyframes};
                action.keyframeRefs = selectedKeyframeRefs(ctx);
                action.tick         = delta;
                ctx.submitAction(std::move(action));
                std::vector<state::editing::model::SelectedKeyframe> moved;
                for (auto const& key : keys) moved.push_back({key.trackId, key.tick + delta});
                queueKeyframeSelection(std::move(moved));
            } else if (!mDraggingKeyframeMoved) {
                ctx.selection.select(
                    state::editing::model::SelectedKeyframe{mDraggingKeyframeCameraId, mDraggingKeyframeStartTick}
                );
                clickKeyframe(mDraggingKeyframeStartTick, true);
            }
            mGroupDrag      = false;
            mGroupDragDelta = 0;
            mDraggingKeyframeCameraId.clear();
            mDraggingKeyframeStartTick = -1;
            mDraggingKeyframeMoved     = false;
        }
    } else if (allowInput && !mDraggingKeyframeCameraId.empty()) {
        if (keyframeMoved(mDraggingKeyframeStartMouseX, 0.0f)) mDraggingKeyframeMoved = true;
        int const candidateTick = mDraggingKeyframeMoved
                                    ? boundedKeyframeTick(dragTarget([&](std::string const& id, int tick) {
                                          return id == mDraggingKeyframeCameraId && tick == mDraggingKeyframeStartTick;
                                      }))
                                    : mDraggingKeyframeStartTick;
        mDraggingKeyframeTick   = candidateTick;
        float const markerX     = scale.xAt(static_cast<float>(candidateTick));
        drawList->AddLine(
            {markerX, layout.bodyTop},
            {markerX, layout.bodyBottom},
            theme::withAlpha(theme::kKeyframeSelected, 180),
            1.0f
        );
        if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            if (mDraggingKeyframeMoved) {
                if (candidateTick != mDraggingKeyframeStartTick) {
                    EditorAction action{EditorActionType::MoveCameraKeyframe};
                    action.id            = mDraggingKeyframeCameraId;
                    action.tick          = mDraggingKeyframeStartTick;
                    action.secondaryTick = candidateTick;
                    ctx.submitAction(std::move(action));
                    queueKeyframeSelection({
                        {mDraggingKeyframeCameraId, candidateTick}
                    });
                }
            } else {
                clickKeyframe(mDraggingKeyframeStartTick);
            }
            mDraggingKeyframeCameraId.clear();
            mDraggingKeyframeStartTick = -1;
            mDraggingKeyframeMoved     = false;
        }
    } else if (allowInput && mDraggingSpeedKeyframeOriginTick >= 0) {
        auto const& keys  = project->speedTrack.keysByTick;
        auto const  keyIt = keys.find(mDraggingSpeedKeyframeOriginTick);
        if (keyIt == keys.end() || project->speedTrack.locked || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            mDraggingSpeedKeyframeOriginTick = -1;
            mDraggingSpeedKeyframeTick       = -1;
            mDraggingSpeedKeyframeMoved      = false;
        } else {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (keyframeMoved(mDraggingSpeedKeyframeStartMouseX, 2.0f * metrics::scale())) {
                mDraggingSpeedKeyframeMoved = true;
            }
            int minimum = 0;
            int maximum = state.totalTicks;
            if (keyIt != keys.begin()) minimum = std::min(state.totalTicks, std::prev(keyIt)->first + 1);
            auto const next = std::next(keyIt);
            if (next != keys.end()) maximum = std::max(0, next->first - 1);

            int candidateTick = mDraggingSpeedKeyframeOriginTick;
            if (mDraggingSpeedKeyframeMoved) {
                int const raw    = pass.tickFromMouse();
                int const target = shiftSnap ? snapToEditPoints(
                                                   ctx,
                                                   raw,
                                                   scale.pixelsPerTick,
                                                   true,
                                                   true,
                                                   {},
                                                   {},
                                                   {},
                                                   mDraggingSpeedKeyframeOriginTick
                                               )
                                             : snapTick(raw, state.totalTicks);
                if (minimum <= maximum) {
                    candidateTick = std::clamp(target, minimum, maximum);
                }
            }
            mDraggingSpeedKeyframeTick = candidateTick;
            float const markerX        = scale.xAt(static_cast<float>(candidateTick));
            drawList->AddLine(
                {markerX, layout.bodyTop},
                {markerX, layout.bodyBottom},
                theme::withAlpha(theme::kKeyframeSelected, 180),
                1.0f
            );
            if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                if (mDraggingSpeedKeyframeMoved) {
                    if (candidateTick != mDraggingSpeedKeyframeOriginTick) {
                        EditorAction action{EditorActionType::MoveSpeedKeyframe};
                        action.tick          = mDraggingSpeedKeyframeOriginTick;
                        action.secondaryTick = candidateTick;
                        ctx.submitAction(std::move(action));
                        queueSpeedKeyframeSelection(candidateTick);
                    }
                } else {
                    clickKeyframe(mDraggingSpeedKeyframeOriginTick);
                }
                mDraggingSpeedKeyframeOriginTick = -1;
                mDraggingSpeedKeyframeTick       = -1;
                mDraggingSpeedKeyframeMoved      = false;
            }
        }
    } else if (allowInput && mDraggingFreezeKeyframeOriginTick >= 0) {
        auto const& keys  = project->freezeTrack.keysByTick;
        auto const  keyIt = keys.find(mDraggingFreezeKeyframeOriginTick);
        if (keyIt == keys.end() || project->freezeTrack.locked || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            mDraggingFreezeKeyframeOriginTick = -1;
            mDraggingFreezeKeyframeTick       = -1;
            mDraggingFreezeKeyframeMoved      = false;
        } else {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (keyframeMoved(mDraggingFreezeKeyframeStartMouseX, 2.0f * metrics::scale())) {
                mDraggingFreezeKeyframeMoved = true;
            }
            int minimum = 0;
            int maximum = state.totalTicks;
            if (keyIt != keys.begin()) minimum = std::min(state.totalTicks, std::prev(keyIt)->first + 1);
            auto const next = std::next(keyIt);
            if (next != keys.end()) maximum = std::max(0, next->first - 1);

            int candidateTick = mDraggingFreezeKeyframeOriginTick;
            if (mDraggingFreezeKeyframeMoved) {
                int const raw    = pass.tickFromMouse();
                int const target = shiftSnap ? snapToEditPoints(
                                                   ctx,
                                                   raw,
                                                   scale.pixelsPerTick,
                                                   true,
                                                   true,
                                                   {},
                                                   {},
                                                   {},
                                                   std::nullopt,
                                                   mDraggingFreezeKeyframeOriginTick
                                               )
                                             : snapTick(raw, state.totalTicks);
                if (minimum <= maximum) {
                    candidateTick = std::clamp(target, minimum, maximum);
                }
            }
            mDraggingFreezeKeyframeTick = candidateTick;
            float const markerX         = scale.xAt(static_cast<float>(candidateTick));
            drawList->AddLine(
                {markerX, layout.bodyTop},
                {markerX, layout.bodyBottom},
                theme::withAlpha(theme::kKeyframeSelected, 180),
                1.0f
            );
            if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                if (mDraggingFreezeKeyframeMoved) {
                    if (candidateTick != mDraggingFreezeKeyframeOriginTick) {
                        EditorAction action{EditorActionType::MoveFreezeKeyframe};
                        action.tick          = mDraggingFreezeKeyframeOriginTick;
                        action.secondaryTick = candidateTick;
                        ctx.submitAction(std::move(action));
                        queueFreezeKeyframeSelection(candidateTick);
                    }
                } else {
                    clickKeyframe(mDraggingFreezeKeyframeOriginTick);
                }
                mDraggingFreezeKeyframeOriginTick = -1;
                mDraggingFreezeKeyframeTick       = -1;
                mDraggingFreezeKeyframeMoved      = false;
            }
        }
    } else if (allowInput && mDraggingTimelapseKeyframeOriginTick >= 0) {
        auto const& keys  = project->timelapseTrack.keysByTick;
        auto const  keyIt = keys.find(mDraggingTimelapseKeyframeOriginTick);
        if (keyIt == keys.end() || project->timelapseTrack.locked || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            mDraggingTimelapseKeyframeOriginTick = -1;
            mDraggingTimelapseKeyframeTick       = -1;
            mDraggingTimelapseKeyframeMoved      = false;
        } else {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (keyframeMoved(mDraggingTimelapseKeyframeStartMouseX, 2.0f * metrics::scale())) {
                mDraggingTimelapseKeyframeMoved = true;
            }
            int minimum = 0;
            int maximum = state.totalTicks;
            if (keyIt != keys.begin()) minimum = std::min(state.totalTicks, std::prev(keyIt)->first + 1);
            auto const next = std::next(keyIt);
            if (next != keys.end()) maximum = std::max(0, next->first - 1);

            int candidateTick = mDraggingTimelapseKeyframeOriginTick;
            if (mDraggingTimelapseKeyframeMoved) {
                int const raw    = pass.tickFromMouse();
                int const target = shiftSnap ? snapToEditPoints(
                                                   ctx,
                                                   raw,
                                                   scale.pixelsPerTick,
                                                   true,
                                                   true,
                                                   {},
                                                   {},
                                                   {},
                                                   std::nullopt,
                                                   std::nullopt,
                                                   mDraggingTimelapseKeyframeOriginTick
                                               )
                                             : snapTick(raw, state.totalTicks);
                if (minimum <= maximum) {
                    candidateTick = std::clamp(target, minimum, maximum);
                }
            }
            mDraggingTimelapseKeyframeTick = candidateTick;
            float const markerX            = scale.xAt(static_cast<float>(candidateTick));
            drawList->AddLine(
                {markerX, layout.bodyTop},
                {markerX, layout.bodyBottom},
                theme::withAlpha(theme::kKeyframeSelected, 180),
                1.0f
            );
            if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                if (mDraggingTimelapseKeyframeMoved) {
                    if (candidateTick != mDraggingTimelapseKeyframeOriginTick) {
                        EditorAction action{EditorActionType::MoveTimelapseKeyframe};
                        action.tick          = mDraggingTimelapseKeyframeOriginTick;
                        action.secondaryTick = candidateTick;
                        ctx.submitAction(std::move(action));
                        queueTimelapseKeyframeSelection(candidateTick);
                    }
                } else {
                    clickKeyframe(mDraggingTimelapseKeyframeOriginTick);
                }
                mDraggingTimelapseKeyframeOriginTick = -1;
                mDraggingTimelapseKeyframeTick       = -1;
                mDraggingTimelapseKeyframeMoved      = false;
            }
        }
    } else if (allowInput && mTimeOfDayGroupDrag) {
        auto const& keys  = project->timeOfDayTrack.keysByTick;
        auto const  ticks = ctx.selection.selectedTimeOfDayKeyframes();
        if (project->timeOfDayTrack.locked || ticks.empty() || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            mTimeOfDayGroupDrag                  = false;
            mTimeOfDayGroupDragDelta             = 0;
            mDraggingTimeOfDayKeyframeOriginTick = -1;
            mDraggingTimeOfDayKeyframeTick       = -1;
            mDraggingTimeOfDayKeyframeMoved      = false;
        } else {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (keyframeMoved(mDraggingTimeOfDayKeyframeStartMouseX, 2.0f * metrics::scale())) {
                mDraggingTimeOfDayKeyframeMoved = true;
            }
            int delta = 0;
            if (mDraggingTimeOfDayKeyframeMoved) {
                int const raw    = pass.tickFromMouse();
                int const target = shiftSnap
                                     ? snapToEditPoints(
                                           ctx,
                                           raw,
                                           scale.pixelsPerTick,
                                           true,
                                           true,
                                           {},
                                           {},
                                           {},
                                           std::nullopt,
                                           std::nullopt,
                                           std::nullopt,
                                           {},
                                           [&](int tick) { return ctx.selection.isTimeOfDayKeyframeSelected(tick); }
                                       )
                                     : snapTick(raw, state.totalTicks);
                delta            = target - mDraggingTimeOfDayKeyframeOriginTick;
                int minTick      = std::numeric_limits<int>::max();
                int maxTick      = std::numeric_limits<int>::min();
                for (int const tick : ticks) {
                    minTick = std::min(minTick, tick);
                    maxTick = std::max(maxTick, tick);
                }
                delta               = std::clamp(delta, -minTick, state.totalTicks - maxTick);
                bool const collides = std::ranges::any_of(ticks, [&](int tick) {
                    int const moved = tick + delta;
                    return keys.contains(moved) && !ctx.selection.isTimeOfDayKeyframeSelected(moved);
                });
                if (collides) delta = mTimeOfDayGroupDragDelta;
            }
            mTimeOfDayGroupDragDelta = delta;
            float const markerX      = scale.xAt(static_cast<float>(mDraggingTimeOfDayKeyframeOriginTick + delta));
            drawList->AddLine(
                {markerX, layout.bodyTop},
                {markerX, layout.bodyBottom},
                theme::withAlpha(theme::kKeyframeSelected, 180),
                1.0f
            );
            if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                if (mDraggingTimeOfDayKeyframeMoved && delta != 0) {
                    EditorAction action{EditorActionType::MoveTimeOfDayKeyframes};
                    action.ticks         = ticks;
                    action.secondaryTick = delta;
                    ctx.submitAction(std::move(action));
                    std::vector<int> moved;
                    moved.reserve(ticks.size());
                    for (int const tick : ticks) moved.push_back(tick + delta);
                    queueTimeOfDayKeyframesSelection(std::move(moved));
                } else if (!mDraggingTimeOfDayKeyframeMoved) {
                    ctx.selection.selectTimeOfDayKeyframe(mDraggingTimeOfDayKeyframeOriginTick);
                    clickKeyframe(mDraggingTimeOfDayKeyframeOriginTick, true);
                }
                mTimeOfDayGroupDrag                  = false;
                mTimeOfDayGroupDragDelta             = 0;
                mDraggingTimeOfDayKeyframeOriginTick = -1;
                mDraggingTimeOfDayKeyframeTick       = -1;
                mDraggingTimeOfDayKeyframeMoved      = false;
            }
        }
    } else if (allowInput && mDraggingTimeOfDayKeyframeOriginTick >= 0) {
        auto const& keys  = project->timeOfDayTrack.keysByTick;
        auto const  keyIt = keys.find(mDraggingTimeOfDayKeyframeOriginTick);
        if (keyIt == keys.end() || project->timeOfDayTrack.locked || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            mDraggingTimeOfDayKeyframeOriginTick = -1;
            mDraggingTimeOfDayKeyframeTick       = -1;
            mDraggingTimeOfDayKeyframeMoved      = false;
        } else {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (keyframeMoved(mDraggingTimeOfDayKeyframeStartMouseX, 2.0f * metrics::scale())) {
                mDraggingTimeOfDayKeyframeMoved = true;
            }
            int minimum = 0;
            int maximum = state.totalTicks;
            if (keyIt != keys.begin()) minimum = std::min(state.totalTicks, std::prev(keyIt)->first + 1);
            auto const next = std::next(keyIt);
            if (next != keys.end()) maximum = std::max(0, next->first - 1);

            int candidateTick = mDraggingTimeOfDayKeyframeOriginTick;
            if (mDraggingTimeOfDayKeyframeMoved) {
                int const raw    = pass.tickFromMouse();
                int const target = shiftSnap
                                     ? snapToEditPoints(
                                           ctx,
                                           raw,
                                           scale.pixelsPerTick,
                                           true,
                                           true,
                                           {},
                                           {},
                                           {},
                                           std::nullopt,
                                           std::nullopt,
                                           std::nullopt,
                                           {},
                                           [&](int tick) { return tick == mDraggingTimeOfDayKeyframeOriginTick; }
                                       )
                                     : snapTick(raw, state.totalTicks);
                if (minimum <= maximum) {
                    candidateTick = std::clamp(target, minimum, maximum);
                }
            }
            mDraggingTimeOfDayKeyframeTick = candidateTick;
            float const markerX            = scale.xAt(static_cast<float>(candidateTick));
            drawList->AddLine(
                {markerX, layout.bodyTop},
                {markerX, layout.bodyBottom},
                theme::withAlpha(theme::kKeyframeSelected, 180),
                1.0f
            );
            if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                if (mDraggingTimeOfDayKeyframeMoved) {
                    if (candidateTick != mDraggingTimeOfDayKeyframeOriginTick) {
                        EditorAction action{EditorActionType::MoveTimeOfDayKeyframe};
                        action.tick          = mDraggingTimeOfDayKeyframeOriginTick;
                        action.secondaryTick = candidateTick;
                        ctx.submitAction(std::move(action));
                        queueTimeOfDayKeyframeSelection(candidateTick);
                    }
                } else {
                    clickKeyframe(mDraggingTimeOfDayKeyframeOriginTick);
                }
                mDraggingTimeOfDayKeyframeOriginTick = -1;
                mDraggingTimeOfDayKeyframeTick       = -1;
                mDraggingTimeOfDayKeyframeMoved      = false;
            }
        }
    } else if (allowInput && mWeatherGroupDrag) {
        auto const& keys  = project->weatherTrack.keysByTick;
        auto const  ticks = ctx.selection.selectedWeatherKeyframes();
        if (project->weatherTrack.locked || ticks.empty() || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            mWeatherGroupDrag                  = false;
            mWeatherGroupDragDelta             = 0;
            mDraggingWeatherKeyframeOriginTick = -1;
            mDraggingWeatherKeyframeTick       = -1;
            mDraggingWeatherKeyframeMoved      = false;
        } else {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (keyframeMoved(mDraggingWeatherKeyframeStartMouseX, 2.0f * metrics::scale())) {
                mDraggingWeatherKeyframeMoved = true;
            }
            int delta = 0;
            if (mDraggingWeatherKeyframeMoved) {
                int const raw    = pass.tickFromMouse();
                int const target = shiftSnap
                                     ? snapToEditPoints(
                                           ctx,
                                           raw,
                                           scale.pixelsPerTick,
                                           true,
                                           true,
                                           {},
                                           {},
                                           {},
                                           std::nullopt,
                                           std::nullopt,
                                           std::nullopt,
                                           {},
                                           {},
                                           [&](int tick) { return ctx.selection.isWeatherKeyframeSelected(tick); }
                                       )
                                     : snapTick(raw, state.totalTicks);
                delta            = target - mDraggingWeatherKeyframeOriginTick;
                int minTick      = std::numeric_limits<int>::max();
                int maxTick      = std::numeric_limits<int>::min();
                for (int const tick : ticks) {
                    minTick = std::min(minTick, tick);
                    maxTick = std::max(maxTick, tick);
                }
                delta               = std::clamp(delta, -minTick, state.totalTicks - maxTick);
                bool const collides = std::ranges::any_of(ticks, [&](int tick) {
                    int const moved = tick + delta;
                    return keys.contains(moved) && !ctx.selection.isWeatherKeyframeSelected(moved);
                });
                if (collides) delta = mWeatherGroupDragDelta;
            }
            mWeatherGroupDragDelta = delta;
            float const markerX    = scale.xAt(static_cast<float>(mDraggingWeatherKeyframeOriginTick + delta));
            drawList->AddLine(
                {markerX, layout.bodyTop},
                {markerX, layout.bodyBottom},
                theme::withAlpha(theme::kKeyframeSelected, 180),
                1.0f
            );
            if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                if (mDraggingWeatherKeyframeMoved && delta != 0) {
                    EditorAction action{EditorActionType::MoveWeatherKeyframes};
                    action.ticks         = ticks;
                    action.secondaryTick = delta;
                    ctx.submitAction(std::move(action));
                    std::vector<int> moved;
                    moved.reserve(ticks.size());
                    for (int const tick : ticks) moved.push_back(tick + delta);
                    queueWeatherKeyframesSelection(std::move(moved));
                } else if (!mDraggingWeatherKeyframeMoved) {
                    ctx.selection.selectWeatherKeyframe(mDraggingWeatherKeyframeOriginTick);
                    clickKeyframe(mDraggingWeatherKeyframeOriginTick, true);
                }
                mWeatherGroupDrag                  = false;
                mWeatherGroupDragDelta             = 0;
                mDraggingWeatherKeyframeOriginTick = -1;
                mDraggingWeatherKeyframeTick       = -1;
                mDraggingWeatherKeyframeMoved      = false;
            }
        }
    } else if (allowInput && mDraggingWeatherKeyframeOriginTick >= 0) {
        auto const& keys  = project->weatherTrack.keysByTick;
        auto const  keyIt = keys.find(mDraggingWeatherKeyframeOriginTick);
        if (keyIt == keys.end() || project->weatherTrack.locked || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            mDraggingWeatherKeyframeOriginTick = -1;
            mDraggingWeatherKeyframeTick       = -1;
            mDraggingWeatherKeyframeMoved      = false;
        } else {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (keyframeMoved(mDraggingWeatherKeyframeStartMouseX, 2.0f * metrics::scale())) {
                mDraggingWeatherKeyframeMoved = true;
            }
            int minimum = 0;
            int maximum = state.totalTicks;
            if (keyIt != keys.begin()) minimum = std::min(state.totalTicks, std::prev(keyIt)->first + 1);
            auto const next = std::next(keyIt);
            if (next != keys.end()) maximum = std::max(0, next->first - 1);

            int candidateTick = mDraggingWeatherKeyframeOriginTick;
            if (mDraggingWeatherKeyframeMoved) {
                int const raw    = pass.tickFromMouse();
                int const target = shiftSnap ? snapToEditPoints(
                                                   ctx,
                                                   raw,
                                                   scale.pixelsPerTick,
                                                   true,
                                                   true,
                                                   {},
                                                   {},
                                                   {},
                                                   std::nullopt,
                                                   std::nullopt,
                                                   std::nullopt,
                                                   {},
                                                   {},
                                                   [&](int tick) { return tick == mDraggingWeatherKeyframeOriginTick; }
                                               )
                                             : snapTick(raw, state.totalTicks);
                if (minimum <= maximum) {
                    candidateTick = std::clamp(target, minimum, maximum);
                }
            }
            mDraggingWeatherKeyframeTick = candidateTick;
            float const markerX          = scale.xAt(static_cast<float>(candidateTick));
            drawList->AddLine(
                {markerX, layout.bodyTop},
                {markerX, layout.bodyBottom},
                theme::withAlpha(theme::kKeyframeSelected, 180),
                1.0f
            );
            if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                if (mDraggingWeatherKeyframeMoved) {
                    if (candidateTick != mDraggingWeatherKeyframeOriginTick) {
                        EditorAction action{EditorActionType::MoveWeatherKeyframe};
                        action.tick          = mDraggingWeatherKeyframeOriginTick;
                        action.secondaryTick = candidateTick;
                        ctx.submitAction(std::move(action));
                        queueWeatherKeyframeSelection(candidateTick);
                    }
                } else {
                    clickKeyframe(mDraggingWeatherKeyframeOriginTick);
                }
                mDraggingWeatherKeyframeOriginTick = -1;
                mDraggingWeatherKeyframeTick       = -1;
                mDraggingWeatherKeyframeMoved      = false;
            }
        }
    } else if (allowInput && mClipDragMode != 0) {
        auto const hit = state::editing::ClipOps::findClipWithCamera(*project, mClipDragId);
        if (!hit || hit.camera->locked || hit.clip->locked || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            mClipDragMode = 0;
            mClipDragCameraId.clear();
            mClipDragId.clear();
            mClipDragMoved = false;
        } else {
            auto const* clip = hit.clip;
            if (std::abs(ImGui::GetMousePos().x - mClipDragStartMouseX) >= 2.0f * metrics::scale()) {
                mClipDragMoved = true;
            }
            ImGui::SetMouseCursor(
                (mClipDragMode == 1 || mClipDragMode == 2) ? ImGuiMouseCursor_ResizeEW : theme::kCursorGrabbing
            );
            auto const [minIn, maxOut] = clipBoundsOnCamera(*hit.camera, *clip, state.totalTicks);

            if (mClipDragMoved) {
                int const rawDelta = static_cast<int>(
                    std::round((ImGui::GetMousePos().x - mClipDragStartMouseX) / std::max(0.0001f, scale.pixelsPerTick))
                );
                if (mClipDragMode == 1) {
                    int targetIn = mClipDragOrigInTick + rawDelta;
                    if (shiftSnap) {
                        targetIn = snapToEditPoints(ctx, targetIn, scale.pixelsPerTick, true, true, {}, {}, clip->id);
                    } else if (mSnapEnabled) {
                        targetIn = snapTick(targetIn, state.totalTicks);
                    }
                    mClipDragInTick  = std::clamp(targetIn, minIn, mClipDragOrigOutTick - 1);
                    mClipDragOutTick = mClipDragOrigOutTick;
                } else if (mClipDragMode == 2) {
                    int targetOut = mClipDragOrigOutTick + rawDelta;
                    if (shiftSnap) {
                        targetOut = snapToEditPoints(ctx, targetOut, scale.pixelsPerTick, true, true, {}, {}, clip->id);
                    } else if (mSnapEnabled) {
                        targetOut = snapTick(targetOut, state.totalTicks);
                    }
                    mClipDragInTick  = mClipDragOrigInTick;
                    mClipDragOutTick = std::clamp(targetOut, mClipDragOrigInTick + 1, maxOut);
                } else {
                    int const len      = std::max(1, mClipDragOrigOutTick - mClipDragOrigInTick);
                    int       targetIn = mClipDragOrigInTick + rawDelta;
                    if (shiftSnap) {
                        int const snappedIn =
                            snapToEditPoints(ctx, targetIn, scale.pixelsPerTick, true, true, {}, {}, clip->id);
                        int const guideAfterIn = mSnapGuideTick;
                        mSnapGuideTick         = -1;
                        int const snappedOutTick =
                            snapToEditPoints(ctx, targetIn + len, scale.pixelsPerTick, true, true, {}, {}, clip->id);
                        int const  guideAfterOut = mSnapGuideTick;
                        int const  snappedOut    = snappedOutTick - len;
                        bool const hasIn         = snappedIn != targetIn;
                        bool const hasOut        = snappedOut != targetIn;
                        if (hasIn && (!hasOut || std::abs(snappedIn - targetIn) <= std::abs(snappedOut - targetIn))) {
                            targetIn       = snappedIn;
                            mSnapGuideTick = guideAfterIn;
                        } else if (hasOut) {
                            targetIn       = snappedOut;
                            mSnapGuideTick = guideAfterOut;
                        } else {
                            mSnapGuideTick = -1;
                        }
                    } else if (mSnapEnabled) {
                        targetIn = snapTick(targetIn, state.totalTicks);
                    }
                    targetIn         = std::clamp(targetIn, minIn, std::max(minIn, maxOut - len));
                    mClipDragInTick  = targetIn;
                    mClipDragOutTick = targetIn + len;
                }
            }
            if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                if (mClipDragMoved
                    && (mClipDragInTick != mClipDragOrigInTick || mClipDragOutTick != mClipDragOrigOutTick)) {
                    EditorAction action{EditorActionType::MoveAndTrimClip};
                    action.id            = clip->id;
                    action.tick          = mClipDragInTick;
                    action.secondaryTick = mClipDragOutTick;
                    ctx.submitAction(std::move(action));
                } else if (!mClipDragMoved && mClipDragMode == 3) {
                    submitSeek(ctx, std::clamp(scale.tickAt(mClipDragStartMouseX), clip->inTick, clip->outTick));
                }
                mClipDragMode = 0;
                mClipDragCameraId.clear();
                mClipDragId.clear();
                mClipDragMoved = false;
            }
        }
    } else if (allowInput && !mDraggingAudioTrackId.empty() && !mDraggingAudioClipId.empty()) {
        auto const* track = state::editing::ClipOps::findAudioTrack(*project, mDraggingAudioTrackId);
        auto const* clip  = track ? state::editing::ClipOps::findAudioClip(*track, mDraggingAudioClipId) : nullptr;
        if (!track || !clip || track->locked || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            mDraggingAudioTrackId.clear();
            mDraggingAudioClipId.clear();
            mDraggingAudioOriginTick = -1;
            mDraggingAudioDraftTick  = -1;
            mDraggingAudioMoved      = false;
        } else {
            ImGui::SetMouseCursor(theme::kCursorGrabbing);
            if (std::abs(ImGui::GetMousePos().x - mDraggingAudioStartMouseX) >= 2.0f * metrics::scale()) {
                mDraggingAudioMoved = true;
            }
            int candidateTick = mDraggingAudioOriginTick;
            if (mDraggingAudioMoved) {
                int const rawDelta = static_cast<int>(std::round(
                    (ImGui::GetMousePos().x - mDraggingAudioStartMouseX) / std::max(0.0001f, scale.pixelsPerTick)
                ));
                int       target   = mDraggingAudioOriginTick + rawDelta;
                if (shiftSnap) {
                    target = snapToEditPoints(
                        ctx,
                        target,
                        scale.pixelsPerTick,
                        true,
                        true,
                        {},
                        {},
                        {},
                        std::nullopt,
                        std::nullopt,
                        std::nullopt,
                        mDraggingAudioClipId
                    );
                } else if (mSnapEnabled) {
                    target = snapTick(target, state.totalTicks);
                }
                candidateTick = state.totalTicks > 0 ? std::clamp(target, 0, state.totalTicks) : std::max(0, target);
            }
            mDraggingAudioDraftTick = candidateTick;
            float const markerX     = scale.xAt(static_cast<float>(candidateTick));
            drawList->AddLine(
                {markerX, layout.bodyTop},
                {markerX, layout.bodyBottom},
                theme::withAlpha(theme::kKeyframeSelected, 180),
                1.0f
            );
            if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                if (mDraggingAudioMoved) {
                    if (candidateTick != mDraggingAudioOriginTick) {
                        EditorAction action{EditorActionType::MoveAudioClip};
                        action.id          = mDraggingAudioTrackId;
                        action.secondaryId = mDraggingAudioClipId;
                        action.tick        = candidateTick;
                        ctx.submitAction(std::move(action));
                    }
                } else {
                    submitSeek(ctx, std::clamp(scale.tickAt(mDraggingAudioStartMouseX), 0, state.totalTicks));
                }
                mDraggingAudioTrackId.clear();
                mDraggingAudioClipId.clear();
                mDraggingAudioOriginTick = -1;
                mDraggingAudioDraftTick  = -1;
                mDraggingAudioMoved      = false;
            }
        }
    }
}

void TimelinePanel::updatePlayheadAndBoxSelect(DrawPass& pass) {
    auto const&  ctx              = pass.ctx;
    auto const&  state            = ctx.state;
    auto const&  project          = state.project;
    auto const&  layout           = pass.layout;
    auto const&  scale            = pass.scale;
    auto* const  drawList         = pass.drawList;
    bool const   allowInput       = pass.allowInput;
    float const  uiScale          = pass.uiScale;
    bool const   shiftSnap        = pass.shiftSnap;
    ImVec2 const boxMin           = pass.boxMin;
    ImVec2 const boxMax           = pass.boxMax;
    int&         displayTick      = pass.displayTick;
    bool&        clickConsumed    = pass.clickConsumed;
    auto&        boxHits          = pass.boxHits;
    auto&        cutBoxHits       = pass.cutBoxHits;
    auto&        timeOfDayBoxHits = pass.timeOfDayBoxHits;
    auto&        weatherBoxHits   = pass.weatherBoxHits;

    float const playheadX = std::clamp(scale.xAt(static_cast<float>(displayTick)), layout.canvasLeft, layout.fullMax.x);
    if (allowInput && !clickConsumed && mMarkerDragId.empty() && ImGui::IsMouseClicked(ImGuiMouseButton_Left)
        && std::abs(ImGui::GetMousePos().x - playheadX) <= 6.0f && ImGui::GetMousePos().y >= layout.rulerTop
        && ImGui::GetMousePos().y < layout.bodyBottom) {
        mDraggingPlayhead = true;
        clickConsumed     = true;
    }
    if (allowInput && mDraggingPlayhead) {
        displayTick = pass.tickFromMouse();
        if (shiftSnap) displayTick = snapToEditPoints(ctx, displayTick, scale.pixelsPerTick, false, true, {}, {});
        if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            submitSeek(ctx, displayTick);
            mDraggingPlayhead = false;
        }
    }
    if (allowInput && !clickConsumed && ImGui::IsMouseClicked(ImGuiMouseButton_Left)
        && ImGui::GetMousePos().x >= layout.canvasLeft && ImGui::GetMousePos().x <= layout.fullMax.x
        && ImGui::GetMousePos().y >= layout.camerasTop && ImGui::GetMousePos().y < layout.bodyBottom) {
        if (mTool == state::editor::TimelineTool::Select || mTool == state::editor::TimelineTool::BoxSelect) {
            mBoxPending          = true;
            mBoxSelecting        = false;
            mBoxAdditive         = ImGui::GetIO().KeyCtrl;
            mBoxStart            = ImGui::GetMousePos();
            mBoxClickTimeOfDay   = false;
            mBoxClickWeather     = false;
            mPenPendingAdd       = false;
            mPenPendingTimeOfDay = false;
            mPenPendingWeather   = false;
            mPenPendingTick      = -1;
            mBoxClickCameraId.clear();
            mBoxClickClipId.clear();
            mBoxClickKeyTick = -1;
        } else {
            submitSeek(ctx, std::clamp(scale.tickAt(ImGui::GetMousePos().x), 0, state.totalTicks));
        }
    }
    if (allowInput && mBoxPending) {
        // A box started on a clip that can't move stays hidden until it has some height.
        if (mBoxSelecting && (mBoxClickClipId.empty() || std::abs(boxMax.y - boxMin.y) >= 4.0f * metrics::scale())) {
            drawList->AddRectFilled(boxMin, boxMax, theme::withAlpha(theme::kAccent, 0x30));
            drawList->AddRect(boxMin, boxMax, theme::withAlpha(theme::kAccent, 0xc0));
        }
        // Dragging a clip that already fills the room it can move in starts a box instead; say why it stays put.
        if (mBoxSelecting && !mBoxClickClipId.empty() && boxHits.empty() && cutBoxHits.empty()
            && timeOfDayBoxHits.empty() && weatherBoxHits.empty()) {
            ImGui::SetTooltip("%s", "playback.refactorEditor.timeline.whyClipCannotMove"_tr().c_str());
        }
        if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            if (mBoxSelecting) {
                auto const selectTimeOfDayHits = [&](std::vector<int> ticks) {
                    if (ticks.empty()) return;
                    if (ticks.size() == 1) ctx.selection.selectTimeOfDayKeyframe(ticks.front());
                    else ctx.selection.selectTimeOfDayKeyframes(std::move(ticks));
                    ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
                };
                auto const selectWeatherHits = [&](std::vector<int> ticks) {
                    if (ticks.empty()) return;
                    if (ticks.size() == 1) ctx.selection.selectWeatherKeyframe(ticks.front());
                    else ctx.selection.selectWeatherKeyframes(std::move(ticks));
                    ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
                };
                if (mBoxAdditive) {
                    if (!weatherBoxHits.empty()
                        && (mBoxClickWeather || (boxHits.empty() && cutBoxHits.empty() && timeOfDayBoxHits.empty()))) {
                        std::vector<int> merged = ctx.selection.selectedWeatherKeyframes();
                        for (int const hit : weatherBoxHits) {
                            if (!ctx.selection.isWeatherKeyframeSelected(hit)) merged.push_back(hit);
                        }
                        selectWeatherHits(std::move(merged));
                    } else if (!timeOfDayBoxHits.empty()
                               && (mBoxClickTimeOfDay || (boxHits.empty() && cutBoxHits.empty()))) {
                        std::vector<int> merged = ctx.selection.selectedTimeOfDayKeyframes();
                        for (int const hit : timeOfDayBoxHits) {
                            if (!ctx.selection.isTimeOfDayKeyframeSelected(hit)) merged.push_back(hit);
                        }
                        selectTimeOfDayHits(std::move(merged));
                    } else if (!boxHits.empty() || !cutBoxHits.empty() || !ctx.selection.keyframes().empty()
                               || !ctx.selection.clipCuts().empty()) {
                        std::vector<state::editing::model::SelectedKeyframe> mergedKeys = ctx.selection.keyframes();
                        for (auto const& hit : boxHits) {
                            if (!ctx.selection.isKeyframeSelected(hit.trackId, hit.tick)) mergedKeys.push_back(hit);
                        }
                        std::vector<state::editing::model::SelectedClipCut> mergedCuts = ctx.selection.clipCuts();
                        for (auto const& hit : cutBoxHits) {
                            if (!ctx.selection.isClipCutSelected(hit.cameraId, hit.startTick, hit.endTick)) {
                                mergedCuts.push_back(hit);
                            }
                        }
                        ctx.selection.setBoxSelection(std::move(mergedKeys), std::move(mergedCuts));
                        if (!boxHits.empty() || !cutBoxHits.empty()) {
                            ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
                        }
                    }
                } else if (mBoxClickWeather && !weatherBoxHits.empty()) {
                    selectWeatherHits(std::move(weatherBoxHits));
                } else if (mBoxClickTimeOfDay && !timeOfDayBoxHits.empty()) {
                    selectTimeOfDayHits(std::move(timeOfDayBoxHits));
                } else if (!boxHits.empty() || !cutBoxHits.empty()) {
                    ctx.selection.setBoxSelection(std::move(boxHits), std::move(cutBoxHits));
                    ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
                } else if (!timeOfDayBoxHits.empty()) {
                    selectTimeOfDayHits(std::move(timeOfDayBoxHits));
                } else if (!weatherBoxHits.empty()) {
                    selectWeatherHits(std::move(weatherBoxHits));
                } else if (mBoxClickClipId.empty()) {
                    // An empty box started on a clip keeps that clip selected.
                    ctx.selection.clear();
                }
            } else if (mPenPendingAdd && mPenPendingTimeOfDay && mPenPendingTick >= 0) {
                addTimeOfDayKeyframeAt(ctx, mPenPendingTick);
            } else if (mPenPendingAdd && mPenPendingWeather && mPenPendingTick >= 0) {
                addWeatherKeyframeAt(ctx, mPenPendingTick);
            } else if (mPenPendingAdd && !mBoxClickCameraId.empty() && mPenPendingTick >= 0) {
                EditorAction action{EditorActionType::AddCameraKeyframe};
                action.id   = mBoxClickCameraId;
                action.tick = mPenPendingTick;
                ctx.submitAction(std::move(action));
                queueCameraKeyframeSelection(mBoxClickCameraId, mPenPendingTick);
            } else if (!mBoxClickClipId.empty()) {
                submitSeek(ctx, std::clamp(scale.tickAt(mBoxStart.x), 0, state.totalTicks));
            } else if (mBoxAdditive) {
                // A Ctrl+click that never became a box leaves the selection alone.
            } else if (mBoxClickWeather) {
                ctx.selection.selectWeatherTrack();
                ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
                submitSeek(ctx, std::clamp(scale.tickAt(mBoxStart.x), 0, state.totalTicks));
            } else if (mBoxClickTimeOfDay) {
                ctx.selection.selectTimeOfDayTrack();
                ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
                submitSeek(ctx, std::clamp(scale.tickAt(mBoxStart.x), 0, state.totalTicks));
            } else if (mTool == state::editor::TimelineTool::BoxSelect && !mBoxClickCameraId.empty()) {
                bool handled = false;
                if (mBoxClickKeyTick >= 0) {
                    ctx.selection.select(state::editing::model::SelectedKeyframe{mBoxClickCameraId, mBoxClickKeyTick});
                    ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
                    handled = true;
                } else if (state.totalTicks > 0) {
                    auto const camIt = std::ranges::find(
                        project->cameras,
                        mBoxClickCameraId,
                        &state::editing::model::CameraEntity::id
                    );
                    if (camIt != project->cameras.end() && !camIt->locked) {
                        auto const  cuts = state::editing::ClipOps::collectCameraClipCuts(*camIt, state.totalTicks);
                        float const seamThreshold = 6.0f * uiScale;
                        float       bestSeamDist  = std::numeric_limits<float>::max();
                        std::optional<state::editing::model::SelectedClipCut> hitCut;
                        for (auto const& cut : cuts) {
                            if (cut.isSeam()) {
                                float const seamX = scale.xAt(static_cast<float>(cut.startTick));
                                float const dist  = std::abs(mBoxStart.x - seamX);
                                if (dist <= seamThreshold && dist < bestSeamDist) {
                                    bestSeamDist = dist;
                                    hitCut       = cut;
                                }
                            }
                        }
                        if (!hitCut) {
                            for (auto const& cut : cuts) {
                                if (cut.isGap()) {
                                    float const gx0 = scale.xAt(static_cast<float>(cut.startTick));
                                    float const gx1 = scale.xAt(static_cast<float>(cut.endTick));
                                    if (mBoxStart.x >= gx0 && mBoxStart.x <= gx1) {
                                        hitCut = cut;
                                        break;
                                    }
                                }
                            }
                        }
                        if (hitCut) {
                            ctx.selection.setClipCuts({*hitCut});
                            ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
                            handled = true;
                        }
                    }
                }
                if (!handled) {
                    submitSeek(ctx, std::clamp(scale.tickAt(mBoxStart.x), 0, state.totalTicks));
                }
            } else if (!mBoxClickCameraId.empty()) {
                ctx.selection.select(state::editing::model::SelectedCamera{mBoxClickCameraId});
                ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
                if (ctx.ui.autoPreviewEnabled) {
                    EditorAction action{EditorActionType::SetPreviewCamera};
                    action.id = mBoxClickCameraId;
                    ctx.submitAction(std::move(action));
                }
                submitSeek(ctx, std::clamp(scale.tickAt(mBoxStart.x), 0, state.totalTicks));
            } else {
                submitSeek(ctx, std::clamp(scale.tickAt(mBoxStart.x), 0, state.totalTicks));
            }
            mBoxPending          = false;
            mBoxSelecting        = false;
            mBoxClickTimeOfDay   = false;
            mBoxClickWeather     = false;
            mPenPendingAdd       = false;
            mPenPendingTimeOfDay = false;
            mPenPendingWeather   = false;
            mPenPendingTick      = -1;
            mBoxClickCameraId.clear();
            mBoxClickClipId.clear();
            mBoxClickKeyTick = -1;
        }
    }
}

} // namespace playback::editor::ui
