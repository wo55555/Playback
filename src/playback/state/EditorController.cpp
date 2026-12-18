#include "EditorController.h"

#include "playback/configuration/PreferencesStore.h"
#include "playback/core/i18n/I18n.h"
#include "playback/core/replay/ReplaySampleTime.h"
#include "playback/core/replay/ReplayTypes.h"
#include "playback/core/replay/ReplayWeatherMode.h"
#include "playback/core/replay/Replayer.h"
#include "playback/utils/PathUtf8.h"
#include "playback/exporting/EncoderCatalog.h"
#include "playback/exporting/ExportPlanCompiler.h"
#include "playback/exporting/ExportSession.h"
#include "playback/io/ReplayLibrary.h"
#include "playback/keyframe/CameraFollowMath.h"
#include "playback/keyframe/CameraTimelineEvaluator.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/keyframe/FreezeTimelineEvaluator.h"
#include "playback/keyframe/SpeedTimelineEvaluator.h"
#include "playback/keyframe/TimeOfDayTimelineEvaluator.h"
#include "playback/keyframe/TimelapseTimelineEvaluator.h"
#include "playback/keyframe/WeatherTimelineEvaluator.h"
#include "playback/state/editing/CameraBindingOps.h"
#include "playback/state/editing/ClipOps.h"
#include "playback/state/editing/ProjectStore.h"
#include "playback/state/editing/commands/CameraCommands.h"
#include "playback/state/editing/commands/CommandFactory.h"
#include "playback/ui/HostUi.h"
#include "playback/utils/Log.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <system_error>
#include <unordered_map>
#include <utility>

namespace playback::state {

namespace {

ReplayBrowserEntry makeBrowserEntry(io::ReplaySummary summary) {
    ReplayBrowserEntry entry;
    entry.path              = std::move(summary.path);
    entry.replayId          = std::move(summary.replayId);
    entry.replayName        = std::move(summary.replayName);
    entry.worldName         = std::move(summary.worldName);
    entry.gameVersion       = std::move(summary.gameVersion);
    entry.protocolVersion   = summary.protocolVersion;
    entry.compatibilityMode = summary.compatibilityMode;
    entry.durationTicks     = summary.durationTicks;
    entry.totalTicks        = summary.totalTicks;
    entry.fileSize          = summary.fileSize;
    entry.lastModified      = summary.lastModified;
    entry.canOpen           = summary.canOpen;
    entry.problem           = std::move(summary.problem);
    return entry;
}

std::string replayPreferenceKey(std::filesystem::path const& path) {
    auto const utf8Path = path.lexically_normal().generic_u8string();
    return {reinterpret_cast<char const*>(utf8Path.data()), utf8Path.size()};
}

using core::util::pathToUtf8;

std::optional<ReplayFileIdentity> replayFileIdentity(std::filesystem::path const& path) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) return std::nullopt;
    auto const size = std::filesystem::file_size(path, ec);
    if (ec) return std::nullopt;
    auto const modified = std::filesystem::last_write_time(path, ec);
    if (ec) return std::nullopt;
    return ReplayFileIdentity{size, modified};
}

// Browser actions must never resolve a stale filename to a different archive by stem or extension.
std::optional<io::ReplaySummary> browserReplay(ReplayBrowserEntry const* entry, std::string& error) {
    if (!entry || replayFileIdentity(entry->path) != ReplayFileIdentity{entry->fileSize, entry->lastModified}) {
        error = "The selected replay changed or is unavailable. Refresh the replay list and select it again.";
        return std::nullopt;
    }
    return io::ReplaySummary{
        .path              = entry->path,
        .replayId          = pathToUtf8(entry->path.filename()),
        .replayName        = entry->replayName,
        .worldName         = entry->worldName,
        .gameVersion       = entry->gameVersion,
        .protocolVersion   = entry->protocolVersion,
        .compatibilityMode = entry->compatibilityMode,
        .durationTicks     = entry->durationTicks,
        .totalTicks        = entry->totalTicks,
        .fileSize          = entry->fileSize,
        .lastModified      = entry->lastModified,
        .canOpen           = entry->canOpen,
        .problem           = entry->problem,
    };
}

// Mirror ReplayLibrary::renameReplay's filename policy before checking detached project reservations.
std::filesystem::path renameDestination(std::filesystem::path const& source, std::string_view input) {
    auto const first = input.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) return {};
    std::string name(input.substr(first, input.find_last_not_of(" \t\r\n") - first + 1));
    std::erase_if(name, [](char c) { return std::string_view("/\\:*?\"<>|").find(c) != std::string_view::npos; });
    name.erase(name.find_last_not_of(". ") + 1);
    if (name.empty()) return {};
    return source.parent_path() / core::util::utf8ToPath(name + ".playback");
}

constexpr auto kAutosaveInterval = std::chrono::seconds(30);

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

std::optional<state::editing::model::EditorStateExt> prepareExportJob(
    exporting::ExportSession&                    session,
    state::editing::model::EditorStateExt const& project,
    QueuedExportJob const&                       job
) {
    auto jobProject = resolveExportJobProject(project, job);
    if (!jobProject) {
        session.failExport(exporting::ExportError::InvalidTimeline, "The selected scene no longer exists");
        return std::nullopt;
    }
    auto compiled = exporting::ExportPlanCompiler::compile(job.settings, *jobProject);
    if (!compiled) {
        session.failExport(compiled.error, std::move(compiled.message));
        return std::nullopt;
    }
    if (compiled.plan->settings.audio && !playback::ui::traits().supportsGameAudioCapture) {
        session.failExport(
            exporting::ExportError::CaptureUnavailable,
            "Game audio capture is unavailable for this export"
        );
        return std::nullopt;
    }
    if (!session.isExportAvailable()) {
        session.failExport(
            exporting::ExportError::CaptureUnavailable,
            "The offline renderer or render clock is unavailable"
        );
        return std::nullopt;
    }
    return jobProject;
}

void applyCurrentThirdPersonOrbit(state::editing::model::CameraKeyframe& key, core::replay::Replayer const& session) {
    auto const orbit              = session.thirdPersonOrbitSnapshot();
    key.mode                      = state::editing::model::CameraKeyframeMode::ThirdPerson;
    key.subject                   = session.userReplaySubjectChoice();
    key.thirdPersonCustom         = true;
    key.thirdPersonFollowRotation = false;
    key.thirdPersonCollideBlocks  = true;
    key.thirdPersonOffset         = {orbit.offset.x, orbit.offset.y, orbit.offset.z};
    key.thirdPersonDistance       = orbit.distance;
    key.thirdPersonYaw            = orbit.yaw;
    key.thirdPersonPitch          = orbit.pitch;
    key.thirdPersonRoll           = 0.0f;
    key.thirdPersonFov            = orbit.fov;
}

} // namespace

EditorController::EditorController(
    EditorContext&            context,
    core::replay::Replayer&   session,
    exporting::ExportSession& exportSession
)
: mContext(context),
  mSession(session),
  mExport(exportSession),
  mBrowserSnapshot(std::make_shared<ReplayBrowserSnapshot>()) {}

EditorController::~EditorController() = default;

void EditorController::openBrowser() { mContext.submit({EditorActionType::OpenReplayBrowser}); }

void EditorController::closeBrowser() { mContext.submit({EditorActionType::CloseReplayBrowser}); }

void EditorController::toggleBrowser() {
    mContext.submit(
        {mContext.snapshot().browser.visible ? EditorActionType::CloseReplayBrowser
                                             : EditorActionType::OpenReplayBrowser}
    );
}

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
            -> std::optional<keyframe::CameraRenderState> {
            // Entity pose history spans [appliedTick - 1, appliedTick], matching ScopedReplayEntityPose.
            auto const entityTime = session.getEntityRenderSampleTime().value_or(time);
            return session.sampleEntityAnchor(entityTime, subject);
        },
        [&session = mSession](state::editing::model::Vec3 const& anchor, state::editing::model::Vec3 const& target) {
            return session.clipCameraRay(anchor, target);
        }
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

void EditorController::reset() {
    flushProjectOnClose();
    clearExportBatch();
    mExport.resetExport();
    mBrowserVisible   = false;
    mBrowserOperation = ReplayBrowserOperation::None;
    mBrowserError.clear();
    mBrowserSnapshot = std::make_shared<ReplayBrowserSnapshot>();
    mProject         = {};
    mPreviewCameraId.reset();
    mPreviewFreeView = false;
    mPreExportTick.reset();
    mSession.setPreviewFreezeTrack({});
    mSession.clearEntityVisibility();
    mSession.setPreviewClipMuted(false);
    mSession.stopExternalAudioPreview();
    keyframe::clearCameraTimeline(keyframe::CameraTimelineSource::Preview);
    mCommandStack.clear();
    mCommandStack.markSaved();
    mActiveReplayPath.clear();
    mProjectReplayIdentity.reset();
    mProjectFile.clear();
    mProjectError       = mPendingUnsavedProject ? mPendingUnsavedProject->error : std::string{};
    mRestoredUnsaved    = false;
    mAutosaveBlocked    = false;
    mLastHistoryEvent   = {};
    mEditorReadyLatched = false;
    mCachedSubjectChoice.clear();
    mCachedSubjectLabel.clear();
    mResumePlaybackAfterSeek        = false;
    mProjectTotalTicks              = -1;
}

void EditorController::ensureProject(int totalTicks, std::string_view replayPath) {
    totalTicks = std::max(0, totalTicks);
    if (mProjectTotalTicks == totalTicks && mProject.projectPath == replayPath) return;

    // Metadata settles a few frames in; growing the timeline must not discard the loaded project.
    if (mProject.projectPath == replayPath && !replayPath.empty()) {
        // Reload temporarily loses metadata. A false zero-to-positive transition would recreate deleted clips.
        if (totalTicks == 0 && mProject.totalTicks > 0) return;
        int const previousTotalTicks = mProject.totalTicks;
        mProject.totalTicks          = totalTicks;
        mProjectTotalTicks           = totalTicks;
        state::editing::ClipOps::ensureDefaultScene(mProject);
        state::editing::ClipOps::syncTotalTicks(mProject, previousTotalTicks);
        publishCameraTimeline();
        return;
    }

    // A direct replay switch can bypass the inactive session frame.
    flushProjectOnClose();
    mProject             = {};
    mProject.projectPath = std::string(replayPath);
    mProject.totalTicks  = totalTicks;
    state::editing::CameraBindingOps::addFreeCamera(mProject, {});
    state::editing::ClipOps::ensureDefaultScene(mProject);
    mCommandStack.clear();
    mLastHistoryEvent = {};
    mPreviewCameraId.reset();
    mProjectTotalTicks = totalTicks;
    loadProjectForReplay(replayPath);
    mCommandStack.markSaved();
    mLastAutosave = std::chrono::steady_clock::now();
    publishCameraTimeline();
}

void EditorController::loadProjectForReplay(std::string_view replayPath) {
    mProjectFile.clear();
    mProjectReplayIdentity.reset();
    mProjectError.clear();
    mAutosaveBlocked = false;
    mRestoredUnsaved = false;
    if (replayPath.empty()) {
        if (mPendingUnsavedProject) mProjectError = mPendingUnsavedProject->error;
        return;
    }

    // Capture at attach time, before a failed save or an external replacement can change the pathname's owner.
    mProjectReplayIdentity = replayFileIdentity(core::util::utf8ToPath(replayPath));
    auto const canRestore  = [&](PendingUnsavedProject const& pending) {
        return mProjectReplayIdentity && pending.matches(replayPath, mProjectReplayIdentity);
    };
    // Several replays may have been closed while the projects directory was unavailable.
    if (mPendingUnsavedProject && !canRestore(*mPendingUnsavedProject)) {
        for (auto& earlier : mEarlierUnsavedProjects) {
            if (!canRestore(earlier)) continue;
            std::swap(earlier, *mPendingUnsavedProject);
            break;
        }
    }
    if (mPendingUnsavedProject && canRestore(*mPendingUnsavedProject)) {
        auto& pending    = *mPendingUnsavedProject;
        mProject         = std::move(pending.state);
        mProjectFile     = std::move(pending.projectFile);
        mProjectError    = std::move(pending.error);
        mAutosaveBlocked = pending.autosaveBlocked;
        mRestoredUnsaved = true;
        discardPendingProject(replayPath, mProjectReplayIdentity);
        // Metadata can still be zero on the first frame. Never clamp a recovered timeline to zero.
        if (mProjectTotalTicks > 0 && mProjectTotalTicks != mProject.totalTicks) {
            int const previousTotalTicks = mProject.totalTicks;
            mProject.totalTicks          = mProjectTotalTicks;
            state::editing::ClipOps::syncTotalTicks(mProject, previousTotalTicks);
        }
        return;
    }

    mProjectFile      = state::editing::ProjectStore::defaultProjectPath(replayPath);
    auto const source = state::editing::ProjectStore::projectPathForLoad(replayPath);
    if (source.empty()) return;
    state::editing::model::EditorStateExt loaded;
    if (!state::editing::ProjectStore::load(source, loaded, mProjectError)) {
        mAutosaveBlocked = true;
        playback::log::warn(
            mSession.context(),
            "Unable to load editor project {}: {}",
            pathToUtf8(source),
            mProjectError
        );
        return;
    }
    playback::log::debug(mSession.context(), "Loaded editor project {}", pathToUtf8(source));

    // The replay on disk is authoritative for length; a stale project must not shrink the timeline.
    int const loadedTotalTicks = loaded.totalTicks;
    loaded.projectPath         = mProject.projectPath;
    if (mProject.totalTicks > 0) loaded.totalTicks = mProject.totalTicks;
    state::editing::ClipOps::ensureDefaultScene(loaded);
    state::editing::ClipOps::syncTotalTicks(loaded, loadedTotalTicks);
    mProject = std::move(loaded);
}

bool EditorController::saveProject(std::filesystem::path const& path) {
    if (mProject.projectPath.empty() && mPendingUnsavedProject) return retryPendingProject(path);

    state::editing::ClipOps::syncActiveSceneFromWorking(mProject);
    if (!mProject.projectPath.empty()
        && (!mProjectReplayIdentity
            || replayFileIdentity(core::util::utf8ToPath(mProject.projectPath)) != mProjectReplayIdentity)) {
        mProjectError = "The replay changed or is unavailable. Restore the original replay before saving its edits.";
        return false;
    }
    std::string error;
    if (!state::editing::ProjectStore::save(mProject, path, error)) {
        mProjectError = error;
        playback::log::error(mSession.context(), "Unable to save editor project {}: {}", pathToUtf8(path), error);
        return false;
    }
    mProjectFile     = path;
    mAutosaveBlocked = false;
    mRestoredUnsaved = false;
    discardPendingProject(mProject.projectPath, mProjectReplayIdentity);
    mProjectError.clear();
    mCommandStack.markSaved();
    mLastAutosave = std::chrono::steady_clock::now();
    mLastSavedAt  = std::chrono::system_clock::now();
    playback::log::debug(mSession.context(), "Saved editor project {}", pathToUtf8(path));
    return true;
}

void EditorController::autosaveIfDue() {
    if (mAutosaveBlocked || mProjectFile.empty() || !isProjectDirty()) return;
    if (mExport.isExportActive()) return;

    auto const now = std::chrono::steady_clock::now();
    if (now - mLastAutosave < kAutosaveInterval) return;
    mLastAutosave = now;
    (void)saveProject(mProjectFile);
}

void EditorController::discardPendingProject(
    std::string_view                         replayPath,
    std::optional<ReplayFileIdentity> const& identity
) {
    if (!mPendingUnsavedProject || !mPendingUnsavedProject->matches(replayPath, identity)) return;
    mPendingUnsavedProject.reset();
    if (!mEarlierUnsavedProjects.empty()) {
        mPendingUnsavedProject = std::move(mEarlierUnsavedProjects.back());
        mEarlierUnsavedProjects.pop_back();
    }
}

bool EditorController::hasUnsavedProjectFor(std::filesystem::path const& replayPath) const {
    if (replayPath.empty() || (!isProjectDirty() && !mPendingUnsavedProject)) return false;
    auto const key     = replayPreferenceKey(replayPath);
    auto const project = state::editing::ProjectStore::defaultProjectPath(key);
    auto const source  = state::editing::ProjectStore::projectPathForLoad(key);
    auto const matches = [&](std::string const& path, std::filesystem::path const& file) {
        auto const reserved = state::editing::ProjectStore::defaultProjectPath(path);
        if (path == key || file.lexically_normal() == project || reserved == project) return true;
        if (!source.empty() && (file.lexically_normal() == source || reserved == source)) return true;
        std::error_code ec;
        return std::filesystem::equivalent(core::util::utf8ToPath(path), replayPath, ec)
            || std::filesystem::equivalent(file, project, ec);
    };
    if (isProjectDirty() && matches(mProject.projectPath, mProjectFile)) return true;
    auto const pendingMatches = [&](PendingUnsavedProject const& pending) {
        return matches(pending.projectPath, pending.projectFile);
    };
    return (mPendingUnsavedProject && pendingMatches(*mPendingUnsavedProject))
        || std::ranges::any_of(mEarlierUnsavedProjects, pendingMatches);
}

bool EditorController::retryPendingProject(std::filesystem::path const& path) {
    // Retry after the session has already detached; never save the empty editor state.
    auto const& pending = *mPendingUnsavedProject;
    if (!pending.identity || replayFileIdentity(core::util::utf8ToPath(pending.projectPath)) != pending.identity) {
        mProjectError = pending.error + "; the replay changed or is unavailable. Restore the original before retrying.";
        return false;
    }
    if (pending.autosaveBlocked) {
        mProjectError = pending.error + "; reopen the replay and save explicitly to replace the project";
        return false;
    }
    auto const& target = path.empty() ? pending.projectFile : path;
    std::string error;
    if (!state::editing::ProjectStore::save(pending.state, target, error)) {
        mProjectError = pending.error + "; retry failed: " + error;
        return false;
    }
    discardPendingProject(pending.projectPath, pending.identity);
    mProjectError = mPendingUnsavedProject ? mPendingUnsavedProject->error : std::string{};
    return true;
}

void EditorController::flushProject() {
    if (mProject.projectPath.empty() && mPendingUnsavedProject) {
        retryPendingProject({});
    } else {
        flushProjectOnClose();
    }
}

bool EditorController::flushProjectOnClose() {
    if (!isProjectDirty()) {
        // Undo after a failed standalone flush may have returned to the saved state.
        discardPendingProject(mProject.projectPath, mProjectReplayIdentity);
        return true;
    }
    if (mAutosaveBlocked) {
        // Keep the unreadable primary intact and serialize the latest edits only into recovery.
        state::editing::ClipOps::syncActiveSceneFromWorking(mProject);
    } else if (saveProject(mProjectFile)) {
        return true;
    }

    std::string error;
    auto const  recovery = state::editing::ProjectStore::saveRecovery(mProject, error);
    mProjectError += recovery.empty() ? "; recovery failed: " + error : "; recovery saved to " + pathToUtf8(recovery);
    playback::log::error(mSession.context(), "Editor project close failed: {}", mProjectError);
    if (mPendingUnsavedProject && !mPendingUnsavedProject->matches(mProject.projectPath, mProjectReplayIdentity)) {
        mEarlierUnsavedProjects.push_back(std::move(*mPendingUnsavedProject));
    }
    mPendingUnsavedProject = PendingUnsavedProject{
        mProject.projectPath,
        mProjectReplayIdentity,
        mProjectFile,
        mProject,
        mProjectError,
        mAutosaveBlocked
    };
    return false;
}

void EditorController::applyEditorAction(EditorAction const& action) {
    using namespace state::editing::command;

    std::string const previousSceneId = mProject.activeSceneId;
    state::editing::ClipOps::syncActiveSceneFromWorking(mProject);

    switch (action.type) {
    case EditorActionType::UndoEditorEdit: {
        size_t const steps = std::max<size_t>(1, action.historySteps);
        size_t       performed{};
        std::string  lastLabel;
        for (size_t i = 0; i < steps; ++i) {
            std::string stepLabel;
            if (!mCommandStack.undo(mProject, &stepLabel)) break;
            ++performed;
            lastLabel = std::move(stepLabel);
        }
        if (performed > 0) {
            ++mLastHistoryEvent.seq;
            mLastHistoryEvent.kind  = EditorHistoryEventKind::Undo;
            mLastHistoryEvent.label = std::move(lastLabel);
            mLastHistoryEvent.steps = performed;
        }
        break;
    }
    case EditorActionType::RedoEditorEdit: {
        size_t const steps = std::max<size_t>(1, action.historySteps);
        size_t       performed{};
        std::string  lastLabel;
        for (size_t i = 0; i < steps; ++i) {
            std::string stepLabel;
            if (!mCommandStack.redo(mProject, &stepLabel)) break;
            ++performed;
            lastLabel = std::move(stepLabel);
        }
        if (performed > 0) {
            ++mLastHistoryEvent.seq;
            mLastHistoryEvent.kind  = EditorHistoryEventKind::Redo;
            mLastHistoryEvent.label = std::move(lastLabel);
            mLastHistoryEvent.steps = performed;
        }
        break;
    }
    case EditorActionType::AddFreeCamera:
        mCommandStack.push(CommandFactory::createAddFreeCamera(action.name), mProject);
        break;
    case EditorActionType::AddCameraKeyframe: {
        if (action.keyframe) {
            mCommandStack.push(
                CommandFactory::createAddCameraKeyframe(action.id, action.tick, action.keyframe),
                mProject
            );
            break;
        }
        auto&                                        session     = mSession;
        int const                                    clampedTick = std::clamp(action.tick, 0, mProject.totalTicks);
        state::editing::model::CameraEntity const*   targetCam   = nullptr;
        state::editing::model::CameraKeyframe const* existingKey = nullptr;
        state::editing::model::CameraKeyframe const* prevKey     = nullptr;
        if (auto const camIt = std::ranges::find(mProject.cameras, action.id, &state::editing::model::CameraEntity::id);
            camIt != mProject.cameras.end()) {
            targetCam = &*camIt;
            if (auto const exact = camIt->keysByTick.find(clampedTick); exact != camIt->keysByTick.end()) {
                existingKey = &exact->second;
            }
            if (!camIt->keysByTick.empty()) {
                auto const upper = camIt->keysByTick.upper_bound(action.tick);
                if (upper != camIt->keysByTick.begin()) prevKey = &std::prev(upper)->second;
            }
        }

        auto const resolvePersonSubject = [&]() -> std::string {
            if (targetCam) {
                auto upper = targetCam->keysByTick.lower_bound(clampedTick);
                while (upper != targetCam->keysByTick.begin()) {
                    --upper;
                    if (upper->second.mode != state::editing::model::CameraKeyframeMode::Interpolated
                        && !upper->second.subject.empty()) {
                        return upper->second.subject;
                    }
                }
            }
            return session.userReplaySubjectChoice();
        };

        auto const buildThirdPersonOrbitKeyframe = [&]() {
            state::editing::model::CameraKeyframe key;
            if (existingKey) key = *existingKey;
            else if (auto captured = captureCameraKeyframe()) key = *captured;
            bool const preserveExistingCustom =
                existingKey && existingKey->mode == state::editing::model::CameraKeyframeMode::ThirdPerson
                && existingKey->thirdPersonCustom;
            bool const existingCollideBlocks = existingKey ? existingKey->thirdPersonCollideBlocks : true;
            applyCurrentThirdPersonOrbit(key, session);
            if (preserveExistingCustom) {
                key.thirdPersonCollideBlocks = existingCollideBlocks;
            } else if (!existingKey && prevKey
                       && prevKey->mode == state::editing::model::CameraKeyframeMode::ThirdPerson
                       && prevKey->thirdPersonCustom) {
                key.interpolationType        = prevKey->interpolationType;
                key.bezierCtrl1              = prevKey->bezierCtrl1;
                key.bezierCtrl2              = prevKey->bezierCtrl2;
                key.ignoreClipSpeed          = prevKey->ignoreClipSpeed;
                key.thirdPersonCollideBlocks = prevKey->thirdPersonCollideBlocks;
            }
            return key;
        };

        auto const requestedMode = action.value ? std::optional<state::editing::model::CameraKeyframeMode>{static_cast<
                                                      state::editing::model::CameraKeyframeMode>(action.kind)}
                                                : std::nullopt;
        if (requestedMode && *requestedMode != state::editing::model::CameraKeyframeMode::Interpolated) {
            state::editing::model::CameraKeyframe key;
            if (existingKey) key = *existingKey;
            else if (auto captured = captureCameraKeyframe()) key = *captured;
            key.mode = *requestedMode;
            if (key.subject.empty()) key.subject = resolvePersonSubject();
            mCommandStack.push(
                CommandFactory::createAddCameraKeyframe(action.id, action.tick, std::move(key)),
                mProject
            );
            break;
        }

        if (!requestedMode && session.isFollowingRecordedPlayer()) {
            if (session.isFollowThirdPerson()) {
                mCommandStack.push(
                    CommandFactory::createAddCameraKeyframe(action.id, clampedTick, buildThirdPersonOrbitKeyframe()),
                    mProject
                );
            } else {
                state::editing::model::CameraKeyframe key;
                if (existingKey) key = *existingKey;
                else if (auto captured = captureCameraKeyframe()) key = *captured;
                key.mode    = state::editing::model::CameraKeyframeMode::FirstPerson;
                key.subject = session.userReplaySubjectChoice();
                mCommandStack.push(
                    CommandFactory::createAddCameraKeyframe(action.id, clampedTick, std::move(key)),
                    mProject
                );
            }
            break;
        }

        auto const sampleTime = [&]() -> core::replay::ReplaySampleTime {
            if (auto const live = session.getEntityRenderSampleTime()) return *live;
            if (auto const live = session.getCameraRenderSampleTime()) return *live;
            return core::replay::ReplaySampleTime{std::max(0, action.tick), 1};
        }();

        if (!requestedMode && prevKey && prevKey->mode == state::editing::model::CameraKeyframeMode::ThirdPerson
            && prevKey->thirdPersonCustom) {
            state::editing::model::CameraKeyframe key;
            key.mode                      = state::editing::model::CameraKeyframeMode::ThirdPerson;
            key.thirdPersonCustom         = true;
            key.subject                   = prevKey->subject;
            key.thirdPersonFollowRotation = prevKey->thirdPersonFollowRotation;
            key.thirdPersonCollideBlocks  = prevKey->thirdPersonCollideBlocks;
            key.interpolationType         = prevKey->interpolationType;
            key.bezierCtrl1               = prevKey->bezierCtrl1;
            key.bezierCtrl2               = prevKey->bezierCtrl2;
            key.ignoreClipSpeed           = prevKey->ignoreClipSpeed;
            key.thirdPersonDistance       = prevKey->thirdPersonDistance;
            key.thirdPersonYaw            = prevKey->thirdPersonYaw;
            key.thirdPersonPitch          = prevKey->thirdPersonPitch;
            key.thirdPersonRoll           = prevKey->thirdPersonRoll;
            key.thirdPersonFov            = prevKey->thirdPersonFov;
            key.thirdPersonOffset         = prevKey->thirdPersonOffset;

            auto const freeCam    = session.captureClientCamera();
            auto const subjectEye = session.sampleEntityAnchor(sampleTime, key.subject);
            if (freeCam) {
                key.position = {
                    static_cast<float>(freeCam->x),
                    static_cast<float>(freeCam->y),
                    static_cast<float>(freeCam->z),
                };
                key.yaw   = freeCam->yaw;
                key.pitch = freeCam->pitch;
                key.roll  = freeCam->roll;
                key.fov   = freeCam->fov;
            }
            if (freeCam && subjectEye) {
                auto const params = keyframe::captureCustomThirdPersonFromFreeCamera(
                    freeCam->toRenderState(),
                    *subjectEye,
                    key.thirdPersonFollowRotation
                );
                key.thirdPersonOffset   = params.offset;
                key.thirdPersonDistance = params.distance;
                key.thirdPersonYaw      = params.yaw;
                key.thirdPersonPitch    = params.pitch;
                if (std::abs(params.roll) > 1e-3f) key.thirdPersonRoll = params.roll;
                key.thirdPersonFov = params.fov;
            }
            playback::log::debug(
                mSession.context(),
                "Captured custom third-person keyframe (camera={}, tick={})",
                action.id,
                action.tick
            );
            mCommandStack.push(
                CommandFactory::createAddCameraKeyframe(action.id, action.tick, std::move(key)),
                mProject
            );
            break;
        }

        if (auto captured = captureCameraKeyframe()) {
            playback::log::debug(
                mSession.context(),
                "Captured camera keyframe (camera={}, tick={})",
                action.id,
                action.tick
            );
            // A person track's first key views whoever the user follows; later keys keep the previous subject.
            captured->subject =
                existingKey && !existingKey->subject.empty() ? existingKey->subject : session.userReplaySubjectChoice();
            if (existingKey && existingKey->mode == state::editing::model::CameraKeyframeMode::Interpolated) {
                captured->interpolationType = existingKey->interpolationType;
                captured->bezierCtrl1       = existingKey->bezierCtrl1;
                captured->bezierCtrl2       = existingKey->bezierCtrl2;
                captured->ignoreClipSpeed   = existingKey->ignoreClipSpeed;
            }
            if (prevKey && prevKey->mode == state::editing::model::CameraKeyframeMode::Interpolated
                && prevKey->lookAtEnabled) {
                captured->lookAtEnabled = true;
                captured->lookAtTarget  = prevKey->lookAtTarget;
                captured->lookAtOffsetY = prevKey->lookAtOffsetY;
            }
            mCommandStack.push(
                CommandFactory::createAddCameraKeyframe(action.id, action.tick, std::move(captured)),
                mProject
            );
        } else {
            playback::log::debug(
                mSession.context(),
                "Camera keyframe capture unavailable (camera={}, tick={}); using defaults",
                action.id,
                action.tick
            );
            mCommandStack.push(CommandFactory::createAddCameraKeyframe(action.id, action.tick), mProject);
        }
        break;
    }
    case EditorActionType::MoveCameraKeyframe:
        mCommandStack.push(
            CommandFactory::createMoveCameraKeyframe(action.id, action.tick, action.secondaryTick),
            mProject
        );
        break;
    case EditorActionType::DeleteCameraKeyframe:
        mCommandStack.push(CommandFactory::createDeleteCameraKeyframe(action.id, action.tick), mProject);
        break;
    case EditorActionType::SetKeyframeMode:
        mCommandStack.push(
            CommandFactory::createSetCameraKeyframeMode(
                action.id,
                action.tick,
                static_cast<state::editing::model::CameraKeyframeMode>(action.kind),
                mSession.userReplaySubjectChoice()
            ),
            mProject
        );
        break;
    case EditorActionType::SetKeyframeInterpolation:
        mCommandStack.push(
            CommandFactory::createSetKeyframeInterpolation(
                action.id,
                action.tick,
                static_cast<state::editing::model::CameraInterpolationType>(action.kind)
            ),
            mProject
        );
        break;
    case EditorActionType::SetKeyframeBezierControls:
        mCommandStack.push(
            CommandFactory::createSetCameraKeyframeBezierControls(
                action.id,
                action.tick,
                action.bezierCtrl1,
                action.bezierCtrl2
            ),
            mProject
        );
        break;
    case EditorActionType::SetKeyframePosition:
        mCommandStack.push(
            CommandFactory::createSetCameraKeyframePosition(action.id, action.tick, action.position),
            mProject
        );
        break;
    case EditorActionType::SetKeyframeRotation:
        mCommandStack.push(
            CommandFactory::createSetCameraKeyframeRotation(action.id, action.tick, action.position),
            mProject
        );
        break;
    case EditorActionType::SetKeyframeFov:
        mCommandStack.push(CommandFactory::createSetCameraKeyframeFov(action.id, action.tick, action.speed), mProject);
        break;
    case EditorActionType::SetKeyframeSubject:
        mCommandStack.push(
            CommandFactory::createSetCameraKeyframeSubject(action.id, action.tick, action.secondaryId),
            mProject
        );
        break;
    case EditorActionType::SetCameraEnabled:
        mCommandStack.push(CommandFactory::createSetCameraEnabled(action.id, action.value), mProject);
        break;
    case EditorActionType::SetCameraLocked:
        mCommandStack.push(CommandFactory::createSetCameraLocked(action.id, action.value), mProject);
        break;
    case EditorActionType::SetCameraShake:
        mCommandStack.push(CommandFactory::createSetCameraShake(action.id, action.shake), mProject);
        break;
    case EditorActionType::RenameCamera:
        mCommandStack.push(CommandFactory::createRenameCamera(action.id, action.name), mProject);
        break;
    case EditorActionType::MoveCamera:
        mCommandStack.push(CommandFactory::createMoveCamera(action.id, action.kind), mProject);
        break;
    case EditorActionType::ClearCameraKeyframes:
        mCommandStack.push(CommandFactory::createClearCameraKeyframes(action.id), mProject);
        break;
    case EditorActionType::DeleteCamera:
        mCommandStack.push(CommandFactory::createDeleteCamera(action.id), mProject);
        break;
    case EditorActionType::MoveCameraKeyframes:
        mCommandStack.push(CommandFactory::createMoveCameraKeyframes(action.keyframeRefs, action.tick), mProject);
        break;
    case EditorActionType::DeleteCameraKeyframes:
        mCommandStack.push(CommandFactory::createDeleteCameraKeyframes(action.keyframeRefs), mProject);
        break;
    case EditorActionType::SetKeyframesMode:
        mCommandStack.push(
            CommandFactory::createSetKeyframesMode(
                action.keyframeRefs,
                static_cast<state::editing::model::CameraKeyframeMode>(action.kind),
                mSession.userReplaySubjectChoice()
            ),
            mProject
        );
        break;
    case EditorActionType::SetKeyframesInterpolation:
        mCommandStack.push(
            CommandFactory::createSetKeyframesInterpolation(
                action.keyframeRefs,
                static_cast<state::editing::model::CameraInterpolationType>(action.kind)
            ),
            mProject
        );
        break;
    case EditorActionType::SetKeyframesSubject:
        mCommandStack.push(
            CommandFactory::createSetKeyframesSubject(action.keyframeRefs, action.secondaryId),
            mProject
        );
        break;
    case EditorActionType::AddCameraKeyframes:
        mCommandStack.push(CommandFactory::createAddCameraKeyframes(action.keyframeRefs), mProject);
        break;
    case EditorActionType::AddMarker:
        mCommandStack.push(CommandFactory::createAddMarker(action.id, action.tick, action.name), mProject);
        break;
    case EditorActionType::DeleteMarker:
        mCommandStack.push(CommandFactory::createDeleteMarker(action.id), mProject);
        break;
    case EditorActionType::MoveMarker:
        mCommandStack.push(CommandFactory::createMoveMarker(action.id, action.tick), mProject);
        break;
    case EditorActionType::RenameMarker:
        mCommandStack.push(CommandFactory::createRenameMarker(action.id, action.name), mProject);
        break;
    case EditorActionType::SetKeyframeIgnoreClipSpeed:
        mCommandStack.push(
            CommandFactory::createSetCameraKeyframeIgnoreClipSpeed(action.id, action.tick, action.value),
            mProject
        );
        break;
    case EditorActionType::SetKeyframesIgnoreClipSpeed:
        mCommandStack.push(
            CommandFactory::createSetKeyframesIgnoreClipSpeed(action.keyframeRefs, action.value),
            mProject
        );
        break;
    case EditorActionType::SetKeyframeThirdPersonSettings: {
        if (!action.keyframe) break;
        auto settings = *action.keyframe;
        if (auto const camIt = std::ranges::find(mProject.cameras, action.id, &state::editing::model::CameraEntity::id);
            camIt != mProject.cameras.end()) {
            if (auto const keyIt = camIt->keysByTick.find(std::clamp(action.tick, 0, mProject.totalTicks));
                keyIt != camIt->keysByTick.end()) {
                auto const& existing = keyIt->second;
                if (existing.mode == state::editing::model::CameraKeyframeMode::ThirdPerson
                    && existing.thirdPersonCustom && settings.thirdPersonCustom
                    && settings.thirdPersonFollowRotation != existing.thirdPersonFollowRotation) {
                    bool const onlyFollowRotationToggled = settings.thirdPersonDistance == existing.thirdPersonDistance
                                                        && settings.thirdPersonYaw == existing.thirdPersonYaw
                                                        && settings.thirdPersonPitch == existing.thirdPersonPitch
                                                        && settings.thirdPersonRoll == existing.thirdPersonRoll
                                                        && settings.thirdPersonFov == existing.thirdPersonFov
                                                        && settings.thirdPersonOffset.x == existing.thirdPersonOffset.x
                                                        && settings.thirdPersonOffset.y == existing.thirdPersonOffset.y
                                                        && settings.thirdPersonOffset.z == existing.thirdPersonOffset.z;
                    if (action.value || onlyFollowRotationToggled) {
                        auto const sampleTime =
                            mSession.getEntityRenderSampleTime().value_or(mSession.getCameraRenderSampleTime().value_or(
                                core::replay::ReplaySampleTime{std::max(0, action.tick), 1}
                            ));
                        if (auto const subjectEye = mSession.sampleEntityAnchor(sampleTime, existing.subject)) {
                            auto const converted = keyframe::convertThirdPersonFollowRotation(
                                *subjectEye,
                                existing.thirdPersonOffset,
                                existing.thirdPersonYaw,
                                existing.thirdPersonPitch,
                                existing.thirdPersonFollowRotation,
                                settings.thirdPersonFollowRotation
                            );
                            settings.thirdPersonOffset = converted.offset;
                            settings.thirdPersonYaw    = converted.yaw;
                            settings.thirdPersonPitch  = converted.pitch;
                        }
                    }
                }
            }
        }
        mCommandStack.push(
            CommandFactory::createSetCameraKeyframeThirdPersonSettings(action.id, action.tick, std::move(settings)),
            mProject
        );
        break;
    }
    case EditorActionType::SetKeyframesThirdPersonCustom:
        mCommandStack.push(
            CommandFactory::createSetKeyframesThirdPersonCustom(action.keyframeRefs, action.value),
            mProject
        );
        break;
    case EditorActionType::SetKeyframeLookAt:
        mCommandStack.push(
            CommandFactory::createSetCameraKeyframeLookAt(
                action.id,
                action.tick,
                action.value,
                action.secondaryId,
                action.speed
            ),
            mProject
        );
        break;
    case EditorActionType::SetKeyframesLookAt: {
        std::optional<float> const offsetY = (action.secondaryTick == 0 && std::isfinite(action.speed))
                                               ? std::optional<float>{action.speed}
                                               : std::nullopt;
        mCommandStack.push(
            CommandFactory::createSetKeyframesLookAt(action.keyframeRefs, action.value, action.secondaryId, offsetY),
            mProject
        );
        break;
    }
    case EditorActionType::CaptureKeyframeFromView: {
        auto const camIt = std::ranges::find(mProject.cameras, action.id, &state::editing::model::CameraEntity::id);
        if (camIt == mProject.cameras.end()) break;
        auto const keyIt = camIt->keysByTick.find(std::clamp(action.tick, 0, mProject.totalTicks));
        if (keyIt == camIt->keysByTick.end()) break;
        auto const freeCam = mSession.captureClientCamera();

        auto updated = keyIt->second;
        if (updated.mode == state::editing::model::CameraKeyframeMode::Interpolated) {
            if (!freeCam) break;
            updated.position = {
                static_cast<float>(freeCam->x),
                static_cast<float>(freeCam->y),
                static_cast<float>(freeCam->z),
            };
            updated.yaw   = freeCam->yaw;
            updated.pitch = freeCam->pitch;
            if (std::abs(freeCam->roll) > 1e-3f) updated.roll = freeCam->roll;
            updated.fov = freeCam->fov;
            mCommandStack.push(
                CommandFactory::createUpdateCameraKeyframePose(action.id, action.tick, std::move(updated)),
                mProject
            );
        } else if (updated.mode == state::editing::model::CameraKeyframeMode::ThirdPerson
                   && updated.thirdPersonCustom) {
            if (mSession.isFollowingRecordedPlayer() && mSession.isFollowThirdPerson()
                && !updated.thirdPersonFollowRotation) {
                auto const orbit            = mSession.thirdPersonOrbitSnapshot();
                updated.thirdPersonOffset   = {orbit.offset.x, orbit.offset.y, orbit.offset.z};
                updated.thirdPersonDistance = orbit.distance;
                updated.thirdPersonYaw      = orbit.yaw;
                updated.thirdPersonPitch    = orbit.pitch;
                updated.thirdPersonFov      = orbit.fov;
                if (freeCam) {
                    updated.position = {
                        static_cast<float>(freeCam->x),
                        static_cast<float>(freeCam->y),
                        static_cast<float>(freeCam->z),
                    };
                    updated.yaw   = freeCam->yaw;
                    updated.pitch = freeCam->pitch;
                    updated.fov   = freeCam->fov;
                }
                mCommandStack.push(
                    CommandFactory::createUpdateCameraKeyframePose(action.id, action.tick, std::move(updated)),
                    mProject
                );
            } else if (freeCam) {
                auto const sampleTime =
                    mSession.getEntityRenderSampleTime().value_or(mSession.getCameraRenderSampleTime().value_or(
                        core::replay::ReplaySampleTime{std::max(0, action.tick), 1}
                    ));
                if (auto const subjectEye = mSession.sampleEntityAnchor(sampleTime, updated.subject)) {
                    auto const params = keyframe::captureCustomThirdPersonFromFreeCamera(
                        freeCam->toRenderState(),
                        *subjectEye,
                        updated.thirdPersonFollowRotation
                    );
                    updated.thirdPersonOffset   = params.offset;
                    updated.thirdPersonDistance = params.distance;
                    updated.thirdPersonYaw      = params.yaw;
                    updated.thirdPersonPitch    = params.pitch;
                    if (std::abs(params.roll) > 1e-3f) updated.thirdPersonRoll = params.roll;
                    updated.thirdPersonFov = params.fov;
                    mCommandStack.push(
                        CommandFactory::createUpdateCameraKeyframePose(action.id, action.tick, std::move(updated)),
                        mProject
                    );
                }
            }
        }
        break;
    }
    case EditorActionType::AddClip:
        mCommandStack.push(
            CommandFactory::createAddClip(action.id, action.tick, action.secondaryTick, action.name),
            mProject
        );
        break;
    case EditorActionType::SplitClip:
        mCommandStack.push(CommandFactory::createSplitClip(action.id, action.tick, action.name), mProject);
        break;
    case EditorActionType::MoveAndTrimClip:
        mCommandStack.push(
            CommandFactory::createMoveAndTrimClip(action.id, action.tick, action.secondaryTick),
            mProject
        );
        break;
    case EditorActionType::RenameClip:
        mCommandStack.push(CommandFactory::createRenameClip(action.id, action.name), mProject);
        break;
    case EditorActionType::SetClipLocked:
        mCommandStack.push(CommandFactory::createSetClipLocked(action.id, action.value), mProject);
        break;
    case EditorActionType::SetClipExportEnabled:
        mCommandStack.push(CommandFactory::createSetClipExportEnabled(action.id, action.value), mProject);
        break;
    case EditorActionType::SetAllClipsExportEnabled:
        mCommandStack.push(CommandFactory::createSetAllClipsExportEnabled(action.value, action.id), mProject);
        break;
    case EditorActionType::ResetClipsToFullRange:
        mCommandStack.push(CommandFactory::createResetClipsToFullRange(action.id, action.name), mProject);
        break;
    case EditorActionType::DeleteClip:
        mCommandStack.push(CommandFactory::createDeleteClip(action.id), mProject);
        break;
    case EditorActionType::HealClipCuts:
        mCommandStack.push(CommandFactory::createHealClipCuts(action.clipCuts, action.keyframeRefs), mProject);
        break;
    case EditorActionType::AddScene:
        mCommandStack.push(CommandFactory::createAddScene(action.name), mProject);
        break;
    case EditorActionType::DuplicateScene:
        mCommandStack.push(CommandFactory::createDuplicateScene(action.id, action.name), mProject);
        break;
    case EditorActionType::RenameScene:
        mCommandStack.push(CommandFactory::createRenameScene(action.id, action.name), mProject);
        break;
    case EditorActionType::MoveScene:
        mCommandStack.push(CommandFactory::createMoveScene(action.id, action.kind), mProject);
        break;
    case EditorActionType::DeleteScene:
        mCommandStack.push(CommandFactory::createDeleteScene(action.id), mProject);
        break;
    case EditorActionType::SwitchScene:
        if (!action.id.empty() && action.id != mProject.activeSceneId
            && state::editing::ClipOps::findScene(mProject, action.id) != nullptr) {
            state::editing::ClipOps::syncActiveSceneFromWorking(mProject);
            mProject.activeSceneId = action.id;
            state::editing::ClipOps::loadWorkingFromActiveScene(mProject);
        }
        break;
    case EditorActionType::SetSceneExportRange:
        mCommandStack.push(CommandFactory::createSetSceneExportRange(action.tick, action.secondaryTick), mProject);
        break;
    case EditorActionType::AddSpeedTrack:
        mCommandStack.push(CommandFactory::createAddSpeedTrack(), mProject);
        break;
    case EditorActionType::RemoveSpeedTrack:
        mCommandStack.push(CommandFactory::createRemoveSpeedTrack(), mProject);
        break;
    case EditorActionType::AddSpeedKeyframe:
        mCommandStack.push(CommandFactory::createAddSpeedKeyframe(action.tick, action.speedValue), mProject);
        break;
    case EditorActionType::MoveSpeedKeyframe:
        mCommandStack.push(CommandFactory::createMoveSpeedKeyframe(action.tick, action.secondaryTick), mProject);
        break;
    case EditorActionType::DeleteSpeedKeyframe:
        mCommandStack.push(CommandFactory::createDeleteSpeedKeyframe(action.tick), mProject);
        break;
    case EditorActionType::SetSpeedKeyframeValue:
        mCommandStack.push(CommandFactory::createSetSpeedKeyframeValue(action.tick, action.speedValue), mProject);
        break;
    case EditorActionType::SetSpeedKeyframeInterpolation:
        mCommandStack.push(
            CommandFactory::createSetSpeedKeyframeInterpolation(
                action.tick,
                static_cast<state::editing::model::CameraInterpolationType>(action.kind)
            ),
            mProject
        );
        break;
    case EditorActionType::SetSpeedKeyframeBezierControls:
        mCommandStack.push(
            CommandFactory::createSetSpeedKeyframeBezierControls(action.tick, action.bezierCtrl1, action.bezierCtrl2),
            mProject
        );
        break;
    case EditorActionType::SetSpeedTrackEnabled:
        mCommandStack.push(CommandFactory::createSetSpeedTrackEnabled(action.value), mProject);
        break;
    case EditorActionType::SetSpeedTrackLocked:
        mCommandStack.push(CommandFactory::createSetSpeedTrackLocked(action.value), mProject);
        break;
    case EditorActionType::ClearSpeedKeyframes:
        mCommandStack.push(CommandFactory::createClearSpeedKeyframes(), mProject);
        break;
    case EditorActionType::AddFreezeTrack:
        mCommandStack.push(CommandFactory::createAddFreezeTrack(), mProject);
        break;
    case EditorActionType::RemoveFreezeTrack:
        mCommandStack.push(CommandFactory::createRemoveFreezeTrack(), mProject);
        break;
    case EditorActionType::AddFreezeKeyframe:
        mCommandStack.push(CommandFactory::createAddFreezeKeyframe(action.tick, action.value, action.kind), mProject);
        break;
    case EditorActionType::MoveFreezeKeyframe:
        mCommandStack.push(CommandFactory::createMoveFreezeKeyframe(action.tick, action.secondaryTick), mProject);
        break;
    case EditorActionType::DeleteFreezeKeyframe:
        mCommandStack.push(CommandFactory::createDeleteFreezeKeyframe(action.tick), mProject);
        break;
    case EditorActionType::SetFreezeKeyframe:
        mCommandStack.push(CommandFactory::createSetFreezeKeyframe(action.tick, action.value, action.kind), mProject);
        break;
    case EditorActionType::SetFreezeTrackEnabled:
        mCommandStack.push(CommandFactory::createSetFreezeTrackEnabled(action.value), mProject);
        break;
    case EditorActionType::SetFreezeTrackLocked:
        mCommandStack.push(CommandFactory::createSetFreezeTrackLocked(action.value), mProject);
        break;
    case EditorActionType::ClearFreezeKeyframes:
        mCommandStack.push(CommandFactory::createClearFreezeKeyframes(), mProject);
        break;
    case EditorActionType::AddTimelapseTrack:
        mCommandStack.push(CommandFactory::createAddTimelapseTrack(), mProject);
        break;
    case EditorActionType::RemoveTimelapseTrack:
        mCommandStack.push(CommandFactory::createRemoveTimelapseTrack(), mProject);
        break;
    case EditorActionType::AddTimelapseKeyframe:
        mCommandStack.push(CommandFactory::createAddTimelapseKeyframe(action.tick, action.secondaryTick), mProject);
        break;
    case EditorActionType::MoveTimelapseKeyframe:
        mCommandStack.push(CommandFactory::createMoveTimelapseKeyframe(action.tick, action.secondaryTick), mProject);
        break;
    case EditorActionType::DeleteTimelapseKeyframe:
        mCommandStack.push(CommandFactory::createDeleteTimelapseKeyframe(action.tick), mProject);
        break;
    case EditorActionType::SetTimelapseKeyframeOutputTicks:
        mCommandStack.push(
            CommandFactory::createSetTimelapseKeyframeOutputTicks(action.tick, action.secondaryTick),
            mProject
        );
        break;
    case EditorActionType::SetTimelapseTrackEnabled:
        mCommandStack.push(CommandFactory::createSetTimelapseTrackEnabled(action.value), mProject);
        break;
    case EditorActionType::SetTimelapseTrackLocked:
        mCommandStack.push(CommandFactory::createSetTimelapseTrackLocked(action.value), mProject);
        break;
    case EditorActionType::ClearTimelapseKeyframes:
        mCommandStack.push(CommandFactory::createClearTimelapseKeyframes(), mProject);
        break;
    case EditorActionType::AddTimeOfDayTrack:
        mCommandStack.push(CommandFactory::createAddTimeOfDayTrack(), mProject);
        break;
    case EditorActionType::RemoveTimeOfDayTrack:
        mCommandStack.push(CommandFactory::createRemoveTimeOfDayTrack(), mProject);
        break;
    case EditorActionType::AddTimeOfDayKeyframe:
        mCommandStack.push(
            CommandFactory::createAddTimeOfDayKeyframe(
                action.tick,
                action.secondaryTick,
                static_cast<state::editing::model::CameraInterpolationType>(action.kind)
            ),
            mProject
        );
        break;
    case EditorActionType::MoveTimeOfDayKeyframe:
        mCommandStack.push(CommandFactory::createMoveTimeOfDayKeyframe(action.tick, action.secondaryTick), mProject);
        break;
    case EditorActionType::MoveTimeOfDayKeyframes:
        mCommandStack.push(CommandFactory::createMoveTimeOfDayKeyframes(action.ticks, action.secondaryTick), mProject);
        break;
    case EditorActionType::RemoveTimeOfDayKeyframe:
        mCommandStack.push(CommandFactory::createRemoveTimeOfDayKeyframe(action.tick), mProject);
        break;
    case EditorActionType::RemoveTimeOfDayKeyframes:
        mCommandStack.push(CommandFactory::createRemoveTimeOfDayKeyframes(action.ticks), mProject);
        break;
    case EditorActionType::SetTimeOfDayKeyframeValue:
        mCommandStack.push(
            CommandFactory::createSetTimeOfDayKeyframeValue(action.tick, action.secondaryTick),
            mProject
        );
        break;
    case EditorActionType::SetTimeOfDayKeyframeInterpolation:
        mCommandStack.push(
            CommandFactory::createSetTimeOfDayKeyframeInterpolation(
                action.tick,
                static_cast<state::editing::model::CameraInterpolationType>(action.kind)
            ),
            mProject
        );
        break;
    case EditorActionType::SetTimeOfDayKeyframesInterpolation:
        mCommandStack.push(
            CommandFactory::createSetTimeOfDayKeyframesInterpolation(
                action.ticks,
                static_cast<state::editing::model::CameraInterpolationType>(action.kind)
            ),
            mProject
        );
        break;
    case EditorActionType::SetTimeOfDayKeyframeBezier:
        mCommandStack.push(
            CommandFactory::createSetTimeOfDayKeyframeBezier(action.tick, action.bezierCtrl1, action.bezierCtrl2),
            mProject
        );
        break;
    case EditorActionType::SetTimeOfDayTrackEnabled:
        mCommandStack.push(CommandFactory::createSetTimeOfDayTrackEnabled(action.value), mProject);
        break;
    case EditorActionType::SetTimeOfDayTrackLocked:
        mCommandStack.push(CommandFactory::createSetTimeOfDayTrackLocked(action.value), mProject);
        break;
    case EditorActionType::ClearTimeOfDayKeyframes:
        mCommandStack.push(CommandFactory::createClearTimeOfDayKeyframes(), mProject);
        break;
    case EditorActionType::SetDaytimeOverride:
        mCommandStack.push(CommandFactory::createSetSceneDaytimeOverride(action.value, action.tick), mProject);
        break;
    case EditorActionType::SetSkyOverride:
        mCommandStack.push(
            CommandFactory::createSetSceneSky(static_cast<state::editing::model::SkyMode>(action.kind), action.tick),
            mProject
        );
        break;
    case EditorActionType::SetWeatherOverride:
        mCommandStack.push(
            CommandFactory::createSetSceneWeatherOverride(
                static_cast<state::editing::model::WeatherOverride>(action.kind)
            ),
            mProject
        );
        break;
    case EditorActionType::AddWeatherTrack:
        mCommandStack.push(CommandFactory::createAddWeatherTrack(), mProject);
        break;
    case EditorActionType::RemoveWeatherTrack:
        mCommandStack.push(CommandFactory::createRemoveWeatherTrack(), mProject);
        break;
    case EditorActionType::SetWeatherTrackEnabled:
        mCommandStack.push(CommandFactory::createSetWeatherTrackEnabled(action.value), mProject);
        break;
    case EditorActionType::SetWeatherTrackLocked:
        mCommandStack.push(CommandFactory::createSetWeatherTrackLocked(action.value), mProject);
        break;
    case EditorActionType::AddWeatherKeyframe:
        mCommandStack.push(
            CommandFactory::createAddWeatherKeyframe(
                action.tick,
                static_cast<state::editing::model::WeatherOverride>(action.kind)
            ),
            mProject
        );
        break;
    case EditorActionType::RemoveWeatherKeyframe:
        mCommandStack.push(CommandFactory::createRemoveWeatherKeyframe(action.tick), mProject);
        break;
    case EditorActionType::RemoveWeatherKeyframes:
        mCommandStack.push(CommandFactory::createRemoveWeatherKeyframes(action.ticks), mProject);
        break;
    case EditorActionType::MoveWeatherKeyframe:
        mCommandStack.push(CommandFactory::createMoveWeatherKeyframe(action.tick, action.secondaryTick), mProject);
        break;
    case EditorActionType::MoveWeatherKeyframes:
        mCommandStack.push(CommandFactory::createMoveWeatherKeyframes(action.ticks, action.secondaryTick), mProject);
        break;
    case EditorActionType::SetWeatherKeyframeValue:
        mCommandStack.push(
            CommandFactory::createSetWeatherKeyframeValue(
                action.tick,
                static_cast<state::editing::model::WeatherOverride>(action.kind)
            ),
            mProject
        );
        break;
    case EditorActionType::SetWeatherKeyframesValue:
        mCommandStack.push(
            CommandFactory::createSetWeatherKeyframesValue(
                action.ticks,
                static_cast<state::editing::model::WeatherOverride>(action.kind)
            ),
            mProject
        );
        break;
    case EditorActionType::SetEntityHidden:
        mCommandStack.push(CommandFactory::createSetEntityHidden(action.entityKeys, action.value), mProject);
        break;
    case EditorActionType::SetVisibilityFilter:
        if (action.visibility) {
            mCommandStack.push(CommandFactory::createSetVisibilityFilter(*action.visibility), mProject);
        }
        break;
    case EditorActionType::ShowAllEntities:
        mCommandStack.push(CommandFactory::createShowAllEntities(), mProject);
        break;
    case EditorActionType::AddAudioTrack:
        mCommandStack.push(CommandFactory::createAddAudioTrack(action.name), mProject);
        break;
    case EditorActionType::RemoveAudioTrack:
        mCommandStack.push(CommandFactory::createRemoveAudioTrack(action.id), mProject);
        break;
    case EditorActionType::RenameAudioTrack:
        mCommandStack.push(CommandFactory::createRenameAudioTrack(action.id, action.name), mProject);
        break;
    case EditorActionType::SetAudioTrackEnabled:
        mCommandStack.push(CommandFactory::createSetAudioTrackEnabled(action.id, action.value), mProject);
        break;
    case EditorActionType::SetAudioTrackMuted:
        mCommandStack.push(CommandFactory::createSetAudioTrackMuted(action.id, action.value), mProject);
        break;
    case EditorActionType::SetAudioTrackLocked:
        mCommandStack.push(CommandFactory::createSetAudioTrackLocked(action.id, action.value), mProject);
        break;
    case EditorActionType::SetAudioTrackVolume:
        mCommandStack.push(CommandFactory::createSetAudioTrackVolume(action.id, action.volume), mProject);
        break;
    case EditorActionType::AddAudioClip:
        mCommandStack.push(
            CommandFactory::createAddAudioClip(action.id, pathToUtf8(action.path), action.tick, action.name),
            mProject
        );
        break;
    case EditorActionType::RemoveAudioClip:
        mCommandStack.push(CommandFactory::createRemoveAudioClip(action.id, action.secondaryId), mProject);
        break;
    case EditorActionType::MoveAudioClip:
        mCommandStack.push(CommandFactory::createMoveAudioClip(action.id, action.secondaryId, action.tick), mProject);
        break;
    case EditorActionType::SetAudioClipProps:
        mCommandStack.push(
            CommandFactory::createSetAudioClipProps(
                action.id,
                action.secondaryId,
                pathToUtf8(action.path),
                action.trimStartSeconds,
                action.durationSeconds,
                action.volume,
                action.muted
            ),
            mProject
        );
        break;
    case EditorActionType::SetPreviewCamera:
        mSession.setFollowRecordedPlayer(false);
        mPreviewCameraId.reset();
        mPreviewFreeView = false;
        if (std::ranges::any_of(mProject.cameras, [&](auto const& camera) {
                return camera.id == action.id && state::editing::model::isCameraRenderable(camera);
            })) {
            mPreviewCameraId = action.id;
        }
        break;
    case EditorActionType::ClearPreviewCamera:
        mSession.setFollowRecordedPlayer(false);
        mPreviewCameraId.reset();
        mPreviewFreeView = false;
        break;
    case EditorActionType::MoveViewToKeyframe: {
        auto const camera = std::ranges::find(mProject.cameras, action.id, &state::editing::model::CameraEntity::id);
        if (camera == mProject.cameras.end()) break;
        auto const key = camera->keysByTick.find(action.tick);
        if (key == camera->keysByTick.end()) break;
        mSession.setFollowRecordedPlayer(false);
        mPreviewCameraId.reset();
        auto const& pose       = key->second;
        auto const  sampleTime = mSession.getEntityRenderSampleTime().value_or(
            mSession.getCameraRenderSampleTime().value_or(core::replay::ReplaySampleTime{std::max(0, action.tick), 1})
        );
        if (pose.mode == state::editing::model::CameraKeyframeMode::ThirdPerson && pose.thirdPersonCustom) {
            if (auto const subjectEye = mSession.sampleEntityAnchor(sampleTime, pose.subject)) {
                auto result = keyframe::computeCustomThirdPersonPose(
                    *subjectEye,
                    pose.thirdPersonOffset,
                    pose.thirdPersonDistance,
                    pose.thirdPersonYaw,
                    pose.thirdPersonPitch,
                    pose.thirdPersonRoll,
                    pose.thirdPersonFov,
                    pose.thirdPersonFollowRotation
                );
                if (pose.thirdPersonCollideBlocks && pose.thirdPersonDistance > 0.0f) {
                    auto const clipped =
                        mSession.clipCameraRay(result.anchor, {result.camera.x, result.camera.y, result.camera.z});
                    result.camera.x = clipped.x;
                    result.camera.y = clipped.y;
                    result.camera.z = clipped.z;
                }
                mSession.requestParkObserver(result.camera);
            }
            break;
        }
        keyframe::CameraRenderState target{
            pose.position.x,
            pose.position.y,
            pose.position.z,
            pose.yaw,
            pose.pitch,
            pose.roll,
            pose.fov,
        };
        if (pose.mode == state::editing::model::CameraKeyframeMode::Interpolated && pose.lookAtEnabled) {
            if (auto const subjectEye = mSession.sampleEntityAnchor(sampleTime, pose.lookAtTarget)) {
                if (auto const aim = keyframe::aimAngles(
                        pose.position,
                        {subjectEye->x, subjectEye->y + pose.lookAtOffsetY, subjectEye->z}
                    )) {
                    target.yaw   = aim->first;
                    target.pitch = aim->second;
                }
            }
        }
        mSession.requestParkObserver(target);
        break;
    }
    default:
        break;
    }

    state::editing::ClipOps::syncActiveSceneFromWorking(mProject);

    if (mProject.activeSceneId != previousSceneId) mPreviewCameraId.reset();
    if (mPreviewCameraId && !std::ranges::any_of(mProject.cameras, [&](auto const& camera) {
            return camera.id == *mPreviewCameraId && state::editing::model::isCameraRenderable(camera);
        })) {
        mPreviewCameraId.reset();
    }
    publishCameraTimeline();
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
    state.editorVisible           = mEditorReadyLatched;
    state.hudVisible              = hudVisible;
    state.paused                  = mSession.isPaused();
    state.seekPending             = mSession.isSeekPending();
    state.followingRecordedPlayer = mSession.isFollowingRecordedPlayer();
    state.followThirdPerson       = mSession.isFollowThirdPerson();
    state.replaySubjectChoice     = mSession.userReplaySubjectChoice();
    auto const replayPlayers      = mSession.replayPlayers();
    state.replayPlayers.reserve(replayPlayers.size());
    for (auto const& player : replayPlayers) {
        state.replayPlayers.push_back({player.uuid, player.name, player.recorder, player.present});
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
                float const eyeHeight = entity.player ? std::min(1.62f, entity.height) : entity.height * 0.85f;
                vx                    = eye->x;
                vy                    = eye->y - eyeHeight;
                vz                    = eye->z;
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
    } else if (sessionActive && mActiveReplayPath.empty()) {
        auto const replayFilePath = mSession.getReplayFilePath();
        if (!replayFilePath.empty()) {
            mActiveReplayPath = replayPreferenceKey(replayFilePath);
        }
    }
    ensureProject(state.totalTicks, mActiveReplayPath);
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
    } else {
        // Exports apply their own scene's visibility, and a reload may renumber actors: resolve again afterwards.
        mSession.invalidateEntityVisibility();
    }
    state.project        = std::make_shared<state::editing::model::EditorStateExt>(mProject);
    state.cameraTimeline = keyframe::currentCameraTimeline(keyframe::CameraTimelineSource::Preview);
    state.activeCameraId =
        keyframe::resolveActiveCameraId(state.followingRecordedPlayer, state.cameraTimeline.get(), state.currentTick);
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
    state.previewFreeView               = mPreviewFreeView;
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

std::string EditorController::activeReplayWorldName() const {
    if (!mBrowserSnapshot || mActiveReplayPath.empty()) return {};
    for (auto const& entry : mBrowserSnapshot->replays) {
        if (replayPreferenceKey(entry.path) == mActiveReplayPath) return entry.worldName;
    }
    return {};
}

void EditorController::refreshBrowser() {
    auto snapshot      = std::make_shared<ReplayBrowserSnapshot>();
    snapshot->revision = ++mBrowserRevision;
    auto replays       = io::ReplayLibrary::loadReplays();
    // The view model retains selection by ID across refreshes. A replacement must lose the old selection,
    // including an open confirmation dialog. '/' cannot occur in an archive filename.
    std::unordered_map<std::filesystem::path, ReplayBrowserEntry const*> previous;
    for (auto const& entry : mBrowserSnapshot->replays) previous.emplace(entry.path, &entry);
    snapshot->replays.reserve(replays.size());
    for (auto& replay : replays) {
        if (auto const it = previous.find(replay.path); it != previous.end()) {
            auto const& old = *it->second;
            if (old.fileSize == replay.fileSize && old.lastModified == replay.lastModified) {
                replay.replayId = old.replayId;
            } else {
                replay.replayId += "/" + std::to_string(snapshot->revision);
            }
        }
        snapshot->replays.emplace_back(makeBrowserEntry(std::move(replay)));
    }
    mBrowserSnapshot = std::move(snapshot);
}

ReplayBrowserEntry const* EditorController::findBrowserEntry(std::string_view replayId) const {
    if (!mBrowserSnapshot) return nullptr;
    auto const it = std::find_if(
        mBrowserSnapshot->replays.begin(),
        mBrowserSnapshot->replays.end(),
        [replayId](ReplayBrowserEntry const& entry) { return entry.replayId == replayId; }
    );
    return it == mBrowserSnapshot->replays.end() ? nullptr : &*it;
}

void EditorController::clearExportBatch() {
    mPendingExportBatch.clear();
    mExportBatchIndex = 0;
    mExportBatchTotal = 0;
    mExportBatchLabel.clear();
}

void EditorController::startExportBatch(std::vector<QueuedExportJob> jobs, bool hudVisible) {
    clearExportBatch();
    mPreExportTick.reset();
    mResumePlaybackAfterSeek = false;
    if (jobs.empty()) return;

    state::editing::ClipOps::syncActiveSceneFromWorking(mProject);

    // Preflight pending jobs first so the first job's capability check is current when it starts.
    for (size_t i = 1; i < jobs.size(); ++i) {
        if (!prepareExportJob(mExport, mProject, jobs[i])) {
            publishState(hudVisible);
            return;
        }
    }
    auto firstProject = prepareExportJob(mExport, mProject, jobs.front());
    if (!firstProject) {
        publishState(hudVisible);
        return;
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
        clearExportBatch();
        mPreExportTick.reset();
        publishState(hudVisible);
        return;
    }
    mPreExportTick = preExportTick;
    publishState(hudVisible);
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

void EditorController::tick(bool hudVisible) {
    using namespace playback::i18n::literals;

    auto& session = mSession;

    // A refresh earlier in the same action batch cannot retarget a queued delete or rename.
    auto const selectionRevision = mBrowserRevision;
    for (auto const& action : mContext.takeActions()) {
        if (mExport.isExportActive() && action.type != EditorActionType::CancelExport
            && action.type != EditorActionType::PauseExport && action.type != EditorActionType::ResumeExport
            && action.type != EditorActionType::StopReplay) {
            continue;
        }
        if (action.type == EditorActionType::SetDisableServerResourcePacks) {
            configuration::PreferencesStore store(session.context());
            auto                            prefs = store.loadReplayPreferences();
            prefs.disableServerResourcePacks      = action.value;
            store.saveReplayPreferences(prefs);
            mConfig.replay.disableServerResourcePacks = action.value;
            continue;
        }
        if (action.type == EditorActionType::ReloadReplayAtCurrentTick) {
            mResumePlaybackAfterSeek = false;
            flushProjectOnClose();
            (void)session.requestReloadCurrentReplay(session.getCurrentTick());
            continue;
        }
        if (action.type >= EditorActionType::UndoEditorEdit) {
            applyEditorAction(action);
            continue;
        }
        switch (action.type) {
        case EditorActionType::TogglePause:
            if (mResumePlaybackAfterSeek && session.isSeekPending()) {
                mResumePlaybackAfterSeek = false;
                (void)session.setPaused(true);
            } else if (session.isPaused() && session.isSeekPending()) {
                mResumePlaybackAfterSeek = true;
            } else {
                mResumePlaybackAfterSeek = false;
                if (session.isPaused() && mPreviewFreeView) {
                    mPreviewFreeView = false;
                    publishCameraTimeline();
                }
                (void)session.setPaused(!session.isPaused());
            }
            break;
        case EditorActionType::Seek:
            mResumePlaybackAfterSeek = false;
            session.requestSeek(action.tick);
            break;
        case EditorActionType::DecreaseSpeed:
            session.adjustPlaybackSpeed(-1);
            break;
        case EditorActionType::IncreaseSpeed:
            session.adjustPlaybackSpeed(1);
            break;
        case EditorActionType::SetPlaybackSpeed:
            session.setPlaybackSpeed(action.speed);
            break;
        case EditorActionType::StopReplay:
            mResumePlaybackAfterSeek = false;
            mPreExportTick.reset();
            clearExportBatch();
            mExport.cancelExport();
            session.requestStop();
            break;
        case EditorActionType::StartExport: {
            std::vector<QueuedExportJob> jobs = action.exportJobs;
            if (jobs.empty()) {
                auto settings = action.exportSettings.value_or(exporting::ExportSettings{});
                if (!action.exportSettings) {
                    exporting::applyLegacyExportFormat(settings, exporting::ExportFormat::PngSequence);
                    settings.rangeMode = exporting::ExportRangeMode::SequenceInOut;
                    settings.startTick = 0;
                    settings.endTick   = std::max<int64_t>(0, session.getTotalTicks());
                }
                jobs.push_back(QueuedExportJob{std::move(settings), {}, {}});
            }
            startExportBatch(std::move(jobs), hudVisible);
            break;
        }
        case EditorActionType::CancelExport:
            clearExportBatch();
            mExport.cancelExport();
            break;
        case EditorActionType::PauseExport:
            (void)mExport.pauseExport();
            break;
        case EditorActionType::ResumeExport:
            (void)mExport.resumeExport();
            break;
        case EditorActionType::OpenReplayBrowser:
            if (!session.isActive()) {
                mBrowserVisible = true;
                mBrowserError.clear();
                runBrowserOperation(ReplayBrowserOperation::Refreshing, hudVisible, [this] { refreshBrowser(); });
            }
            break;
        case EditorActionType::CloseReplayBrowser:
            mBrowserVisible = false;
            mBrowserError.clear();
            break;
        case EditorActionType::RefreshReplayBrowser:
            runBrowserOperation(ReplayBrowserOperation::Refreshing, hudVisible, [this] {
                mBrowserError.clear();
                refreshBrowser();
            });
            break;
        case EditorActionType::OpenReplay:
            runBrowserOperation(ReplayBrowserOperation::OpeningReplay, hudVisible, [&] {
                auto const* entry = action.path.empty() ? findBrowserEntry(action.replayId) : nullptr;
                auto const& path  = entry ? entry->path : action.path;
                auto const  replay =
                    io::ReplayLibrary::findReplay(path.empty() ? action.replayId : core::util::pathToUtf8(path));
                if (!replay || (path.empty() ? replay->replayId != action.replayId : replay->path != path)) {
                    mBrowserError = "playback.replayBrowser.error.fileNotFound"_tr();
                } else if (!replay->canOpen) {
                    mBrowserError =
                        replay->problem.empty() ? "playback.replayBrowser.error.invalidArchive"_tr() : replay->problem;
                } else if (!session.start(replay->path)) {
                    mBrowserError = "playback.replayBrowser.error.openFailed"_tr();
                } else {
                    mResumePlaybackAfterSeek = false;
                    mPreExportTick.reset();
                    mPreviewFreeView  = false;
                    mActiveReplayPath = replayPreferenceKey(replay->path);
                    mBrowserVisible   = false;
                    mBrowserError.clear();
                }
            });
            break;
        case EditorActionType::ImportReplay:
            runBrowserOperation(ReplayBrowserOperation::ImportingReplay, hudVisible, [&] {
                if (io::ReplayLibrary::importReplay(action.path, mBrowserError)) refreshBrowser();
            });
            break;
        case EditorActionType::DeleteReplays:
            runBrowserOperation(ReplayBrowserOperation::DeletingReplay, hudVisible, [&] {
                mBrowserError.clear();
                bool changed = false;
                for (auto const& replayId : action.replayIds) {
                    auto const* entry = selectionRevision == mBrowserRevision ? findBrowserEntry(replayId) : nullptr;
                    if (entry && hasUnsavedProjectFor(entry->path)) {
                        mBrowserError = "Recover and save the unsaved project before deleting this replay.";
                        break;
                    }
                    auto const replay = browserReplay(entry, mBrowserError);
                    if (!replay || !io::ReplayLibrary::deleteReplay(*replay, mBrowserError)) break;
                    changed = true;
                }
                if (changed) refreshBrowser();
            });
            break;
        case EditorActionType::RenameReplay:
            runBrowserOperation(ReplayBrowserOperation::RenamingReplay, hudVisible, [&] {
                auto const* entry = selectionRevision == mBrowserRevision ? findBrowserEntry(action.replayId) : nullptr;
                auto const  replay = browserReplay(entry, mBrowserError);
                if (!replay) return;
                if (hasUnsavedProjectFor(replay->path)
                    || hasUnsavedProjectFor(renameDestination(replay->path, action.name))) {
                    mBrowserError =
                        "Recover and save the unsaved project at the source or destination before renaming.";
                } else if (io::ReplayLibrary::renameReplay(*replay, action.name, mBrowserError)) {
                    refreshBrowser();
                }
            });
            break;
        case EditorActionType::ShowReplayInFolder:
            runBrowserOperation(ReplayBrowserOperation::ShowingInFolder, hudVisible, [&] {
                auto const replay = browserReplay(findBrowserEntry(action.replayId), mBrowserError);
                if (!replay) return;
                if (!io::ReplayLibrary::showInFolder(*replay)) {
                    mBrowserError = "playback.replayBrowser.error.showInFolderFailed"_tr();
                } else {
                    mBrowserError.clear();
                }
            });
            break;
        case EditorActionType::ClearReplayBrowserError:
            mBrowserError.clear();
            break;
        case EditorActionType::SaveProject: {
            if (mProject.projectPath.empty() && mPendingUnsavedProject) {
                retryPendingProject(action.path);
                break;
            }
            auto target = action.path.empty() ? mProjectFile : action.path;
            if (target.empty()) target = state::editing::ProjectStore::defaultProjectPath(mProject.projectPath);
            if (!target.empty()) (void)saveProject(target);
            break;
        }
        case EditorActionType::TeleportToRecordedPlayer:
            session.requestTeleportToRecordedPlayer();
            break;
        case EditorActionType::TeleportToEntity: {
            auto const sampleTime =
                session.getEntityRenderSampleTime().value_or(session.getCameraRenderSampleTime().value_or(
                    core::replay::ReplaySampleTime{std::max(0, session.getCurrentTick()), 1}
                ));
            auto eye = session.sampleEntityAnchor(sampleTime, action.id);
            if (!eye) {
                // No pose history yet: the last replay tick's position, the same estimate the preview pick uses.
                for (auto const& entity : session.replayEntities()) {
                    if (entity.choice != action.id) continue;
                    float const eyeHeight = entity.player ? std::min(1.62f, entity.height) : entity.height * 0.85f;
                    eye =
                        keyframe::CameraRenderState{entity.x, entity.y + eyeHeight, entity.z, 0.0f, 0.0f, 0.0f, 70.0f};
                    break;
                }
            }
            if (!eye) break;
            session.setFollowRecordedPlayer(false);
            // Inside a clip the clip's camera would cover the parked one, so the preview switches to the free camera.
            mPreviewCameraId.reset();
            mPreviewFreeView = true;
            publishCameraTimeline();
            auto const placed  = keyframe::placeBesideEntity(*eye);
            auto const clipped = session.clipCameraRay({eye->x, eye->y, eye->z}, {placed.x, placed.y, placed.z});
            session.requestParkObserver(keyframe::cameraAimedAt(clipped, {eye->x, eye->y, eye->z}, placed));
            break;
        }
        case EditorActionType::SetFollowRecordedPlayer:
            if (action.value) {
                if (mPreviewCameraId.has_value()) {
                    mPreviewCameraId.reset();
                    publishCameraTimeline();
                }
                session.setReplaySubjectChoice(action.id);
            }
            session.setFollowRecordedPlayer(action.value);
            break;
        case EditorActionType::SetFollowThirdPerson:
            session.setFollowThirdPerson(action.value);
            break;
        case EditorActionType::AdjustThirdPersonOrbit:
            session.adjustThirdPersonOrbit(action.orbitDeltaYaw, action.orbitDeltaPitch, action.orbitDeltaDistance);
            break;
        case EditorActionType::AdjustFreeCamera:
            session.adjustFreeCamera(
                action.freeCamForward,
                action.freeCamRight,
                action.freeCamUp,
                action.freeCamDeltaYaw,
                action.freeCamDeltaPitch
            );
            break;
        case EditorActionType::ResetThirdPersonOrbit:
            session.resetThirdPersonOrbit();
            break;
        case EditorActionType::SetReplaySubjectChoice: {
            bool legal = action.id.empty();
            if (!legal) {
                for (auto const& player : session.replayPlayers()) {
                    if (player.uuid == action.id && player.present) {
                        legal = true;
                        break;
                    }
                }
            }
            if (!legal && core::replay::parseEntityChoice(action.id).has_value()) {
                for (auto const& entity : session.replayEntities()) {
                    if (entity.choice == action.id) {
                        legal = true;
                        break;
                    }
                }
            }
            if (!legal) {
                playback::log::debug(mSession.context(), "replay subject ignored uuid={}", action.id);
                break;
            }
            session.setReplaySubjectChoice(action.id);
            break;
        }
        case EditorActionType::LoadProject: {
            auto const target = action.path.empty() ? mProjectFile : action.path;
            if (target.empty()) break;
            state::editing::model::EditorStateExt loaded;
            std::string                           error;
            if (!state::editing::ProjectStore::load(target, loaded, error)) {
                mProjectError = error;
                if (target == mProjectFile) mAutosaveBlocked = true;
                break;
            }
            int const loadedTotalTicks = loaded.totalTicks;
            loaded.projectPath         = mProject.projectPath;
            if (mProject.totalTicks > 0) loaded.totalTicks = mProject.totalTicks;
            state::editing::ClipOps::ensureDefaultScene(loaded);
            state::editing::ClipOps::syncTotalTicks(loaded, loadedTotalTicks);
            mProject         = std::move(loaded);
            mProjectFile     = target;
            mAutosaveBlocked = false;
            mRestoredUnsaved = false;
            discardPendingProject(mProject.projectPath, mProjectReplayIdentity);
            mProjectError.clear();
            mCommandStack.clear();
            mCommandStack.markSaved();
            mLastHistoryEvent = {};
            mPreviewCameraId.reset();
            mPreviewFreeView = false;
            publishCameraTimeline();
            break;
        }
        default:
            break;
        }
    }

    advanceExportBatchIfNeeded();
    if (!session.isActive()) {
        mPreExportTick.reset();
    } else if (mPreExportTick.has_value() && !mExport.isExportActive() && mPendingExportBatch.empty()) {
        int const restoreTick = *mPreExportTick;
        mPreExportTick.reset();
        if (session.getCurrentTick() != restoreTick || session.appliedTick() != restoreTick) {
            session.requestSeek(restoreTick);
            if (!session.isPaused()) mResumePlaybackAfterSeek = true;
        }
    }
    autosaveIfDue();
    if (!session.isActive() || mExport.isExportActive()) {
        mResumePlaybackAfterSeek = false;
    } else if (mResumePlaybackAfterSeek && !session.isSeekPending()) {
        mResumePlaybackAfterSeek = false;
        (void)session.setPaused(false);
    }
    publishState(hudVisible);
    if (session.isActive() && !mExport.isExportActive()) {
        int const         currentTick = std::max(0, session.getCurrentTick());
        long double const replayTick =
            static_cast<long double>(currentTick) + static_cast<long double>(session.previewPartialTick());
        session.setPreviewFreezeTrack(mProject.freezeTrack);
        session.setClipSpeedScale(static_cast<float>(keyframe::effectiveSpeedAt(mProject, replayTick)));
        auto const freezeEval    = keyframe::evaluateFreezeAt(mProject.freezeTrack, replayTick);
        auto const timelapseEval = keyframe::evaluateTimelapseAt(mProject.timelapseTrack, replayTick);
        session.setPreviewClipMuted(freezeEval.worldFrozen || timelapseEval.active);
        session.updateExternalAudioPreview(
            mProject,
            replayTick,
            !session.isPaused(),
            session.isSeekPending(),
            mExport.isExportActive(),
            session.previewAudioVolume(),
            session.isPreviewAudioMuted()
        );
    } else {
        session.setPreviewFreezeTrack({});
        session.setClipSpeedScale(1.0f);
        session.setPreviewClipMuted(false);
        session.stopExternalAudioPreview();
    }
}

} // namespace playback::state
