#include "EditorController.h"
#include "EditorControllerInternal.h"

#include "playback/core/replay/Replayer.h"
#include "playback/exporting/ExportSession.h"
#include "playback/state/editing/CameraBindingOps.h"
#include "playback/state/editing/ClipOps.h"
#include "playback/state/editing/ProjectStore.h"
#include "playback/utils/Log.h"
#include "playback/utils/PathUtf8.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace playback::state {

namespace {

using core::util::pathToUtf8;
using detail::kAutosaveInterval;
using detail::replayFileIdentity;
using detail::replayPreferenceKey;

} // namespace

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
    mPreviewFreeView   = false;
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

} // namespace playback::state
