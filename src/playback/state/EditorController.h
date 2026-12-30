#pragma once

#include "playback/configuration/Config.h"
#include "playback/core/model/BlockOverride.h"
#include "playback/state/EditorContext.h"
#include "playback/state/editing/commands/CommandStack.h"
#include "playback/state/editing/models/SelectionModel.h"

#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace playback::core::replay {
class Replayer;
}

namespace playback::exporting {
class ExportSession;
}

namespace playback::state {

struct ReplayFileIdentity {
    std::uintmax_t                  fileSize;
    std::filesystem::file_time_type lastModified;

    bool operator==(ReplayFileIdentity const&) const = default;
};

class EditorController {
public:
    EditorController(EditorContext& context, core::replay::Replayer& session, exporting::ExportSession& exportSession);
    ~EditorController();

    void reset();
    void openBrowser();
    void closeBrowser();
    void toggleBrowser();
    void tick(bool hudVisible);
    void flushProject();

    // World name of the replay that is open, from the browser list; empty when unknown.
    [[nodiscard]] std::string activeReplayWorldName() const;

private:
    void publishState(bool hudVisible);
    void publishCameraTimeline();
    void ensureProject(int totalTicks, std::string_view replayPath);
    std::optional<ControlError> applyEditorAction(EditorAction const& action);
    void loadProjectForReplay(std::string_view replayPath);
    bool saveProject(std::filesystem::path const& path);
    bool retryPendingProject(std::filesystem::path const& path);
    void discardPendingProject(std::string_view replayPath, std::optional<ReplayFileIdentity> const& identity);
    [[nodiscard]] bool hasUnsavedProjectFor(std::filesystem::path const& replayPath) const;
    void               autosaveIfDue();
    bool               flushProjectOnClose();
    void               clearExportBatch();
    std::optional<ControlError> startExportBatch(std::vector<QueuedExportJob> jobs, bool hudVisible);
    void               advanceExportBatchIfNeeded();
    void               updateBlockOverrideListener(bool active);
    void               drainPendingBlockOverrides();
    [[nodiscard]] bool isProjectDirty() const { return mRestoredUnsaved || !mCommandStack.isAtSavedState(); }
    [[nodiscard]] std::optional<state::editing::model::CameraKeyframe> captureCameraKeyframe() const;
    void                                                               refreshBrowser();
    void runBrowserOperation(ReplayBrowserOperation operation, bool hudVisible, auto&& callback) {
        mBrowserOperation = operation;
        publishState(hudVisible);
        callback();
        mBrowserOperation = ReplayBrowserOperation::None;
    }

    [[nodiscard]] ReplayBrowserEntry const* findBrowserEntry(std::string_view replayId) const;

    EditorContext&                               mContext;
    core::replay::Replayer&                      mSession;
    exporting::ExportSession&                    mExport;
    configuration::Config                        mConfig;
    bool                                         mBrowserVisible{};
    bool                                         mPendingReopenBrowser{false};
    std::uint64_t                                mBrowserRevision{};
    ReplayBrowserOperation                       mBrowserOperation{ReplayBrowserOperation::None};
    std::string                                  mBrowserError;
    std::shared_ptr<ReplayBrowserSnapshot const> mBrowserSnapshot;
    state::editing::model::EditorStateExt        mProject;
    state::editing::command::CommandStack        mCommandStack;
    std::string                                  mActiveReplayPath;
    std::optional<std::string>                   mPreviewCameraId;
    // View-only: the preview shows the free camera even inside a clip, until a camera is chosen or playback starts.
    bool mPreviewFreeView{false};
    int  mProjectTotalTicks{-1};

    struct PendingUnsavedProject {
        std::string                           projectPath;
        std::optional<ReplayFileIdentity>     identity;
        std::filesystem::path                 projectFile;
        state::editing::model::EditorStateExt state;
        std::string                           error;
        bool                                  autosaveBlocked;

        [[nodiscard]] bool matches(std::string_view path, std::optional<ReplayFileIdentity> const& expected) const {
            return projectPath == path && identity == expected;
        }
    };

    std::optional<ReplayFileIdentity>     mProjectReplayIdentity;
    std::optional<PendingUnsavedProject>  mPendingUnsavedProject;
    std::deque<PendingUnsavedProject>     mEarlierUnsavedProjects;
    bool                                  mRestoredUnsaved{false};
    bool                                  mAutosaveBlocked{false};
    std::filesystem::path                 mProjectFile;
    std::string                           mProjectError;
    EditorHistoryEvent                    mLastHistoryEvent;
    std::chrono::steady_clock::time_point mLastAutosave{};
    std::chrono::system_clock::time_point mLastSavedAt{};
    bool                                  mEditorVisibleLogged{};
    bool                                  mEditorReadyLatched{};
    // Survives a frame where the followed entity is not in the live list.
    std::string mCachedSubjectChoice;
    std::string mCachedSubjectLabel;
    bool        mResumePlaybackAfterSeek{};

    std::deque<QueuedExportJob> mPendingExportBatch;
    std::uint32_t               mExportBatchIndex{0};
    std::uint32_t               mExportBatchTotal{0};
    std::string                 mExportBatchLabel;
    std::optional<int>          mPreExportTick;

    std::mutex                                   mPendingBlockOverridesMutex;
    std::vector<core::model::BlockOverrideEntry> mPendingBlockOverrides;
    bool                                         mBlockOverrideListenerActive{false};
    std::optional<core::model::BlockOverrideSet> mPushedBlockOverrides;
};

} // namespace playback::state
