#include "TimelinePanel.h"
#include "TimelinePanelInternal.h"

#include "playback/editor/ui/EditorTheme.h"
#include "playback/keyframe/SpeedTimelineEvaluator.h"
#include "playback/keyframe/TimeOfDayTimelineEvaluator.h"
#include "playback/keyframe/TimelapseTimelineEvaluator.h"
#include "playback/keyframe/WeatherTimelineEvaluator.h"
#include "playback/state/editing/ClipOps.h"
#include "playback/state/editing/TimelineNavigation.h"
#include "playback/state/editing/commands/MarkerCommands.h"
#include "playback/utils/ShellUtils.h"

#include "playback/core/i18n/I18n.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <limits>
#include <ranges>

namespace playback::editor::ui {
using namespace playback::state;
using namespace playback::i18n::literals;
using namespace timeline_detail;

namespace {
// Shift-snap reach in screen pixels, so it feels the same at every zoom level.
constexpr float kSnapPixelRadius = 10.0f;
// Queued actions run on the controller's next tick; give up on a pending selection after this many frames.
constexpr int  kPendingSelectionFrames = 30;
constexpr auto kSeekDebounceWindow     = std::chrono::milliseconds(100);

std::optional<std::string> findSplittableClip(
    state::editing::model::EditorStateExt const& project,
    state::editing::model::SelectionModel const& selection,
    int                                          tick
) {
    auto const isSplittable = [&](state::editing::model::CameraEntity const& camera,
                                  state::editing::model::Clip const&         clip) {
        return !camera.locked && !clip.locked && clip.inTick < tick && tick < clip.outTick;
    };

    if (auto const* selectedClip = selection.getAs<state::editing::model::SelectedClip>()) {
        if (auto const hit = state::editing::ClipOps::findClipWithCamera(project, selectedClip->clipId);
            hit && isSplittable(*hit.camera, *hit.clip)) {
            return hit.clip->id;
        }
        return std::nullopt;
    }

    if (auto const* selectedCamera = state::editing::ClipOps::selectedCamera(project, selection)) {
        if (!selectedCamera->locked) {
            for (auto const& clip : selectedCamera->clips) {
                if (!clip.locked && clip.inTick < tick && tick < clip.outTick) {
                    return clip.id;
                }
            }
        }
        return std::nullopt;
    }

    for (auto const& camera : project.cameras) {
        if (!camera.enabled || camera.locked) continue;
        for (auto const& clip : camera.clips) {
            if (!clip.locked && clip.inTick < tick && tick < clip.outTick) {
                return clip.id;
            }
        }
    }
    return std::nullopt;
}

struct ClipTrimTarget {
    std::string clipId;
    int         newInTick{};
    int         newOutTick{};
};

std::optional<ClipTrimTarget> tryMakeTrimTarget(
    state::editing::model::CameraEntity const& camera,
    state::editing::model::Clip const&         clip,
    int                                        playhead,
    int                                        totalTicks,
    bool                                       trimIn
) {
    if (camera.locked || clip.locked) return std::nullopt;
    auto const [minIn, maxOut] = clipBoundsOnCamera(camera, clip, totalTicks);
    if (trimIn) {
        if (playhead >= minIn && playhead < clip.outTick && playhead != clip.inTick) {
            return ClipTrimTarget{clip.id, playhead, clip.outTick};
        }
    } else {
        if (playhead > clip.inTick && playhead <= maxOut && playhead != clip.outTick) {
            return ClipTrimTarget{clip.id, clip.inTick, playhead};
        }
    }
    return std::nullopt;
}

std::optional<ClipTrimTarget> findTrimmableClip(
    state::editing::model::EditorStateExt const& project,
    state::editing::model::SelectionModel const& selection,
    int                                          playhead,
    int                                          totalTicks,
    bool                                         trimIn
) {
    if (totalTicks <= 0 || playhead < 0 || playhead > totalTicks) return std::nullopt;

    if (auto const* selectedClip = selection.getAs<state::editing::model::SelectedClip>()) {
        auto const hit = state::editing::ClipOps::findClipWithCamera(project, selectedClip->clipId);
        if (!hit) return std::nullopt;
        return tryMakeTrimTarget(*hit.camera, *hit.clip, playhead, totalTicks, trimIn);
    }

    if (auto const* selectedCamera = state::editing::ClipOps::selectedCamera(project, selection)) {
        if (selectedCamera->locked) return std::nullopt;
        for (auto const& clip : selectedCamera->clips) {
            if (!clip.locked && clip.inTick < playhead && playhead < clip.outTick) {
                return tryMakeTrimTarget(*selectedCamera, clip, playhead, totalTicks, trimIn);
            }
        }
        // In a gap on the selected camera: trimIn extends the next clip left, trimOut extends the previous clip right.
        for (auto const& clip : selectedCamera->clips) {
            if (clip.locked) continue;
            auto const [minIn, maxOut] = clipBoundsOnCamera(*selectedCamera, clip, totalTicks);
            if (trimIn && minIn <= playhead && playhead < clip.inTick) {
                return ClipTrimTarget{clip.id, playhead, clip.outTick};
            }
            if (!trimIn && clip.outTick < playhead && playhead <= maxOut) {
                return ClipTrimTarget{clip.id, clip.inTick, playhead};
            }
        }
        return std::nullopt;
    }

    for (auto const& camera : project.cameras) {
        if (!camera.enabled || camera.locked) continue;
        for (auto const& clip : camera.clips) {
            if (!clip.locked && clip.inTick < playhead && playhead < clip.outTick) {
                return tryMakeTrimTarget(camera, clip, playhead, totalTicks, trimIn);
            }
        }
    }
    return std::nullopt;
}

} // namespace

void TimelinePanel::setViewPreferences(float trackListWidthRatio, float zoomScale, float horizontalScroll) {
    mTrackListWidthRatio = std::clamp(trackListWidthRatio, 0.15f, 0.50f);
    mZoomScale             = std::clamp(zoomScale, kMinZoomScale, kMaxZoomScale);
    mScrollX               = std::max(0.0f, horizontalScroll);
    mScrollY               = 0.0f;
    mPendingSeekTick       = -1;
    mSubmittedSeekTick     = -1;
    mSeekSubmitFrame       = -1;
    mObservedSeekPending   = false;
    mHasDebouncedSeek      = false;
    mHasLastSeekSubmitTime = false;
    mHasLastPaused         = false;
    mLastProjectPath.clear();
    mRulerDragTick = -1;
    mAnimator.clear();
    mDraggingKeyframeCameraId.clear();
    mDraggingKeyframeStartTick = -1;
    mDraggingKeyframeMoved     = false;
    mDraggingSpeedKeyframeOriginTick = -1;
    mDraggingSpeedKeyframeTick       = -1;
    mDraggingSpeedKeyframeMoved      = false;
    mDraggingFreezeKeyframeOriginTick = -1;
    mDraggingFreezeKeyframeTick       = -1;
    mDraggingFreezeKeyframeMoved      = false;
    mDraggingTimelapseKeyframeOriginTick = -1;
    mDraggingTimelapseKeyframeTick       = -1;
    mDraggingTimelapseKeyframeMoved      = false;
    mDraggingTimeOfDayKeyframeOriginTick = -1;
    mDraggingTimeOfDayKeyframeTick       = -1;
    mDraggingTimeOfDayKeyframeMoved      = false;
    mTimeOfDayGroupDrag                  = false;
    mTimeOfDayGroupDragDelta             = 0;
    mDraggingWeatherKeyframeOriginTick   = -1;
    mDraggingWeatherKeyframeTick         = -1;
    mDraggingWeatherKeyframeMoved        = false;
    mWeatherGroupDrag                    = false;
    mWeatherGroupDragDelta               = 0;
    mDraggingAudioTrackId.clear();
    mDraggingAudioClipId.clear();
    mDraggingAudioOriginTick = -1;
    mDraggingAudioDraftTick  = -1;
    mDraggingAudioMoved      = false;
    mTrackDragCameraId.clear();
    mTrackDragCancelled        = false;
    mClipDragMode              = 0;
    mClipDragCameraId.clear();
    mClipDragId.clear();
    mClipDragMoved             = false;
    mRangeDragMode             = 0;
    mExportMarkerDrag          = 0;
    mExportDragInTick          = -1;
    mExportDragOutTick         = -1;
}

bool TimelinePanel::isSeekInFlight(PanelContext const& ctx) const {
    return ctx.state.seekPending || mSubmittedSeekTick >= 0;
}

void TimelinePanel::syncSeekState(PanelContext const& ctx) {
    if (exporting::isExportActive(ctx.state.exportStatus.state) || !ctx.state.project) {
        mPendingSeekTick       = -1;
        mSubmittedSeekTick     = -1;
        mSeekSubmitFrame       = -1;
        mObservedSeekPending   = false;
        mHasDebouncedSeek      = false;
        mHasLastSeekSubmitTime = false;
        mHasLastPaused         = false;
        if (!ctx.state.project) mLastProjectPath.clear();
        return;
    }

    auto const& projectPath = ctx.state.project->projectPath;
    if (mLastProjectPath != projectPath) {
        bool const switched = !mLastProjectPath.empty();
        mLastProjectPath    = projectPath;
        if (switched) {
            mPendingSeekTick       = -1;
            mSubmittedSeekTick     = -1;
            mSeekSubmitFrame       = -1;
            mObservedSeekPending   = false;
            mHasDebouncedSeek      = false;
            mHasLastSeekSubmitTime = false;
            mHasLastPaused         = false;
        }
    }

    if (!mHasLastPaused) {
        mLastPaused    = ctx.state.paused;
        mHasLastPaused = true;
    } else if (mLastPaused != ctx.state.paused) {
        mLastPaused = ctx.state.paused;
        flushDebouncedSeek(ctx);
    }

    if (!ctx.state.editorVisible) {
        flushDebouncedSeek(ctx);
    }

    if (mSubmittedSeekTick >= 0) {
        if (ctx.state.seekPending) {
            mObservedSeekPending = true;
        } else if (mObservedSeekPending || mSeekSubmitFrame < 0 || ImGui::GetFrameCount() - mSeekSubmitFrame >= 2) {
            mSubmittedSeekTick   = -1;
            mSeekSubmitFrame     = -1;
            mObservedSeekPending = false;
        }
    }

    if (!mHasDebouncedSeek && mPendingSeekTick >= 0 && mSubmittedSeekTick < 0 && !ctx.state.seekPending) {
        mPendingSeekTick = -1;
    }
}

void TimelinePanel::submitSeekNow(PanelContext const& ctx, int tick) {
    int const clamped      = std::clamp(tick, 0, std::max(0, ctx.state.totalTicks));
    mPendingSeekTick       = clamped;
    mSubmittedSeekTick     = clamped;
    mSeekSubmitFrame       = ImGui::GetFrameCount();
    mObservedSeekPending   = false;
    mHasDebouncedSeek      = false;
    mLastSeekSubmitTime    = std::chrono::steady_clock::now();
    mHasLastSeekSubmitTime = true;
    EditorAction action{EditorActionType::Seek};
    action.tick = clamped;
    ctx.submitAction(std::move(action));
}

void TimelinePanel::flushDebouncedSeek(PanelContext const& ctx) {
    if (!mHasDebouncedSeek) return;
    mHasDebouncedSeek = false;
    if (mPendingSeekTick < 0 || !ctx.state.project || exporting::isExportActive(ctx.state.exportStatus.state)
        || (!mLastProjectPath.empty() && mLastProjectPath != ctx.state.project->projectPath)) {
        mPendingSeekTick = -1;
        return;
    }
    int const clamped = std::clamp(mPendingSeekTick, 0, std::max(0, ctx.state.totalTicks));
    if (clamped == ctx.state.currentTick && !isSeekInFlight(ctx)) {
        mPendingSeekTick = -1;
        return;
    }
    if (isSeekInFlight(ctx) && clamped == mSubmittedSeekTick) {
        mPendingSeekTick = clamped;
        return;
    }
    submitSeekNow(ctx, clamped);
}

int TimelinePanel::displayTick(PanelContext const& ctx) const {
    return std::clamp(
        mPendingSeekTick >= 0 ? mPendingSeekTick : ctx.state.currentTick,
        0,
        std::max(0, ctx.state.totalTicks)
    );
}

void TimelinePanel::updatePendingSeek(PanelContext const& ctx) {
    syncSeekState(ctx);
    if (mHasDebouncedSeek && std::chrono::steady_clock::now() >= mDebouncedSeekDeadline) {
        flushDebouncedSeek(ctx);
    }
}

void TimelinePanel::submitSeek(PanelContext const& ctx, int tick) {
    syncSeekState(ctx);
    int const  clamped      = std::clamp(tick, 0, std::max(0, ctx.state.totalTicks));
    bool const seekInFlight = isSeekInFlight(ctx);
    mHasDebouncedSeek       = false;
    if (clamped == ctx.state.currentTick && !seekInFlight) {
        mPendingSeekTick = -1;
        return;
    }
    if (seekInFlight && clamped == mSubmittedSeekTick) {
        mPendingSeekTick = clamped;
        return;
    }
    submitSeekNow(ctx, clamped);
}

void TimelinePanel::seekTo(PanelContext const& ctx, int tick) { submitSeek(ctx, tick); }

void TimelinePanel::seekRelative(PanelContext const& ctx, int tickDelta) {
    syncSeekState(ctx);
    int const total    = std::max(0, ctx.state.totalTicks);
    int const baseTick = mPendingSeekTick >= 0 ? mPendingSeekTick : ctx.state.currentTick;
    int const target   = std::clamp(baseTick + tickDelta, 0, total);
    if (target == ctx.state.currentTick && !isSeekInFlight(ctx)) {
        mPendingSeekTick  = -1;
        mHasDebouncedSeek = false;
        return;
    }
    if (mPendingSeekTick >= 0 && target == mPendingSeekTick) return;

    auto const now          = std::chrono::steady_clock::now();
    bool const recentSubmit = mHasLastSeekSubmitTime && (now - mLastSeekSubmitTime) < kSeekDebounceWindow;
    if (!mHasDebouncedSeek && !isSeekInFlight(ctx) && !recentSubmit) {
        submitSeekNow(ctx, target);
        return;
    }

    mPendingSeekTick       = target;
    mHasDebouncedSeek      = true;
    mDebouncedSeekDeadline = now + kSeekDebounceWindow;
}

void TimelinePanel::seekSmartEdge(PanelContext const& ctx, bool toEnd) {
    int const baseTick = mPendingSeekTick >= 0 ? mPendingSeekTick : ctx.state.currentTick;
    seekTo(
        ctx,
        state::editing::TimelineNavigation::resolveSmartEdgeTick(
            baseTick,
            ctx.state.totalTicks,
            ctx.commands.exportStartTick(),
            ctx.commands.exportEndTick(),
            toEnd
        )
    );
}

void TimelinePanel::seekAdjacentEditPoint(PanelContext const& ctx, bool forward) {
    auto const& state   = ctx.state;
    auto const  project = state.project;
    if (!project) return;

    int const  baseTick = mPendingSeekTick >= 0 ? mPendingSeekTick : state.currentTick;
    int        target   = forward ? state.totalTicks : 0;
    bool       found    = false;
    auto const consider = [&](int tick) {
        if ((forward && tick <= baseTick) || (!forward && tick >= baseTick)) return;
        if (!found || (forward ? tick < target : tick > target)) {
            target = tick;
            found  = true;
        }
    };

    consider(0);
    consider(state.totalTicks);
    int const exportIn  = ctx.commands.exportStartTick();
    int const exportOut = ctx.commands.exportEndTick();
    if (exportIn > 0 && exportIn < state.totalTicks) consider(exportIn);
    if (exportOut > 0 && exportOut < state.totalTicks) consider(exportOut);
    for (auto const& camera : project->cameras) {
        for (auto const& [tick, _] : camera.keysByTick) consider(tick);
        for (auto const& clip : camera.clips) {
            consider(clip.inTick);
            consider(clip.outTick);
        }
    }
    for (auto const& marker : project->markers) consider(marker.tick);
    for (auto const& [tick, _] : project->speedTrack.keysByTick) consider(tick);
    for (auto const& [tick, _] : project->freezeTrack.keysByTick) consider(tick);
    for (auto const& [tick, _] : project->timelapseTrack.keysByTick) consider(tick);
    for (auto const& [tick, _] : project->timeOfDayTrack.keysByTick) consider(tick);
    for (auto const& [tick, _] : project->weatherTrack.keysByTick) consider(tick);
    for (auto const& audioTrack : project->audioTracks) {
        for (auto const& audioClip : audioTrack.clips) consider(audioClip.startTick);
    }
    submitSeek(ctx, target);
}

bool TimelinePanel::addKeyframeAtPlayhead(PanelContext const& ctx) {
    auto const project = ctx.state.project;
    if (project && (ctx.selection.isSpeedTrackSelected() || ctx.selection.selectedSpeedKeyframe().has_value())) {
        if (project->speedTrack.locked) return false;
        int const tick = std::clamp(
            mPendingSeekTick >= 0 ? mPendingSeekTick : ctx.state.currentTick,
            0,
            std::max(0, ctx.state.totalTicks)
        );
        if (project->speedTrack.keysByTick.contains(tick)) return false;
        float const sampled =
            static_cast<float>(keyframe::sampleSpeedTrackAt(project->speedTrack, static_cast<long double>(tick)));
        EditorAction action{EditorActionType::AddSpeedKeyframe};
        action.tick       = tick;
        action.speedValue = sampled;
        ctx.submitAction(std::move(action));
        queueSpeedKeyframeSelection(tick);
        ctx.commands.showSelectionInspector();
        return true;
    }
    if (project && (ctx.selection.isFreezeTrackSelected() || ctx.selection.selectedFreezeKeyframe().has_value())) {
        int const tick = std::clamp(
            mPendingSeekTick >= 0 ? mPendingSeekTick : ctx.state.currentTick,
            0,
            std::max(0, ctx.state.totalTicks)
        );
        return addFreezeKeyframeAt(ctx, tick);
    }
    if (project
        && (ctx.selection.isTimelapseTrackSelected() || ctx.selection.selectedTimelapseKeyframe().has_value())) {
        int const tick = std::clamp(
            mPendingSeekTick >= 0 ? mPendingSeekTick : ctx.state.currentTick,
            0,
            std::max(0, ctx.state.totalTicks)
        );
        return addTimelapseKeyframeAt(ctx, tick);
    }
    if (project && (ctx.selection.isTimeOfDayTrackSelected() || !ctx.selection.selectedTimeOfDayKeyframes().empty())) {
        int const tick = std::clamp(
            mPendingSeekTick >= 0 ? mPendingSeekTick : ctx.state.currentTick,
            0,
            std::max(0, ctx.state.totalTicks)
        );
        return addTimeOfDayKeyframeAt(ctx, tick);
    }
    if (project && (ctx.selection.isWeatherTrackSelected() || !ctx.selection.selectedWeatherKeyframes().empty())) {
        int const tick = std::clamp(
            mPendingSeekTick >= 0 ? mPendingSeekTick : ctx.state.currentTick,
            0,
            std::max(0, ctx.state.totalTicks)
        );
        return addWeatherKeyframeAt(ctx, tick);
    }

    std::string cameraId = resolveKeyframeTargetCamera(ctx);
    if (cameraId.empty()) return false;

    int const tick = std::clamp(
        mPendingSeekTick >= 0 ? mPendingSeekTick : ctx.state.currentTick,
        0,
        std::max(0, ctx.state.totalTicks)
    );
    EditorAction action{EditorActionType::AddCameraKeyframe};
    action.id   = cameraId;
    action.tick = tick;
    if (ctx.commands.shortcutKeyframeLensMode() == ShortcutKeyframeLensMode::FreeCamera) {
        action.value = true;
        action.kind  = static_cast<int>(state::editing::model::CameraKeyframeMode::Interpolated);
    }
    ctx.submitAction(std::move(action));
    queueCameraKeyframeSelection(std::move(cameraId), tick);
    ctx.commands.showSelectionInspector();
    return true;
}

// Resolves a target track so the shortcut works without a prior selection.
std::string TimelinePanel::resolveKeyframeTargetCamera(PanelContext const& ctx) const {
    if (!ctx.state.project) return {};
    return state::editing::ClipOps::resolveKeyframeTargetCamera(*ctx.state.project, ctx.selection);
}

bool TimelinePanel::canAddKeyframeAtPlayhead(PanelContext const& ctx) const {
    if (exporting::isExportActive(ctx.state.exportStatus.state)) return false;
    auto const project = ctx.state.project;
    if (!project) return false;
    int const tick = std::clamp(
        mPendingSeekTick >= 0 ? mPendingSeekTick : ctx.state.currentTick,
        0,
        std::max(0, ctx.state.totalTicks)
    );
    if (ctx.selection.isSpeedTrackSelected() || ctx.selection.selectedSpeedKeyframe().has_value()) {
        return !project->speedTrack.locked && !project->speedTrack.keysByTick.contains(tick);
    }
    if (ctx.selection.isFreezeTrackSelected() || ctx.selection.selectedFreezeKeyframe().has_value()) {
        return !project->freezeTrack.locked && !project->freezeTrack.keysByTick.contains(tick);
    }
    if (ctx.selection.isTimelapseTrackSelected() || ctx.selection.selectedTimelapseKeyframe().has_value()) {
        return !project->timelapseTrack.locked && !project->timelapseTrack.keysByTick.contains(tick);
    }
    if (ctx.selection.isTimeOfDayTrackSelected() || !ctx.selection.selectedTimeOfDayKeyframes().empty()) {
        return !project->timeOfDayTrack.locked && !project->timeOfDayTrack.keysByTick.contains(tick);
    }
    if (ctx.selection.isWeatherTrackSelected() || !ctx.selection.selectedWeatherKeyframes().empty()) {
        return !project->weatherTrack.locked && !project->weatherTrack.keysByTick.contains(tick);
    }
    return !resolveKeyframeTargetCamera(ctx).empty();
}

bool TimelinePanel::canDeleteSelection(PanelContext const& ctx) const {
    if (exporting::isExportActive(ctx.state.exportStatus.state) || !ctx.selection.hasSelection()) return false;
    auto const project = ctx.state.project;
    if (!project) return false;

    auto const hasDeletableCameraKeyframe = [&]() {
        for (auto const& key : ctx.selection.keyframes()) {
            auto const cam = std::ranges::find(project->cameras, key.trackId, &state::editing::model::CameraEntity::id);
            if (cam == project->cameras.end() || cam->locked) continue;
            if (cam->keysByTick.contains(key.tick)) return true;
        }
        return false;
    };

    auto const hasHealableClipCut = [&]() {
        if (project->totalTicks <= 0) return false;
        for (auto const& cut : ctx.selection.clipCuts()) {
            auto const cam =
                std::ranges::find(project->cameras, cut.cameraId, &state::editing::model::CameraEntity::id);
            if (cam == project->cameras.end() || cam->locked) continue;
            if (cut.isGap()) {
                int const gIn  = std::clamp(cut.startTick, 0, project->totalTicks);
                int const gOut = std::clamp(cut.endTick, 0, project->totalTicks);
                if (gOut <= gIn) continue;
                bool const overlaps =
                    std::ranges::any_of(cam->clips, [&](auto const& c) { return c.inTick < gOut && c.outTick > gIn; });
                if (!overlaps) return true;
            } else if (cut.isSeam()) {
                std::optional<size_t> leftIdx;
                std::optional<size_t> rightIdx;
                for (size_t i = 0; i < cam->clips.size(); ++i) {
                    auto const& c = cam->clips[i];
                    if (c.inTick >= c.outTick) continue;
                    if (c.outTick == cut.startTick) leftIdx = i;
                    if (c.inTick == cut.startTick) rightIdx = i;
                }
                if (leftIdx && rightIdx && *leftIdx != *rightIdx && !cam->clips[*leftIdx].locked
                    && !cam->clips[*rightIdx].locked) {
                    return true;
                }
            }
        }
        return false;
    };

    if (ctx.selection.clipCutCount() > 0) {
        return hasHealableClipCut() || (ctx.selection.keyframeCount() > 0 && hasDeletableCameraKeyframe());
    }
    if (ctx.selection.keyframeCount() > 1) {
        return hasDeletableCameraKeyframe();
    }
    if (auto const* selectedMarker = ctx.selection.getAs<state::editing::model::SelectedMarker>()) {
        return std::ranges::any_of(project->markers, [&](auto const& marker) {
            return marker.id == selectedMarker->markerId;
        });
    }
    if (auto const* selectedClip = ctx.selection.getAs<state::editing::model::SelectedClip>()) {
        auto const hit = state::editing::ClipOps::findClipWithCamera(*project, selectedClip->clipId);
        return hit && !hit.camera->locked && !hit.clip->locked;
    }
    if (auto const* selectedCamera = ctx.selection.getAs<state::editing::model::SelectedCamera>()) {
        if (project->cameras.size() <= 1) return false;
        auto const cam =
            std::ranges::find(project->cameras, selectedCamera->cameraId, &state::editing::model::CameraEntity::id);
        return cam != project->cameras.end() && !cam->locked;
    }
    if (auto const* selectedKeyframe = ctx.selection.getAs<state::editing::model::SelectedKeyframe>()) {
        auto const cam =
            std::ranges::find(project->cameras, selectedKeyframe->trackId, &state::editing::model::CameraEntity::id);
        int const tick = std::clamp(selectedKeyframe->tick, 0, std::max(0, ctx.state.totalTicks));
        return cam != project->cameras.end() && !cam->locked && cam->keysByTick.contains(tick);
    }
    if (ctx.selection.isSpeedTrackSelected()) {
        return project->speedTrack.isVisible() && !project->speedTrack.locked;
    }
    if (auto const speedTick = ctx.selection.selectedSpeedKeyframe()) {
        return !project->speedTrack.locked && project->speedTrack.keysByTick.contains(*speedTick);
    }
    if (ctx.selection.isFreezeTrackSelected()) {
        return project->freezeTrack.isVisible() && !project->freezeTrack.locked;
    }
    if (auto const freezeTick = ctx.selection.selectedFreezeKeyframe()) {
        return !project->freezeTrack.locked && project->freezeTrack.keysByTick.contains(*freezeTick);
    }
    if (ctx.selection.isTimelapseTrackSelected()) {
        return project->timelapseTrack.isVisible() && !project->timelapseTrack.locked;
    }
    if (auto const timelapseTick = ctx.selection.selectedTimelapseKeyframe()) {
        return !project->timelapseTrack.locked && project->timelapseTrack.keysByTick.contains(*timelapseTick);
    }
    if (ctx.selection.isTimeOfDayTrackSelected()) {
        return project->timeOfDayTrack.isVisible() && !project->timeOfDayTrack.locked;
    }
    if (auto const todTicks = ctx.selection.selectedTimeOfDayKeyframes(); !todTicks.empty()) {
        return !project->timeOfDayTrack.locked && std::ranges::any_of(todTicks, [&](int tick) {
            return project->timeOfDayTrack.keysByTick.contains(tick);
        });
    }
    if (ctx.selection.isWeatherTrackSelected()) {
        return project->weatherTrack.isVisible() && !project->weatherTrack.locked;
    }
    if (auto const weatherTicks = ctx.selection.selectedWeatherKeyframes(); !weatherTicks.empty()) {
        return !project->weatherTrack.locked && std::ranges::any_of(weatherTicks, [&](int tick) {
            return project->weatherTrack.keysByTick.contains(tick);
        });
    }
    if (auto const audioClip = ctx.selection.selectedAudioClip()) {
        auto const* track = state::editing::ClipOps::findAudioTrack(*project, audioClip->trackId);
        return track && !track->locked && state::editing::ClipOps::findAudioClip(*track, audioClip->clipId) != nullptr;
    }
    if (auto const audioTrackId = ctx.selection.selectedAudioTrackId()) {
        auto const* track = state::editing::ClipOps::findAudioTrack(*project, *audioTrackId);
        return track && !track->locked;
    }
    return false;
}

bool TimelinePanel::deleteSelection(PanelContext const& ctx) {
    auto const project = ctx.state.project;
    if (!project) return false;

    EditorAction action;
    if (ctx.selection.clipCutCount() > 0) {
        action.type     = EditorActionType::HealClipCuts;
        action.clipCuts = ctx.selection.clipCuts();
        if (ctx.selection.keyframeCount() > 0) {
            action.keyframeRefs = selectedKeyframeRefs(ctx);
        }
    } else if (ctx.selection.keyframeCount() > 1) {
        action.type         = EditorActionType::DeleteCameraKeyframes;
        action.keyframeRefs = selectedKeyframeRefs(ctx);
    } else if (auto const* selectedMarker = ctx.selection.getAs<state::editing::model::SelectedMarker>()) {
        action.type = EditorActionType::DeleteMarker;
        action.id   = selectedMarker->markerId;
    } else if (auto const* selectedClip = ctx.selection.getAs<state::editing::model::SelectedClip>()) {
        auto const hit = state::editing::ClipOps::findClipWithCamera(*project, selectedClip->clipId);
        if (!hit || hit.camera->locked || hit.clip->locked) return false;
        action.type = EditorActionType::DeleteClip;
        action.id   = selectedClip->clipId;
    } else if (auto const* selectedCamera = ctx.selection.getAs<state::editing::model::SelectedCamera>();
               selectedCamera && project->cameras.size() > 1) {
        auto const cam =
            std::ranges::find(project->cameras, selectedCamera->cameraId, &state::editing::model::CameraEntity::id);
        if (cam == project->cameras.end() || cam->locked) return false;
        action.type = EditorActionType::DeleteCamera;
        action.id   = selectedCamera->cameraId;
    } else if (auto const* selectedKeyframe = ctx.selection.getAs<state::editing::model::SelectedKeyframe>()) {
        auto const cam =
            std::ranges::find(project->cameras, selectedKeyframe->trackId, &state::editing::model::CameraEntity::id);
        if (cam == project->cameras.end() || cam->locked) return false;
        action.type = EditorActionType::DeleteCameraKeyframe;
        action.id   = selectedKeyframe->trackId;
        action.tick = selectedKeyframe->tick;
    } else if (ctx.selection.isSpeedTrackSelected()) {
        if (!project->speedTrack.isVisible() || project->speedTrack.locked) return false;
        action.type = EditorActionType::RemoveSpeedTrack;
    } else if (auto const speedTick = ctx.selection.selectedSpeedKeyframe()) {
        if (project->speedTrack.locked) return false;
        action.type = EditorActionType::DeleteSpeedKeyframe;
        action.tick = *speedTick;
    } else if (ctx.selection.isFreezeTrackSelected()) {
        if (!project->freezeTrack.isVisible() || project->freezeTrack.locked) return false;
        action.type = EditorActionType::RemoveFreezeTrack;
    } else if (auto const freezeTick = ctx.selection.selectedFreezeKeyframe()) {
        if (project->freezeTrack.locked) return false;
        action.type = EditorActionType::DeleteFreezeKeyframe;
        action.tick = *freezeTick;
    } else if (ctx.selection.isTimelapseTrackSelected()) {
        if (!project->timelapseTrack.isVisible() || project->timelapseTrack.locked) return false;
        action.type = EditorActionType::RemoveTimelapseTrack;
    } else if (auto const timelapseTick = ctx.selection.selectedTimelapseKeyframe()) {
        if (project->timelapseTrack.locked) return false;
        action.type = EditorActionType::DeleteTimelapseKeyframe;
        action.tick = *timelapseTick;
    } else if (ctx.selection.isTimeOfDayTrackSelected()) {
        if (!project->timeOfDayTrack.isVisible() || project->timeOfDayTrack.locked) return false;
        action.type = EditorActionType::RemoveTimeOfDayTrack;
    } else if (auto const todTicks = ctx.selection.selectedTimeOfDayKeyframes(); !todTicks.empty()) {
        if (project->timeOfDayTrack.locked) return false;
        if (todTicks.size() > 1) {
            action.type  = EditorActionType::RemoveTimeOfDayKeyframes;
            action.ticks = todTicks;
        } else {
            action.type = EditorActionType::RemoveTimeOfDayKeyframe;
            action.tick = todTicks.front();
        }
    } else if (ctx.selection.isWeatherTrackSelected()) {
        if (!project->weatherTrack.isVisible() || project->weatherTrack.locked) return false;
        action.type = EditorActionType::RemoveWeatherTrack;
    } else if (auto const weatherTicks = ctx.selection.selectedWeatherKeyframes(); !weatherTicks.empty()) {
        if (project->weatherTrack.locked) return false;
        if (weatherTicks.size() > 1) {
            action.type  = EditorActionType::RemoveWeatherKeyframes;
            action.ticks = weatherTicks;
        } else {
            action.type = EditorActionType::RemoveWeatherKeyframe;
            action.tick = weatherTicks.front();
        }
    } else if (auto const audioClip = ctx.selection.selectedAudioClip()) {
        auto const* track = state::editing::ClipOps::findAudioTrack(*project, audioClip->trackId);
        if (!track || track->locked || !state::editing::ClipOps::findAudioClip(*track, audioClip->clipId)) {
            return false;
        }
        action.type        = EditorActionType::RemoveAudioClip;
        action.id          = audioClip->trackId;
        action.secondaryId = audioClip->clipId;
    } else if (auto const audioTrackId = ctx.selection.selectedAudioTrackId()) {
        auto const* track = state::editing::ClipOps::findAudioTrack(*project, *audioTrackId);
        if (!track || track->locked) return false;
        action.type = EditorActionType::RemoveAudioTrack;
        action.id   = *audioTrackId;
    } else {
        return false;
    }

    ctx.submitAction(std::move(action));
    ctx.selection.clear();
    return true;
}

bool TimelinePanel::selectAllKeyframes(PanelContext const& ctx) {
    auto const project = ctx.state.project;
    if (!project) return false;
    if ((ctx.selection.isTimeOfDayTrackSelected() || !ctx.selection.selectedTimeOfDayKeyframes().empty())
        && !project->timeOfDayTrack.locked && !project->timeOfDayTrack.keysByTick.empty()) {
        std::vector<int> ticks;
        ticks.reserve(project->timeOfDayTrack.keysByTick.size());
        for (auto const& [tick, _] : project->timeOfDayTrack.keysByTick) ticks.push_back(tick);
        if (ticks.size() == 1) ctx.selection.selectTimeOfDayKeyframe(ticks.front());
        else ctx.selection.selectTimeOfDayKeyframes(std::move(ticks));
        return true;
    }
    if ((ctx.selection.isWeatherTrackSelected() || !ctx.selection.selectedWeatherKeyframes().empty())
        && !project->weatherTrack.locked && !project->weatherTrack.keysByTick.empty()) {
        std::vector<int> ticks;
        ticks.reserve(project->weatherTrack.keysByTick.size());
        for (auto const& [tick, _] : project->weatherTrack.keysByTick) ticks.push_back(tick);
        if (ticks.size() == 1) ctx.selection.selectWeatherKeyframe(ticks.front());
        else ctx.selection.selectWeatherKeyframes(std::move(ticks));
        return true;
    }
    // Locked tracks stay out so a group move is never rejected because of them.
    std::vector<state::editing::model::SelectedKeyframe> keys;
    for (auto const& camera : project->cameras) {
        if (camera.locked) continue;
        for (auto const& [tick, _] : camera.keysByTick) keys.push_back({camera.id, tick});
    }
    if (keys.empty()) return false;
    ctx.selection.setKeyframes(std::move(keys));
    return true;
}

bool TimelinePanel::copySelection(PanelContext const& ctx) {
    auto const project = ctx.state.project;
    if (!project || ctx.selection.keyframeCount() == 0) return false;

    std::vector<ClipboardKey> clip;
    int                       firstTick = std::numeric_limits<int>::max();
    for (auto const& selected : ctx.selection.keyframes()) {
        auto const camera = std::ranges::find(project->cameras, selected.trackId, &state::editing::model::CameraEntity::id);
        if (camera == project->cameras.end()) continue;
        auto const key = camera->keysByTick.find(selected.tick);
        if (key == camera->keysByTick.end()) continue;
        clip.push_back({camera->id, key->first, key->second});
        firstTick = std::min(firstTick, key->first);
    }
    if (clip.empty()) return false;
    for (auto& entry : clip) entry.offset -= firstTick;
    mKeyframeClipboard = std::move(clip);
    return true;
}

bool TimelinePanel::pasteAtPlayhead(PanelContext const& ctx) {
    int const         tick   = mPendingSeekTick >= 0 ? mPendingSeekTick : ctx.state.currentTick;
    std::string const target = resolveKeyframeTargetCamera(ctx);
    if (target.empty()) return false;
    return pasteKeyframes(ctx, tick, target);
}

bool TimelinePanel::pasteKeyframes(PanelContext const& ctx, int anchorTick, std::string const& targetCameraId) {
    auto const project = ctx.state.project;
    if (!project || mKeyframeClipboard.empty()) return false;

    bool const singleCamera = std::ranges::all_of(mKeyframeClipboard, [&](ClipboardKey const& entry) {
        return entry.cameraId == mKeyframeClipboard.front().cameraId;
    });
    std::vector<state::editing::model::KeyframeRef>      refs;
    std::vector<state::editing::model::SelectedKeyframe> landed;
    for (auto const& entry : mKeyframeClipboard) {
        std::string const& cameraId = singleCamera && !targetCameraId.empty() ? targetCameraId : entry.cameraId;
        int const          tick     = anchorTick + entry.offset;
        if (tick < 0 || tick > ctx.state.totalTicks) continue;
        auto const camera = std::ranges::find(project->cameras, cameraId, &state::editing::model::CameraEntity::id);
        if (camera == project->cameras.end() || camera->locked || camera->keysByTick.contains(tick)) continue;
        refs.push_back({cameraId, tick, entry.pose});
        landed.push_back({cameraId, tick});
    }
    if (refs.empty()) return false;

    EditorAction action{EditorActionType::AddCameraKeyframes};
    action.keyframeRefs = std::move(refs);
    ctx.submitAction(std::move(action));
    queueKeyframeSelection(std::move(landed));
    ctx.commands.showSelectionInspector();
    return true;
}

bool TimelinePanel::addMarkerAtPlayhead(PanelContext const& ctx) {
    return addMarkerAt(ctx, mPendingSeekTick >= 0 ? mPendingSeekTick : ctx.state.currentTick);
}

bool TimelinePanel::addMarkerAt(PanelContext const& ctx, int tick) {
    auto const project = ctx.state.project;
    if (!project) return false;
    tick = std::clamp(tick, 0, std::max(0, ctx.state.totalTicks));
    // One marker per tick: pressing M on an existing one just selects it.
    if (auto const existing = std::ranges::find(project->markers, tick, &state::editing::model::Marker::tick);
        existing != project->markers.end()) {
        ctx.selection.select(state::editing::model::SelectedMarker{existing->id});
        return false;
    }
    std::string id = state::editing::command::nextMarkerId(*project);
    EditorAction action{EditorActionType::AddMarker};
    action.id   = id;
    action.tick = tick;
    action.name = "playback.refactorEditor.defaults.marker"_tr(project->markers.size() + 1);
    ctx.submitAction(std::move(action));
    queueMarkerSelection(std::move(id));
    return true;
}

bool TimelinePanel::addFreezeKeyframeAt(PanelContext const& ctx, int tick) {
    auto const project = ctx.state.project;
    if (!project || project->freezeTrack.locked) return false;
    tick = std::clamp(tick, 0, std::max(0, ctx.state.totalTicks));
    if (project->freezeTrack.keysByTick.contains(tick)) return false;
    EditorAction action{EditorActionType::AddFreezeKeyframe};
    action.tick  = tick;
    action.value = defaultFreezeStateAt(project->freezeTrack, tick);
    action.kind  = 0;
    ctx.submitAction(std::move(action));
    queueFreezeKeyframeSelection(tick);
    ctx.commands.showSelectionInspector();
    return true;
}

bool TimelinePanel::addTimelapseKeyframeAt(PanelContext const& ctx, int tick) {
    auto const project = ctx.state.project;
    if (!project || project->timelapseTrack.locked) return false;
    tick = std::clamp(tick, 0, std::max(0, ctx.state.totalTicks));
    if (project->timelapseTrack.keysByTick.contains(tick)) return false;
    int const    suggested = keyframe::suggestTimelapseOutputTicks(project->timelapseTrack, tick);
    EditorAction action{EditorActionType::AddTimelapseKeyframe};
    action.tick          = tick;
    action.secondaryTick = suggested;
    ctx.submitAction(std::move(action));
    queueTimelapseKeyframeSelection(tick);
    ctx.commands.showSelectionInspector();
    return true;
}

bool TimelinePanel::addTimeOfDayKeyframeAt(PanelContext const& ctx, int tick) {
    auto const project = ctx.state.project;
    if (!project || project->timeOfDayTrack.locked) return false;
    tick = std::clamp(tick, 0, std::max(0, ctx.state.totalTicks));
    if (project->timeOfDayTrack.keysByTick.contains(tick)) return false;
    std::optional<double> sampled;
    if (!project->timeOfDayTrack.keysByTick.empty()) {
        if (project->timeOfDayTrack.enabled) {
            sampled = keyframe::evaluateTimeOfDayAt(project->timeOfDayTrack, static_cast<double>(tick));
        } else {
            auto enabledTrack    = project->timeOfDayTrack;
            enabledTrack.enabled = true;
            sampled              = keyframe::evaluateTimeOfDayAt(enabledTrack, static_cast<double>(tick));
        }
    } else {
        sampled = keyframe::resolveEffectiveTimeOfDay(*project, static_cast<double>(tick));
    }
    int const timeOfDay =
        sampled ? state::editing::model::clampTimeOfDayTicks(static_cast<int>(std::llround(*sampled))) : 6000;
    EditorAction action{EditorActionType::AddTimeOfDayKeyframe};
    action.tick          = tick;
    action.secondaryTick = timeOfDay;
    action.kind          = static_cast<int>(state::editing::model::CameraInterpolationType::Linear);
    ctx.submitAction(std::move(action));
    queueTimeOfDayKeyframeSelection(tick);
    ctx.commands.showSelectionInspector();
    return true;
}

bool TimelinePanel::addWeatherKeyframeAt(PanelContext const& ctx, int tick) {
    auto const project = ctx.state.project;
    if (!project || project->weatherTrack.locked) return false;
    tick = std::clamp(tick, 0, std::max(0, ctx.state.totalTicks));
    if (project->weatherTrack.keysByTick.contains(tick)) return false;

    state::editing::model::WeatherOverride weather = state::editing::model::WeatherOverride::Rain;
    if (!project->weatherTrack.keysByTick.empty()) {
        std::optional<state::editing::model::WeatherOverride> sampled;
        if (project->weatherTrack.enabled) {
            sampled = keyframe::evaluateWeatherAt(project->weatherTrack, static_cast<double>(tick));
        } else {
            auto enabledTrack    = project->weatherTrack;
            enabledTrack.enabled = true;
            sampled              = keyframe::evaluateWeatherAt(enabledTrack, static_cast<double>(tick));
        }
        weather = sampled ? *sampled : project->weatherTrack.keysByTick.begin()->second.weather;
    } else if (project->weatherOverride != state::editing::model::WeatherOverride::Recorded) {
        weather = project->weatherOverride;
    }

    EditorAction action{EditorActionType::AddWeatherKeyframe};
    action.tick = tick;
    action.kind = static_cast<int>(weather);
    ctx.submitAction(std::move(action));
    queueWeatherKeyframeSelection(tick);
    ctx.commands.showSelectionInspector();
    return true;
}

bool TimelinePanel::promptAndAddAudioClip(PanelContext const& ctx, std::string const& trackId, int tick) {
    auto const project = ctx.state.project;
    if (!project) return false;
    auto const* track = state::editing::ClipOps::findAudioTrack(*project, trackId);
    if (!track || track->locked) return false;
    int const clampedTick = std::clamp(tick, 0, std::max(0, ctx.state.totalTicks));
    playback::utils::requestPickAudioFile(
        [pending = mPendingAudioPick, trackId, clampedTick](std::optional<std::filesystem::path> picked) {
            if (!picked) return;
            std::lock_guard lock(pending->mutex);
            pending->result = PendingAudioPick::Result{trackId, clampedTick, std::move(*picked)};
        }
    );
    return true;
}

bool TimelinePanel::canSplitClipAtPlayhead(PanelContext const& ctx) const {
    auto const project = ctx.state.project;
    if (!project) return false;
    int const tick = mPendingSeekTick >= 0 ? mPendingSeekTick : ctx.state.currentTick;
    return findSplittableClip(*project, ctx.selection, tick).has_value();
}

bool TimelinePanel::splitClipAtPlayhead(PanelContext const& ctx) {
    auto const project = ctx.state.project;
    if (!project) return false;
    int const  tick  = mPendingSeekTick >= 0 ? mPendingSeekTick : ctx.state.currentTick;
    auto const match = findSplittableClip(*project, ctx.selection, tick);
    if (!match) return false;

    EditorAction action{EditorActionType::SplitClip};
    action.id   = *match;
    action.tick = tick;
    ctx.submitAction(std::move(action));
    return true;
}

bool TimelinePanel::canTrimClipAtPlayhead(PanelContext const& ctx, bool trimIn) const {
    auto const project = ctx.state.project;
    if (!project) return false;
    int const tick = mPendingSeekTick >= 0 ? mPendingSeekTick : ctx.state.currentTick;
    return findTrimmableClip(*project, ctx.selection, tick, ctx.state.totalTicks, trimIn).has_value();
}

bool TimelinePanel::trimClipAtPlayhead(PanelContext const& ctx, bool trimIn) {
    auto const project = ctx.state.project;
    if (!project) return false;
    int const  tick  = mPendingSeekTick >= 0 ? mPendingSeekTick : ctx.state.currentTick;
    auto const match = findTrimmableClip(*project, ctx.selection, tick, ctx.state.totalTicks, trimIn);
    if (!match) return false;

    EditorAction action{EditorActionType::MoveAndTrimClip};
    action.id            = match->clipId;
    action.tick          = match->newInTick;
    action.secondaryTick = match->newOutTick;
    ctx.submitAction(std::move(action));
    return true;
}

void TimelinePanel::seekAdjacentMarker(PanelContext const& ctx, bool forward) {
    auto const project = ctx.state.project;
    if (!project) return;
    int const baseTick = mPendingSeekTick >= 0 ? mPendingSeekTick : ctx.state.currentTick;
    int       target   = -1;
    for (auto const& marker : project->markers) {
        if (forward ? marker.tick <= baseTick : marker.tick >= baseTick) continue;
        if (target < 0 || (forward ? marker.tick < target : marker.tick > target)) target = marker.tick;
    }
    if (target >= 0) submitSeek(ctx, target);
}

int TimelinePanel::snapToEditPoints(
    PanelContext const&                                 ctx,
    int                                                 tick,
    float                                               pixelsPerTick,
    bool                                                includePlayhead,
    bool                                                includeExportRange,
    std::function<bool(std::string const&, int)> const& skipKey,
    std::string_view                                    skipMarkerId,
    std::string_view                                    skipClipId,
    std::optional<int>                                  skipSpeedKeyTick,
    std::optional<int>                                  skipFreezeKeyTick,
    std::optional<int>                                  skipTimelapseKeyTick,
    std::string_view                                    skipAudioClipId,
    std::function<bool(int)> const&                     skipTimeOfDayKey,
    std::function<bool(int)> const&                     skipWeatherKey
) {
    auto const project = ctx.state.project;
    if (!project || pixelsPerTick <= 0.0f) return tick;

    float const radius   = kSnapPixelRadius * metrics::scale();
    float       bestDist = std::numeric_limits<float>::max();
    int         best     = -1;
    auto const  consider = [&](int candidate) {
        if (candidate < 0) return;
        float const distance = static_cast<float>(std::abs(candidate - tick)) * pixelsPerTick;
        if (distance <= radius && distance < bestDist) {
            bestDist = distance;
            best     = candidate;
        }
    };
    for (auto const& camera : project->cameras) {
        for (auto const& [keyTick, _] : camera.keysByTick) {
            if (skipKey && skipKey(camera.id, keyTick)) continue;
            consider(keyTick);
        }
        for (auto const& clip : camera.clips) {
            if (clip.id == skipClipId) continue;
            consider(clip.inTick);
            consider(clip.outTick);
        }
    }
    for (auto const& [speedTick, _] : project->speedTrack.keysByTick) {
        if (skipSpeedKeyTick && *skipSpeedKeyTick == speedTick) continue;
        consider(speedTick);
    }
    for (auto const& [freezeTick, _] : project->freezeTrack.keysByTick) {
        if (skipFreezeKeyTick && *skipFreezeKeyTick == freezeTick) continue;
        consider(freezeTick);
    }
    for (auto const& [timelapseTick, _] : project->timelapseTrack.keysByTick) {
        if (skipTimelapseKeyTick && *skipTimelapseKeyTick == timelapseTick) continue;
        consider(timelapseTick);
    }
    for (auto const& [todTick, _] : project->timeOfDayTrack.keysByTick) {
        if (skipTimeOfDayKey && skipTimeOfDayKey(todTick)) continue;
        consider(todTick);
    }
    for (auto const& [weatherTick, _] : project->weatherTrack.keysByTick) {
        if (skipWeatherKey && skipWeatherKey(weatherTick)) continue;
        consider(weatherTick);
    }
    for (auto const& audioTrack : project->audioTracks) {
        for (auto const& audioClip : audioTrack.clips) {
            if (!skipAudioClipId.empty() && audioClip.id == skipAudioClipId) continue;
            consider(audioClip.startTick);
        }
    }
    for (auto const& marker : project->markers) {
        if (marker.id != skipMarkerId) consider(marker.tick);
    }
    if (includePlayhead) consider(mPendingSeekTick >= 0 ? mPendingSeekTick : ctx.state.currentTick);
    if (includeExportRange) {
        consider(ctx.commands.exportStartTick());
        consider(ctx.commands.exportEndTick());
    }
    if (best < 0) return tick;
    mSnapGuideTick = best;
    return best;
}

void TimelinePanel::clearPendingSelection() {
    mPendingKeySelection.clear();
    mPendingMarkerSelection.clear();
    mPendingSpeedTrackSelection = false;
    mPendingSpeedKeyframeSelection.reset();
    mPendingFreezeTrackSelection = false;
    mPendingFreezeKeyframeSelection.reset();
    mPendingTimelapseTrackSelection = false;
    mPendingTimelapseKeyframeSelection.reset();
    mPendingTimeOfDayTrackSelection = false;
    mPendingTimeOfDayKeyframeSelection.reset();
    mPendingTimeOfDayKeyframesSelection.clear();
    mPendingWeatherTrackSelection = false;
    mPendingWeatherKeyframeSelection.reset();
    mPendingWeatherKeyframesSelection.clear();
    mPendingAudioTrackSelection.clear();
    mPendingAudioClipTrackId.clear();
    mPendingAudioClipId.clear();
    mPendingSelectionFrames = 0;
}

void TimelinePanel::queueKeyframeSelection(std::vector<state::editing::model::SelectedKeyframe> keys) {
    clearPendingSelection();
    mPendingKeySelection    = std::move(keys);
    mPendingSelectionFrames = kPendingSelectionFrames;
}

void TimelinePanel::queueCameraKeyframeSelection(std::string cameraId, int tick) {
    queueKeyframeSelection({
        {std::move(cameraId), tick}
    });
}

void TimelinePanel::queueMarkerSelection(std::string markerId) {
    clearPendingSelection();
    mPendingMarkerSelection = std::move(markerId);
    mPendingSelectionFrames = kPendingSelectionFrames;
}

void TimelinePanel::queueSpeedTrackSelection() {
    clearPendingSelection();
    mPendingSpeedTrackSelection = true;
    mPendingSelectionFrames     = kPendingSelectionFrames;
}

void TimelinePanel::queueSpeedKeyframeSelection(int tick) {
    clearPendingSelection();
    mPendingSpeedKeyframeSelection = tick;
    mPendingSelectionFrames        = kPendingSelectionFrames;
}

void TimelinePanel::queueFreezeTrackSelection() {
    clearPendingSelection();
    mPendingFreezeTrackSelection = true;
    mPendingSelectionFrames      = kPendingSelectionFrames;
}

void TimelinePanel::queueFreezeKeyframeSelection(int tick) {
    clearPendingSelection();
    mPendingFreezeKeyframeSelection = tick;
    mPendingSelectionFrames         = kPendingSelectionFrames;
}

void TimelinePanel::queueTimelapseTrackSelection() {
    clearPendingSelection();
    mPendingTimelapseTrackSelection = true;
    mPendingSelectionFrames         = kPendingSelectionFrames;
}

void TimelinePanel::queueTimelapseKeyframeSelection(int tick) {
    clearPendingSelection();
    mPendingTimelapseKeyframeSelection = tick;
    mPendingSelectionFrames            = kPendingSelectionFrames;
}

void TimelinePanel::queueTimeOfDayTrackSelection() {
    clearPendingSelection();
    mPendingTimeOfDayTrackSelection = true;
    mPendingSelectionFrames         = kPendingSelectionFrames;
}

void TimelinePanel::queueTimeOfDayKeyframeSelection(int tick) {
    clearPendingSelection();
    mPendingTimeOfDayKeyframeSelection = tick;
    mPendingSelectionFrames            = kPendingSelectionFrames;
}

void TimelinePanel::queueTimeOfDayKeyframesSelection(std::vector<int> ticks) {
    clearPendingSelection();
    mPendingTimeOfDayKeyframesSelection = std::move(ticks);
    mPendingSelectionFrames             = kPendingSelectionFrames;
}

void TimelinePanel::queueWeatherTrackSelection() {
    clearPendingSelection();
    mPendingWeatherTrackSelection = true;
    mPendingSelectionFrames       = kPendingSelectionFrames;
}

void TimelinePanel::queueWeatherKeyframeSelection(int tick) {
    clearPendingSelection();
    mPendingWeatherKeyframeSelection = tick;
    mPendingSelectionFrames          = kPendingSelectionFrames;
}

void TimelinePanel::queueWeatherKeyframesSelection(std::vector<int> ticks) {
    clearPendingSelection();
    mPendingWeatherKeyframesSelection = std::move(ticks);
    mPendingSelectionFrames           = kPendingSelectionFrames;
}

void TimelinePanel::queueAudioTrackSelection(std::string trackId) {
    clearPendingSelection();
    mPendingAudioTrackSelection = std::move(trackId);
    mPendingSelectionFrames     = kPendingSelectionFrames;
}

void TimelinePanel::queueAudioClipSelection(std::string trackId, std::string clipId) {
    clearPendingSelection();
    mPendingAudioClipTrackId = std::move(trackId);
    mPendingAudioClipId      = std::move(clipId);
    mPendingSelectionFrames  = kPendingSelectionFrames;
}

void TimelinePanel::applyPendingSelection(PanelContext const& ctx) {
    updatePendingSeek(ctx);
    if (mPendingSelectionFrames <= 0) return;
    auto const project = ctx.state.project;
    if (!project) return;
    bool const lastChance = --mPendingSelectionFrames == 0;

    bool done = false;
    if (!mPendingMarkerSelection.empty()) {
        if (std::ranges::any_of(project->markers, [&](auto const& marker) { return marker.id == mPendingMarkerSelection; })) {
            ctx.selection.select(state::editing::model::SelectedMarker{mPendingMarkerSelection});
            done = true;
        }
    } else if (mPendingSpeedTrackSelection) {
        if (project->speedTrack.isVisible()) {
            ctx.selection.selectSpeedTrack();
            done = true;
        }
    } else if (mPendingSpeedKeyframeSelection.has_value()) {
        if (project->speedTrack.keysByTick.contains(*mPendingSpeedKeyframeSelection)) {
            ctx.selection.selectSpeedKeyframe(*mPendingSpeedKeyframeSelection);
            done = true;
        }
    } else if (mPendingFreezeTrackSelection) {
        if (project->freezeTrack.isVisible()) {
            ctx.selection.selectFreezeTrack();
            done = true;
        }
    } else if (mPendingFreezeKeyframeSelection.has_value()) {
        if (project->freezeTrack.keysByTick.contains(*mPendingFreezeKeyframeSelection)) {
            ctx.selection.selectFreezeKeyframe(*mPendingFreezeKeyframeSelection);
            done = true;
        }
    } else if (mPendingTimelapseTrackSelection) {
        if (project->timelapseTrack.isVisible()) {
            ctx.selection.selectTimelapseTrack();
            done = true;
        }
    } else if (mPendingTimelapseKeyframeSelection.has_value()) {
        if (project->timelapseTrack.keysByTick.contains(*mPendingTimelapseKeyframeSelection)) {
            ctx.selection.selectTimelapseKeyframe(*mPendingTimelapseKeyframeSelection);
            done = true;
        }
    } else if (mPendingTimeOfDayTrackSelection) {
        if (project->timeOfDayTrack.isVisible()) {
            ctx.selection.selectTimeOfDayTrack();
            done = true;
        }
    } else if (mPendingTimeOfDayKeyframeSelection.has_value()) {
        if (project->timeOfDayTrack.keysByTick.contains(*mPendingTimeOfDayKeyframeSelection)) {
            ctx.selection.selectTimeOfDayKeyframe(*mPendingTimeOfDayKeyframeSelection);
            done = true;
        }
    } else if (!mPendingTimeOfDayKeyframesSelection.empty()) {
        std::vector<int> present;
        for (int const tick : mPendingTimeOfDayKeyframesSelection) {
            if (project->timeOfDayTrack.keysByTick.contains(tick)) present.push_back(tick);
        }
        if (!present.empty() && (present.size() == mPendingTimeOfDayKeyframesSelection.size() || lastChance)) {
            if (present.size() == 1) ctx.selection.selectTimeOfDayKeyframe(present.front());
            else ctx.selection.selectTimeOfDayKeyframes(std::move(present));
            done = true;
        }
    } else if (mPendingWeatherTrackSelection) {
        if (project->weatherTrack.isVisible()) {
            ctx.selection.selectWeatherTrack();
            done = true;
        }
    } else if (mPendingWeatherKeyframeSelection.has_value()) {
        if (project->weatherTrack.keysByTick.contains(*mPendingWeatherKeyframeSelection)) {
            ctx.selection.selectWeatherKeyframe(*mPendingWeatherKeyframeSelection);
            done = true;
        }
    } else if (!mPendingWeatherKeyframesSelection.empty()) {
        std::vector<int> present;
        for (int const tick : mPendingWeatherKeyframesSelection) {
            if (project->weatherTrack.keysByTick.contains(tick)) present.push_back(tick);
        }
        if (!present.empty() && (present.size() == mPendingWeatherKeyframesSelection.size() || lastChance)) {
            if (present.size() == 1) ctx.selection.selectWeatherKeyframe(present.front());
            else ctx.selection.selectWeatherKeyframes(std::move(present));
            done = true;
        }
    } else if (!mPendingAudioTrackSelection.empty()) {
        if (state::editing::ClipOps::findAudioTrack(*project, mPendingAudioTrackSelection) != nullptr) {
            ctx.selection.selectAudioTrack(mPendingAudioTrackSelection);
            done = true;
        }
    } else if (!mPendingAudioClipTrackId.empty() && !mPendingAudioClipId.empty()) {
        if (auto const* track = state::editing::ClipOps::findAudioTrack(*project, mPendingAudioClipTrackId);
            track && state::editing::ClipOps::findAudioClip(*track, mPendingAudioClipId) != nullptr) {
            ctx.selection.selectAudioClip(mPendingAudioClipTrackId, mPendingAudioClipId);
            done = true;
        }
    } else {
        std::vector<state::editing::model::SelectedKeyframe> present;
        for (auto const& key : mPendingKeySelection) {
            auto const camera = std::ranges::find(project->cameras, key.trackId, &state::editing::model::CameraEntity::id);
            if (camera != project->cameras.end() && camera->keysByTick.contains(key.tick)) present.push_back(key);
        }
        // Wait until every key exists; on the last frame settle for whatever made it.
        if (!present.empty() && (present.size() == mPendingKeySelection.size() || lastChance)) {
            ctx.selection.setKeyframes(std::move(present));
            done = true;
        }
    }
    if (done || lastChance) {
        clearPendingSelection();
    }
}

void TimelinePanel::zoomIn() { mZoomScale = std::min(kMaxZoomScale, mZoomScale * kZoomStep); }

void TimelinePanel::zoomOut() { mZoomScale = std::max(kMinZoomScale, mZoomScale / kZoomStep); }

void TimelinePanel::resetZoom() {
    mZoomScale = kMinZoomScale;
    mScrollX   = 0.0f;
}

} // namespace playback::editor::ui
