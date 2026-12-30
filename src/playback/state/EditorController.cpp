#include "EditorController.h"
#include "EditorControllerInternal.h"

#include "playback/configuration/PreferencesStore.h"
#include "playback/core/i18n/I18n.h"
#include "playback/core/replay/BlockOverridePolicy.h"
#include "playback/core/replay/ReplaySampleTime.h"
#include "playback/core/replay/ReplayTypes.h"
#include "playback/core/replay/Replayer.h"
#include "playback/exporting/EncoderCatalog.h"
#include "playback/exporting/ExportSession.h"
#include "playback/exporting/ExportTypes.h"
#include "playback/io/ReplayLibrary.h"
#include "playback/keyframe/CameraFollowMath.h"
#include "playback/keyframe/CameraRenderState.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/keyframe/FreezeTimelineEvaluator.h"
#include "playback/keyframe/SpeedTimelineEvaluator.h"
#include "playback/keyframe/TimelapseTimelineEvaluator.h"
#include "playback/state/editing/ClipOps.h"
#include "playback/state/editing/ProjectStore.h"
#include "playback/utils/Log.h"
#include "playback/utils/PathUtf8.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace playback::state {

namespace {

using core::util::pathToUtf8;
using detail::replayFileIdentity;
using detail::replayPreferenceKey;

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

EditorController::~EditorController() { updateBlockOverrideListener(false); }

void EditorController::updateBlockOverrideListener(bool active) {
    if (active == mBlockOverrideListenerActive) return;
    mBlockOverrideListenerActive = active;
    if (active) {
        core::replay::setLocalBlockOverrideListener([this](core::model::BlockOverrideEntry const& entry) {
            std::lock_guard lock(mPendingBlockOverridesMutex);
            mPendingBlockOverrides.push_back(entry);
        });
    } else {
        core::replay::setLocalBlockOverrideListener({});
        std::lock_guard lock(mPendingBlockOverridesMutex);
        mPendingBlockOverrides.clear();
    }
}

void EditorController::drainPendingBlockOverrides() {
    std::vector<core::model::BlockOverrideEntry> pending;
    {
        std::lock_guard lock(mPendingBlockOverridesMutex);
        if (mPendingBlockOverrides.empty()) return;
        pending.swap(mPendingBlockOverrides);
    }
    if (!mSession.isActive() || mExport.isExportActive()) return;

    bool changed = false;
    for (auto& entry : pending) {
        auto const* existing = mProject.blockOverrides.find(entry.dim, entry.x, entry.y, entry.z, entry.layer);
        if (!existing || *existing != entry) {
            mProject.blockOverrides.set(std::move(entry));
            changed = true;
        }
    }
    if (!changed) return;

    mRestoredUnsaved = true;
    state::editing::ClipOps::syncActiveSceneFromWorking(mProject);
    if (mSession.hasJoinedReplayWorld()) {
        mSession.applyBlockOverrides(mProject.blockOverrides);
        mPushedBlockOverrides = mProject.blockOverrides;
    } else {
        mPushedBlockOverrides.reset();
    }
}

void EditorController::openBrowser() { mContext.submit({EditorActionType::OpenReplayBrowser}); }

void EditorController::closeBrowser() { mContext.submit({EditorActionType::CloseReplayBrowser}); }

void EditorController::toggleBrowser() {
    mContext.submit(
        {mContext.snapshot().browser.visible ? EditorActionType::CloseReplayBrowser
                                             : EditorActionType::OpenReplayBrowser}
    );
}

void EditorController::reset() {
    updateBlockOverrideListener(false);
    flushProjectOnClose();
    clearExportBatch();
    mExport.resetExport();
    mBrowserVisible       = false;
    mPendingReopenBrowser = false;
    mBrowserOperation     = ReplayBrowserOperation::None;
    mBrowserError.clear();
    mBrowserSnapshot = std::make_shared<ReplayBrowserSnapshot>();
    mProject         = {};
    mPreviewCameraId.reset();
    mPreviewFreeView = false;
    mPreExportTick.reset();
    if (auto state = mContext.snapshot(); state.editorUiHidden) {
        state.editorUiHidden = false;
        mContext.publish(std::move(state));
    }
    mSession.setPreviewFreezeTrack({});
    mSession.clearEntityVisibility();
    mSession.invalidateBlockOverrides();
    mPushedBlockOverrides.reset();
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

void EditorController::tick(bool hudVisible) {
    using namespace playback::i18n::literals;

    auto& session = mSession;

    auto const resumePlayback = [&]() -> bool {
        mResumePlaybackAfterSeek = false;
        if (mPreviewFreeView) {
            mPreviewFreeView = false;
            publishCameraTimeline();
        }
        return session.setPaused(false);
    };

    auto const makeError = [](std::string_view         code,
                              std::string              reason,
                              std::vector<std::string> validOptions = {},
                              std::string              nextAction   = "control.snapshot") {
        return ControlError{
            .code          = std::string(code),
            .reason        = std::move(reason),
            .valid_options = std::move(validOptions),
            .next_action   = std::move(nextAction),
        };
    };

    struct InFlightGuard {
        EditorContext&   context;
        std::string_view key;
        bool             active;
        ~InFlightGuard() {
            if (active && !key.empty()) context.releaseInFlight(key);
        }
    };

    // A refresh earlier in the same action batch cannot retarget a queued delete or rename.
    auto const selectionRevision    = mBrowserRevision;
    auto const recordCommandReceipt = [&](CommandEnvelope const&      cmd,
                                          CommandStatus               status,
                                          std::optional<ControlError> error = std::nullopt) {
        if (cmd.request_id.empty() && cmd.idempotency_key.empty()) return;
        mContext.recordReceipt(
            CommandReceipt{
                .request_id      = cmd.request_id,
                .idempotency_key = cmd.idempotency_key,
                .status          = status,
                .revision        = mContext.revision(),
                .error           = std::move(error),
            },
            cmd.payload_fingerprint
        );
    };
    for (auto const& cmd : mContext.takeCommands()) {
        InFlightGuard inFlightGuard{mContext, cmd.idempotency_key, !cmd.idempotency_key.empty()};
        auto const&   action = cmd.action;
        if (cmd.expected_revision.has_value() && *cmd.expected_revision != mContext.revision()) {
            recordCommandReceipt(
                cmd,
                CommandStatus::Rejected,
                makeError(kRevisionConflict, "Expected revision does not match current editor revision.")
            );
            inFlightGuard.active = false;
            continue;
        }
        if (mExport.isExportActive() && action.type != EditorActionType::CancelExport
            && action.type != EditorActionType::PauseExport && action.type != EditorActionType::ResumeExport
            && action.type != EditorActionType::StopReplay) {
            recordCommandReceipt(
                cmd,
                CommandStatus::Rejected,
                makeError(
                    kExportActive,
                    "Cannot execute action while an export job is active.",
                    {"cancel_export", "pause_export", "resume_export", "stop_replay"},
                    "export.status"
                )
            );
            inFlightGuard.active = false;
            continue;
        }
        CommandStatus               outcome = CommandStatus::Executed;
        std::optional<ControlError> error;
        if (action.type == EditorActionType::SetDisableServerResourcePacks) {
            configuration::PreferencesStore store(session.context());
            auto                            prefs = store.loadReplayPreferences();
            prefs.disableServerResourcePacks      = action.value;
            store.saveReplayPreferences(prefs);
            mConfig.replay.disableServerResourcePacks = action.value;
        } else if (action.type == EditorActionType::ReloadReplayAtCurrentTick) {
            mResumePlaybackAfterSeek = false;
            mPendingReopenBrowser    = false;
            mPushedBlockOverrides.reset();
            flushProjectOnClose();
            if (session.requestReloadCurrentReplay(session.getCurrentTick())) {
                outcome = CommandStatus::Accepted;
            } else {
                outcome = CommandStatus::Rejected;
                error   = makeError(kNotReady, "Failed to reload replay at current tick.");
            }
        } else if (action.type >= EditorActionType::UndoEditorEdit) {
            if (auto actionError = applyEditorAction(action)) {
                outcome = CommandStatus::Rejected;
                error   = std::move(actionError);
            }
        } else {
            switch (action.type) {
        case EditorActionType::TogglePause:
        case EditorActionType::SetPaused: {
            bool const paused        = session.isPaused();
            bool const seeking       = session.isSeekPending();
            bool const resumePending = mResumePlaybackAfterSeek && seeking;
            bool const pause = action.type == EditorActionType::SetPaused ? action.value : (!paused || resumePending);
            if (pause) {
                mResumePlaybackAfterSeek = false;
                if (!paused && action.preserveLiveCameraInput) session.noteUserCameraTakeover();
                if ((!paused || resumePending) && !session.setPaused(true)) {
                    outcome = CommandStatus::Rejected;
                    error   = makeError(kNotReady, "Failed to pause replay playback.");
                }
            } else if (paused && seeking) {
                mResumePlaybackAfterSeek = true;
                outcome                  = CommandStatus::Accepted;
            } else if (paused) {
                if (!resumePlayback()) {
                    outcome = CommandStatus::Rejected;
                    error   = makeError(kNotReady, "Failed to resume replay playback.");
                }
            }
            break;
        }
        case EditorActionType::Seek:
            mResumePlaybackAfterSeek = false;
            session.requestSeek(action.tick);
            outcome = CommandStatus::Accepted;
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
        case EditorActionType::StopReplay: {
            bool const shouldReopen  = session.isActive() && !session.isLiveSession();
            mResumePlaybackAfterSeek = false;
            mPreviewFreeView         = false;
            mPreExportTick.reset();
            clearExportBatch();
            mExport.cancelExport();
            if (auto state = mContext.snapshot(); state.editorUiHidden) {
                state.editorUiHidden = false;
                mContext.publish(std::move(state));
            }
            mPendingReopenBrowser = shouldReopen;
            session.requestStop();
            outcome = CommandStatus::Accepted;
            break;
        }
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
            if (auto exportError = startExportBatch(std::move(jobs), hudVisible)) {
                outcome = CommandStatus::Rejected;
                error   = std::move(exportError);
            } else {
                outcome = CommandStatus::Accepted;
            }
            break;
        }
        case EditorActionType::CancelExport:
            clearExportBatch();
            mExport.cancelExport();
            break;
        case EditorActionType::PauseExport:
            if (!mExport.pauseExport()) {
                bool const active = mExport.isExportActive();
                outcome           = CommandStatus::Rejected;
                error             = makeError(
                    active ? kNotReady : kInvalidParams,
                    active ? "Export cannot be paused in its current state." : "No active export to pause.",
                    {},
                    "export.status"
                );
            }
            break;
        case EditorActionType::ResumeExport:
            if (!mExport.resumeExport()) {
                bool const active = mExport.isExportActive();
                outcome           = CommandStatus::Rejected;
                error             = makeError(
                    active ? kNotReady : kInvalidParams,
                    active ? "Export cannot be resumed in its current state." : "No active export to resume.",
                    {},
                    "export.status"
                );
            }
            break;
        case EditorActionType::OpenReplayBrowser:
            if (session.isActive()) {
                outcome = CommandStatus::Rejected;
                error   = makeError(
                    kNotReady,
                    "Cannot open replay browser while a replay is active.",
                    {"StopReplay"}
                );
                break;
            }
            mBrowserVisible = true;
            mBrowserError.clear();
            runBrowserOperation(ReplayBrowserOperation::Refreshing, hudVisible, [this] { refreshBrowser(); });
            break;
        case EditorActionType::CloseReplayBrowser:
            mPendingReopenBrowser = false;
            mBrowserVisible       = false;
            mBrowserError.clear();
            break;
        case EditorActionType::RefreshReplayBrowser:
            runBrowserOperation(ReplayBrowserOperation::Refreshing, hudVisible, [this] {
                mBrowserError.clear();
                refreshBrowser();
            });
            if (!mBrowserError.empty()) {
                outcome = CommandStatus::Rejected;
                error   = makeError(kInternalError, mBrowserError);
            }
            break;
        case EditorActionType::OpenReplay:
            mPendingReopenBrowser = false;
            runBrowserOperation(ReplayBrowserOperation::OpeningReplay, hudVisible, [&] {
                auto const* entry = action.path.empty() ? findBrowserEntry(action.replayId) : nullptr;
                auto const& path  = entry ? entry->path : action.path;
                auto const  replay =
                    io::ReplayLibrary::findReplay(path.empty() ? action.replayId : core::util::pathToUtf8(path));
                if (!replay || (path.empty() ? replay->replayId != action.replayId : replay->path != path)) {
                    mBrowserError = "playback.replayBrowser.error.fileNotFound"_tr();
                    outcome       = CommandStatus::Rejected;
                    error         = makeError(kInvalidParams, mBrowserError);
                } else if (!replay->canOpen) {
                    mBrowserError =
                        replay->problem.empty() ? "playback.replayBrowser.error.invalidArchive"_tr() : replay->problem;
                    outcome = CommandStatus::Rejected;
                    error   = makeError(kInvalidParams, mBrowserError);
                } else if (!session.start(replay->path)) {
                    mBrowserError = "playback.replayBrowser.error.openFailed"_tr();
                    outcome       = CommandStatus::Rejected;
                    error         = makeError(kNotReady, mBrowserError);
                } else {
                    mResumePlaybackAfterSeek = false;
                    mPreExportTick.reset();
                    mPreviewFreeView  = false;
                    if (auto state = mContext.snapshot(); state.editorUiHidden) {
                        state.editorUiHidden = false;
                        mContext.publish(std::move(state));
                    }
                    mActiveReplayPath = replayPreferenceKey(replay->path);
                    mPushedBlockOverrides.reset();
                    mBrowserVisible   = false;
                    mBrowserError.clear();
                    outcome = CommandStatus::Accepted;
                }
            });
            break;
        case EditorActionType::ImportReplay:
            runBrowserOperation(ReplayBrowserOperation::ImportingReplay, hudVisible, [&] {
                mBrowserError.clear();
                if (io::ReplayLibrary::importReplay(action.path, mBrowserError)) {
                    refreshBrowser();
                } else {
                    outcome = CommandStatus::Rejected;
                    error   = makeError(
                        kInvalidParams,
                        mBrowserError.empty() ? "Failed to import replay." : mBrowserError
                    );
                }
            });
            break;
        case EditorActionType::DeleteReplays:
            runBrowserOperation(ReplayBrowserOperation::DeletingReplay, hudVisible, [&] {
                mBrowserError.clear();
                bool changed = false;
                bool failed  = action.replayIds.empty();
                if (failed) {
                    mBrowserError = "No replay IDs specified for deletion.";
                }
                for (auto const& replayId : action.replayIds) {
                    auto const* entry = selectionRevision == mBrowserRevision ? findBrowserEntry(replayId) : nullptr;
                    if (entry && hasUnsavedProjectFor(entry->path)) {
                        mBrowserError = "Recover and save the unsaved project before deleting this replay.";
                        failed        = true;
                        break;
                    }
                    auto const replay = browserReplay(entry, mBrowserError);
                    if (!replay || !io::ReplayLibrary::deleteReplay(*replay, mBrowserError)) {
                        failed = true;
                        break;
                    }
                    changed = true;
                }
                if (changed) refreshBrowser();
                if (failed) {
                    outcome = CommandStatus::Rejected;
                    error   = makeError(
                        kInvalidParams,
                        mBrowserError.empty() ? "Failed to delete replay." : mBrowserError
                    );
                } else {
                    outcome = CommandStatus::Accepted;
                }
            });
            break;
        case EditorActionType::RenameReplay:
            runBrowserOperation(ReplayBrowserOperation::RenamingReplay, hudVisible, [&] {
                mBrowserError.clear();
                auto const* entry = selectionRevision == mBrowserRevision ? findBrowserEntry(action.replayId) : nullptr;
                auto const  replay = browserReplay(entry, mBrowserError);
                if (!replay) {
                    outcome = CommandStatus::Rejected;
                    error   = makeError(
                        kInvalidParams,
                        mBrowserError.empty() ? "Replay not found." : mBrowserError
                    );
                    return;
                }
                if (hasUnsavedProjectFor(replay->path)
                    || hasUnsavedProjectFor(renameDestination(replay->path, action.name))) {
                    mBrowserError =
                        "Recover and save the unsaved project at the source or destination before renaming.";
                    outcome = CommandStatus::Rejected;
                    error   = makeError(kNotReady, mBrowserError);
                } else if (io::ReplayLibrary::renameReplay(*replay, action.name, mBrowserError)) {
                    refreshBrowser();
                    outcome = CommandStatus::Accepted;
                } else {
                    outcome = CommandStatus::Rejected;
                    error   = makeError(
                        kInvalidParams,
                        mBrowserError.empty() ? "Failed to rename replay." : mBrowserError
                    );
                }
            });
            break;
        case EditorActionType::ShowReplayInFolder:
            runBrowserOperation(ReplayBrowserOperation::ShowingInFolder, hudVisible, [&] {
                mBrowserError.clear();
                auto const replay = browserReplay(findBrowserEntry(action.replayId), mBrowserError);
                if (!replay) {
                    outcome = CommandStatus::Rejected;
                    error   = makeError(
                        kInvalidParams,
                        mBrowserError.empty() ? "Replay not found." : mBrowserError
                    );
                    return;
                }
                if (!io::ReplayLibrary::showInFolder(*replay)) {
                    mBrowserError = "playback.replayBrowser.error.showInFolderFailed"_tr();
                    outcome       = CommandStatus::Rejected;
                    error         = makeError(kInternalError, mBrowserError);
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
                if (!retryPendingProject(action.path)) {
                    outcome = CommandStatus::Rejected;
                    error   = makeError(
                        kInternalError,
                        mProjectError.empty() ? "Failed to save pending project." : mProjectError
                    );
                }
                break;
            }
            auto target = action.path.empty() ? mProjectFile : action.path;
            if (target.empty()) target = state::editing::ProjectStore::defaultProjectPath(mProject.projectPath);
            if (target.empty()) {
                outcome = CommandStatus::Rejected;
                error   = makeError(kInvalidParams, "No project path available to save.");
            } else if (!saveProject(target)) {
                outcome = CommandStatus::Rejected;
                error   = makeError(
                    kInternalError,
                    mProjectError.empty() ? "Failed to save project." : mProjectError
                );
            }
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
            if (!eye) {
                outcome = CommandStatus::Rejected;
                error   = makeError(kInvalidParams, "Target entity not found for teleport.");
                break;
            }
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
                if (mPreviewCameraId.has_value() || mPreviewFreeView) {
                    mPreviewCameraId.reset();
                    mPreviewFreeView = false;
                    publishCameraTimeline();
                }
                session.setReplaySubjectChoice(action.id);
            } else if (session.isPaused() && !mPreviewFreeView) {
                mPreviewCameraId.reset();
                mPreviewFreeView = true;
                publishCameraTimeline();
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
                action.freeCamDeltaPitch,
                action.freeCamDeltaRoll,
                action.freeCamResetRoll
            );
            break;
        case EditorActionType::ResetThirdPersonOrbit:
            session.resetThirdPersonOrbit();
            break;
        case EditorActionType::ToggleEditorUi: {
            auto state           = mContext.snapshot();
            state.editorUiHidden = !state.editorUiHidden;
            mContext.publish(std::move(state));
            break;
        }
        case EditorActionType::SetEditorUiHidden: {
            auto state           = mContext.snapshot();
            state.editorUiHidden = action.value;
            mContext.publish(std::move(state));
            break;
        }
        case EditorActionType::SetAllowFreeCamThirdPerson: {
            auto state                    = mContext.snapshot();
            state.allowFreeCamThirdPerson = action.value;
            mContext.publish(std::move(state));
            break;
        }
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
                outcome = CommandStatus::Rejected;
                error   = makeError(kInvalidParams, "Replay subject is not present or invalid.");
                break;
            }
            session.setReplaySubjectChoice(action.id);
            break;
        }
        case EditorActionType::LoadProject: {
            auto const target = action.path.empty() ? mProjectFile : action.path;
            if (target.empty()) {
                outcome = CommandStatus::Rejected;
                error   = makeError(kInvalidParams, "No project path specified to load.");
                break;
            }
            state::editing::model::EditorStateExt loaded;
            std::string                           loadError;
            if (!state::editing::ProjectStore::load(target, loaded, loadError)) {
                mProjectError = loadError;
                if (target == mProjectFile) mAutosaveBlocked = true;
                outcome = CommandStatus::Rejected;
                error   = makeError(
                    kInvalidParams,
                    loadError.empty() ? "Failed to load project." : loadError
                );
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
            outcome = CommandStatus::Rejected;
            error   = makeError(kInvalidParams, "Unsupported or unknown editor action.");
            break;
        }
        }
        recordCommandReceipt(cmd, outcome, std::move(error));
        inFlightGuard.active = false;
    }

    advanceExportBatchIfNeeded();
    if (!session.isActive()) {
        if (!session.hasPendingReload()) mPreviewFreeView = false;
        mPreExportTick.reset();
        auto const clientState = session.host().clientSession().sessionState();
        if (mPendingReopenBrowser && !session.isReplayWorldTransitioning() && !clientState.inWorld
            && clientState.leaveDone && !clientState.loadingScreenVisible && clientState.onStartMenu) {
            mPendingReopenBrowser = false;
            mBrowserVisible       = true;
            mBrowserError.clear();
            runBrowserOperation(ReplayBrowserOperation::Refreshing, hudVisible, [this] { refreshBrowser(); });
        }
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
        resumePlayback();
    }
    updateBlockOverrideListener(session.isActive() && !mExport.isExportActive());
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
