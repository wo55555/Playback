#include "EditorController.h"
#include "EditorControllerInternal.h"

#include "playback/configuration/PreferencesStore.h"
#include "playback/core/replay/ReplaySampleTime.h"
#include "playback/core/replay/ReplayTypes.h"
#include "playback/core/replay/ReplayWeatherMode.h"
#include "playback/core/replay/Replayer.h"
#include "playback/exporting/ExportPlanCompiler.h"
#include "playback/exporting/ExportSession.h"
#include "playback/exporting/ExportTypes.h"
#include "playback/keyframe/CameraRenderState.h"
#include "playback/keyframe/CameraTimelineEvaluator.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/keyframe/TimeOfDayTimelineEvaluator.h"
#include "playback/keyframe/WeatherTimelineEvaluator.h"
#include "playback/state/ControlContract.h"
#include "playback/state/editing/ClipOps.h"
#include "playback/ui/HostUi.h"
#include "playback/utils/Log.h"
#include "playback/utils/PathUtf8.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace playback::state {

namespace {

using core::util::pathToUtf8;
using detail::kAutosaveInterval;
using detail::replayPreferenceKey;

std::optional<state::editing::model::EditorStateExt>
resolveExportJobProject(state::editing::model::EditorStateExt const& project, QueuedExportJob const& job) {
    std::optional<state::editing::model::EditorStateExt> result;
    if (job.sceneId.empty()) {
        result = project;
    } else {
        auto const* scene = state::editing::ClipOps::findScene(project, job.sceneId);
        if (!scene) return std::nullopt;
        result = state::editing::ClipOps::buildProjectForScene(project, *scene);
    }
    if (job.settings.rangeMode == exporting::ExportRangeMode::SingleClip && job.settings.selectedClipIds.size() == 1) {
        if (auto const hit =
                state::editing::ClipOps::findClipWithCamera(*result, job.settings.selectedClipIds.front())) {
            state::editing::model::CameraEntity isolated = *hit.camera;
            isolated.enabled                             = true;
            for (auto& c : isolated.clips) {
                if (c.id == hit.clip->id) c.exportEnabled = true;
            }
            result->cameras = {std::move(isolated)};
        }
    }
    return result;
}

ControlError exportErrorToControlError(
    exporting::ExportError error,
    std::string            reason,
    std::string_view       nextAction = "export.status"
) {
    std::string_view code = kNotReady;
    switch (error) {
    case exporting::ExportError::InvalidSettings:
    case exporting::ExportError::InvalidTimeline:
    case exporting::ExportError::InvalidOutputPath:
    case exporting::ExportError::OutputExists:
        code = kInvalidParams;
        break;
    default:
        code = kNotReady;
        break;
    }
    return ControlError{
        .code          = std::string(code),
        .reason        = reason.empty() ? "Export failed to start." : std::move(reason),
        .valid_options = {},
        .next_action   = std::string(nextAction),
    };
}

std::optional<state::editing::model::EditorStateExt> prepareExportJob(
    exporting::ExportSession&                    session,
    state::editing::model::EditorStateExt const& project,
    QueuedExportJob const&                       job,
    ControlError*                                outError = nullptr
) {
    auto jobProject = resolveExportJobProject(project, job);
    if (!jobProject) {
        std::string const reason = "The selected scene no longer exists";
        session.failExport(exporting::ExportError::InvalidTimeline, reason);
        if (outError) *outError = exportErrorToControlError(exporting::ExportError::InvalidTimeline, reason);
        return std::nullopt;
    }
    auto compiled = exporting::ExportPlanCompiler::compile(job.settings, *jobProject);
    if (!compiled) {
        std::string const reason = compiled.message;
        session.failExport(compiled.error, std::move(compiled.message));
        if (outError) *outError = exportErrorToControlError(compiled.error, reason);
        return std::nullopt;
    }
    if (compiled.plan->settings.audio && !playback::ui::traits().supportsGameAudioCapture) {
        std::string const reason = "Game audio capture is unavailable for this export";
        session.failExport(exporting::ExportError::CaptureUnavailable, reason);
        if (outError) *outError = exportErrorToControlError(exporting::ExportError::CaptureUnavailable, reason);
        return std::nullopt;
    }
    if (!session.isExportAvailable()) {
        std::string const reason = "The offline renderer or render clock is unavailable";
        session.failExport(exporting::ExportError::CaptureUnavailable, reason);
        if (outError) *outError = exportErrorToControlError(exporting::ExportError::CaptureUnavailable, reason);
        return std::nullopt;
    }
    return jobProject;
}

} // namespace

void EditorController::publishCameraTimeline() {
    mSession.setPreviewFreezeTrack(mProject.freezeTrack);
    if (mProject.cameras.empty()) {
        keyframe::clearCameraTimeline(keyframe::CameraTimelineSource::Preview);
        return;
    }
    auto dimensionTransitionTicks = mSession.getDimensionTransitionTicks();
    // No subject sampler: the replay session follows legacy person tracks natively, like the user's follow.
    // Entity pose sampler and ray clipper still power custom third-person and Free Look-At tracks.
    auto evaluator = std::make_shared<keyframe::CameraTimelineEvaluator>(
        mProject,
        mPreviewCameraId,
        false,
        std::move(dimensionTransitionTicks),
        keyframe::SubjectViewSampler{},
        [&session = mSession](core::replay::ReplaySampleTime const& time, std::string const& subject)
            -> std::optional<keyframe::CameraRenderState> { return session.sampleEntityAnchor(time, subject); },
        [&session = mSession](state::editing::model::Vec3 const& anchor, state::editing::model::Vec3 const& target) {
            return session.clipCameraRay(anchor, target);
        },
        [&session = mSession] { return session.getEntityRenderSampleTime(); }
    );
    if (mPreviewFreeView) evaluator->forceFreeView();
    keyframe::publishCameraTimeline(keyframe::CameraTimelineSource::Preview, std::move(evaluator));
}

std::optional<state::editing::model::CameraKeyframe> EditorController::captureCameraKeyframe() const {
    auto const captured = mSession.captureClientCamera();
    if (!captured) return std::nullopt;
    auto const&                           state = *captured;
    state::editing::model::CameraKeyframe key;
    key.position = {static_cast<float>(state.x), static_cast<float>(state.y), static_cast<float>(state.z)};
    key.yaw      = state.yaw;
    key.pitch    = state.pitch;
    key.roll     = state.roll;
    key.fov      = state.fov;
    return key;
}

void EditorController::publishState(bool hudVisible) {
    bool const sessionActive = mSession.isActive();

    EditorState state;
    state.replayVisible = sessionActive && mSession.hasJoinedReplayWorld();
    // Gate only on the loading/progress screen clearing and let chunks stream in natively.
    if (!sessionActive) {
        mEditorReadyLatched = false;
    } else if (hudVisible && !mEditorReadyLatched) {
        // The replay browser can change this preference between sessions.
        mConfig.replay.disableServerResourcePacks =
            configuration::PreferencesStore(mSession.context()).loadReplayPreferences().disableServerResourcePacks;
        mEditorReadyLatched = true;
    }
    auto const previousState      = mContext.snapshot();
    state.editorVisible           = mEditorReadyLatched;
    state.hudVisible              = hudVisible;
    state.editorUiHidden          = sessionActive && previousState.editorUiHidden;
    state.paused                  = mSession.isPaused();
    state.seekPending             = mSession.isSeekPending();
    state.followingRecordedPlayer = mSession.isFollowingRecordedPlayer();
    state.followThirdPerson       = mSession.isFollowThirdPerson();
    state.allowFreeCamThirdPerson = previousState.allowFreeCamThirdPerson;
    state.replaySubjectChoice     = mSession.userReplaySubjectChoice();
    auto const replayPlayers      = mSession.replayPlayers();
    state.replayPlayers.reserve(replayPlayers.size());
    for (auto const& player : replayPlayers) {
        state.replayPlayers.push_back(
            ReplayPlayerView{
                .uuid      = player.uuid,
                .name      = player.name,
                .recorder  = player.recorder,
                .present   = player.present,
                .sneaking  = player.sneaking,
                .blocking  = player.blocking,
                .usingItem = player.usingItem,
                .onFire    = player.onFire,
                .sleeping  = player.sleeping,
            }
        );
    }
    auto const replayEntities = mSession.replayEntities();
    auto const sampleTime     = mSession.getEntityRenderSampleTime();
    state.replayEntities.reserve(replayEntities.size());
    state.viewportEntities.reserve(replayEntities.size());
    for (auto const& entity : replayEntities) {
        if (!entity.player)
            state.replayEntities.push_back({entity.choice, entity.label, entity.distance, entity.mob, entity.filter});
        float vx = entity.x;
        float vy = entity.y;
        float vz = entity.z;
        if (sampleTime) {
            if (auto const eye = mSession.sampleEntityAnchor(*sampleTime, entity.choice)) {
                bool sleeping = false;
                if (entity.player) {
                    for (auto const& pv : state.replayPlayers) {
                        bool const match = (pv.recorder && entity.recorder)
                                        || (!pv.recorder && !entity.recorder && entity.choice == pv.uuid);
                        if (match) {
                            sleeping = pv.sleeping;
                            break;
                        }
                    }
                }
                // Sleeping anchors come from the low bed camera rather than standing eye height.
                constexpr float kPlayerSleepingEyeHeight = 0.2f;
                float const     eyeHeight =
                    entity.player ? std::min(sleeping ? kPlayerSleepingEyeHeight : 1.62f, entity.height)
                                  : entity.height * 0.85f;
                vx = eye->x;
                vy = eye->y - eyeHeight;
                vz = eye->z;
            }
        }
        state.viewportEntities.push_back({
            entity.choice,
            entity.label,
            vx,
            vy,
            vz,
            entity.height,
            entity.distance,
            entity.recorder,
            entity.player,
            entity.mob,
            entity.filter,
        });
    }
    for (auto& pv : state.replayPlayers) {
        for (auto const& ve : state.viewportEntities) {
            if (!ve.player) continue;
            bool const match = (pv.recorder && ve.recorder) || (!pv.recorder && !ve.recorder && ve.choice == pv.uuid);
            if (match) {
                pv.x = ve.x;
                pv.y = ve.y;
                pv.z = ve.z;
                break;
            }
        }
    }
    if (state.replaySubjectChoice != mCachedSubjectChoice) {
        mCachedSubjectChoice.clear();
        mCachedSubjectLabel.clear();
    }
    auto const liveSubjectLabel = [&]() -> std::string {
        for (auto const& entity : state.replayEntities) {
            if (entity.choice == state.replaySubjectChoice && !entity.label.empty()) return entity.label;
        }
        for (auto const& entity : state.viewportEntities) {
            if (entity.choice == state.replaySubjectChoice && !entity.label.empty()) return entity.label;
        }
        for (auto const& player : state.replayPlayers) {
            if (player.uuid == state.replaySubjectChoice && !player.name.empty() && player.name != player.uuid) {
                return player.name;
            }
        }
        return {};
    }();
    if (!liveSubjectLabel.empty()) {
        mCachedSubjectChoice = state.replaySubjectChoice;
        mCachedSubjectLabel  = liveSubjectLabel;
    }
    state.replaySubjectLabel = mCachedSubjectChoice == state.replaySubjectChoice ? mCachedSubjectLabel : std::string{};
    state.playbackSpeed      = mSession.getPlaybackSpeed();
    state.currentTick        = std::max(0, mSession.getCurrentTick());
    state.totalTicks         = std::max(0, mSession.getTotalTicks());
    if (state.editorVisible != mEditorVisibleLogged) {
        mEditorVisibleLogged = state.editorVisible;
        playback::log::debug(
            mSession.context(),
            "Replay editor {} (joined={}, worldReady={}, hud={}, totalTicks={})",
            state.editorVisible ? "shown" : "hidden",
            mSession.hasJoinedReplayWorld(),
            mSession.isReplayWorldReady(),
            hudVisible,
            state.totalTicks
        );
    }
    if (!sessionActive && !mSession.hasPendingReload()) {
        mActiveReplayPath.clear();
        mSession.clearEntityVisibility();
        mSession.invalidateBlockOverrides();
        mPushedBlockOverrides.reset();
    } else if (sessionActive && mActiveReplayPath.empty()) {
        auto const replayFilePath = mSession.getReplayFilePath();
        if (!replayFilePath.empty()) {
            mActiveReplayPath = replayPreferenceKey(replayFilePath);
        }
    }
    ensureProject(state.totalTicks, mActiveReplayPath);
    drainPendingBlockOverrides();
    if (!mActiveReplayPath.empty() && state.totalTicks == 0) state.totalTicks = mProject.totalTicks;
    mProject.currentTick                        = state.currentTick;
    mProject.playing                            = !state.paused;
    mProject.playbackSpeed                      = state.playbackSpeed;
    state.replayHasServerResourcePacks          = mSession.replayHasServerResourcePacks();
    state.loadedWithServerResourcePacksDisabled = mSession.loadedWithServerResourcePacksDisabled();
    state.serverResourcePackStatus              = mSession.serverResourcePackStatus();
    state.disableServerResourcePacks            = mConfig.replay.disableServerResourcePacks;
    if (sessionActive) {
        state.recordedGameVersion = mSession.recordedGameVersion();
        state.compatibilityReport = mSession.compatibilityReport();
    }
    auto const currentExportStatus = mExport.exportStatus();
    if (!exporting::isExportActive(currentExportStatus.state)) {
        mSession.setSolidSky(
            sessionActive && mSession.hasJoinedReplayWorld()
                && mProject.skyMode == state::editing::model::SkyMode::Solid,
            static_cast<uint32_t>(mProject.skyColor)
        );
    }
    if (sessionActive && mSession.hasJoinedReplayWorld() && !exporting::isExportActive(currentExportStatus.state)) {
        auto const   entitySampleTime = mSession.getEntityRenderSampleTime();
        double const sampleTick =
            entitySampleTime ? static_cast<double>(entitySampleTime->value()) : static_cast<double>(state.currentTick);
        mSession.setTimeOfDayOverride(keyframe::resolveEffectiveTimeOfDay(mProject, sampleTick));
        mSession.setWeatherOverride(
            static_cast<core::replay::ReplayWeatherMode>(
                static_cast<uint8_t>(keyframe::resolveEffectiveWeather(mProject, sampleTick))
            )
        );
        mSession.enforceReplayWorldTime();
        mSession.applyEntityVisibility(mProject.visibility, mSession.entityBindingRevision());
        if (mProject.blockOverrides.isDefault()) {
            if (mPushedBlockOverrides.has_value()) {
                mSession.invalidateBlockOverrides();
                mPushedBlockOverrides.reset();
            }
        } else if (mPushedBlockOverrides != mProject.blockOverrides) {
            mSession.applyBlockOverrides(mProject.blockOverrides);
            mPushedBlockOverrides = mProject.blockOverrides;
        }
    } else {
        // Exports apply their own scene's visibility, and a reload may renumber actors: resolve again afterwards.
        mSession.invalidateEntityVisibility();
        mSession.invalidateBlockOverrides();
        mPushedBlockOverrides.reset();
    }
    state.project        = std::make_shared<state::editing::model::EditorStateExt>(mProject);
    state.cameraTimeline = keyframe::currentCameraTimeline(keyframe::CameraTimelineSource::Preview);
    state.activeCameraId =
        keyframe::resolveActiveCameraId(state.followingRecordedPlayer, state.cameraTimeline.get(), state.currentTick);
    state.selectedCameraId = mPreviewCameraId.value_or(std::string{});
    if (state.cameraTimeline) {
        auto const shot = state.cameraTimeline->shotAt(state.currentTick);
        if (!state.followingRecordedPlayer || (state.paused && shot && shot.isEvaluatorDriven())) {
            // Sample on the client main thread so UI overlays never touch BlockSource or Player from the render thread.
            auto const fallbackTime = core::replay::ReplaySampleTime{std::max(0, state.currentTick), 1};
            auto const sampleTime =
                mSession.isSeekPending() ? fallbackTime : mSession.getCameraRenderSampleTime().value_or(fallbackTime);
            if (auto const sample = state.cameraTimeline->sample(sampleTime)) {
                state.sampledCameraState = sample->state;
            }
        }
    }
    state.previewFreeView               = sessionActive && mPreviewFreeView;
    state.timelinePreviewActive         = mSession.timelinePreviewActive();
    state.canUndo                       = mCommandStack.canUndo();
    state.canRedo                       = mCommandStack.canRedo();
    state.undoCount                     = mCommandStack.undoCount();
    state.redoCount                     = mCommandStack.redoCount();
    state.undoLabel                     = mCommandStack.undoLabel();
    state.redoLabel                     = mCommandStack.redoLabel();
    state.undoHistory                   = mCommandStack.recentUndoLabels(20);
    state.redoHistory                   = mCommandStack.recentRedoLabels(20);
    state.historyEvent                  = mLastHistoryEvent;
    state.persistence.dirty             = state.editorVisible && isProjectDirty();
    state.persistence.projectFile       = pathToUtf8(mProjectFile.filename());
    state.persistence.error             = mProjectError;
    state.persistence.savedAt           = mLastSavedAt;
    state.persistence.autosaveInSeconds = -1;
    if (state.persistence.dirty && !mAutosaveBlocked && !mProjectFile.empty()) {
        auto const left = kAutosaveInterval - (std::chrono::steady_clock::now() - mLastAutosave);
        state.persistence.autosaveInSeconds =
            std::max(0, static_cast<int>(std::chrono::ceil<std::chrono::seconds>(left).count()));
    }
    static_cast<core::replay::ReplaySessionCapabilities&>(state.capabilities) = mSession.capabilities();
    state.capabilities.cameraEditing                                          = state.editorVisible;
    state.capabilities.videoEditing                                           = state.editorVisible;
    state.capabilities.videoExport = state.editorVisible && mExport.isExportAvailable();
    state.capabilities.ffmpegVideoExport =
        state.capabilities.videoExport && playback::ui::traits().supportsVideoEncoding
        && mExport.isExportFormatAvailable(exporting::ExportFormat::Mp4Video);
    state.exportStatus = currentExportStatus;
    if (!mPendingExportBatch.empty() && state.exportStatus.state == exporting::ExportState::Completed) {
        state.exportStatus.state = exporting::ExportState::Preparing;
    }
    if (mExportBatchTotal > 1) {
        state.exportStatus.batchIndex = mExportBatchIndex;
        state.exportStatus.batchTotal = mExportBatchTotal;
        state.exportStatus.batchLabel = mExportBatchLabel;
    }
    state.browser.visible       = mBrowserVisible;
    state.browser.operation     = mBrowserOperation;
    state.browser.error         = mBrowserError;
    state.browser.snapshot      = mBrowserSnapshot;
    state.activeReplayWorldName = activeReplayWorldName();
    mContext.publish(std::move(state));
}

void EditorController::clearExportBatch() {
    mPendingExportBatch.clear();
    mExportBatchIndex = 0;
    mExportBatchTotal = 0;
    mExportBatchLabel.clear();
}

std::optional<ControlError> EditorController::startExportBatch(std::vector<QueuedExportJob> jobs, bool hudVisible) {
    if (mExport.isExportActive()) {
        return ControlError{
            .code          = std::string(kExportActive),
            .reason        = "Cannot start export batch while another export is active.",
            .valid_options = {"cancel_export", "pause_export", "resume_export", "stop_replay"},
            .next_action   = "export.status",
        };
    }
    clearExportBatch();
    mPreExportTick.reset();
    mResumePlaybackAfterSeek = false;
    if (jobs.empty()) {
        return ControlError{
            .code          = std::string(kInvalidParams),
            .reason        = "Export batch contains no jobs.",
            .valid_options = {},
            .next_action   = "control.snapshot",
        };
    }

    state::editing::ClipOps::syncActiveSceneFromWorking(mProject);

    // Preflight pending jobs first so the first job's capability check is current when it starts.
    ControlError preflightError;
    for (size_t i = 1; i < jobs.size(); ++i) {
        if (!prepareExportJob(mExport, mProject, jobs[i], &preflightError)) {
            publishState(hudVisible);
            return preflightError;
        }
    }
    auto firstProject = prepareExportJob(mExport, mProject, jobs.front(), &preflightError);
    if (!firstProject) {
        publishState(hudVisible);
        return preflightError;
    }

    mExportBatchTotal = static_cast<uint32_t>(jobs.size());
    mExportBatchIndex = 1;
    mExportBatchLabel = jobs.front().label;
    for (size_t i = 1; i < jobs.size(); ++i) mPendingExportBatch.push_back(std::move(jobs[i]));

    int const  preExportTick  = std::max(0, mSession.getCurrentTick());
    auto const cameraFallback = (jobs.front().sceneId.empty() || jobs.front().sceneId == mProject.activeSceneId)
                                  ? mPreviewCameraId
                                  : std::nullopt;
    if (!mExport.startExport(std::move(jobs.front().settings), *firstProject, cameraFallback)) {
        auto const status = mExport.exportStatus();
        clearExportBatch();
        mPreExportTick.reset();
        publishState(hudVisible);
        return exportErrorToControlError(
            status.error,
            status.message.empty() ? "Failed to start export." : status.message,
            "export.status"
        );
    }
    mPreExportTick = preExportTick;
    publishState(hudVisible);
    return std::nullopt;
}

void EditorController::advanceExportBatchIfNeeded() {
    if (mPendingExportBatch.empty() || mExport.isExportActive()) return;
    auto const status = mExport.exportStatus();
    if (exporting::isExportActive(status.state)) return;
    if (status.state != exporting::ExportState::Completed) {
        clearExportBatch();
        return;
    }

    auto nextJob = std::move(mPendingExportBatch.front());
    mPendingExportBatch.pop_front();
    ++mExportBatchIndex;
    mExportBatchLabel = nextJob.label;

    mExport.resetExport();
    auto jobProject = prepareExportJob(mExport, mProject, nextJob);
    if (!jobProject) {
        clearExportBatch();
        return;
    }
    auto const cameraFallback =
        (nextJob.sceneId.empty() || nextJob.sceneId == mProject.activeSceneId) ? mPreviewCameraId : std::nullopt;
    if (!mExport.startExport(std::move(nextJob.settings), *jobProject, cameraFallback)) {
        clearExportBatch();
    }
}

} // namespace playback::state
