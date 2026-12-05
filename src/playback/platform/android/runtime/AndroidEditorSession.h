#pragma once

#include "playback/exporting/ExportTypes.h"
#include "playback/keyframe/CameraRenderState.h"
#include "playback/keyframe/CameraTimelineEvaluator.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/platform/android/runtime/AndroidReplayStore.h"
#include "playback/state/EditorAction.h"
#include "playback/state/EditorState.h"
#include "playback/state/editing/commands/CommandStack.h"
#include "playback/state/editing/models/EditorStateExt.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace playback::platform::android {

struct AndroidGameBridge {
    struct LivePose {
        float x{0.0f};
        float y{70.0f};
        float z{0.0f};
        float yaw{0.0f};
        float pitch{0.0f};
        float fov{70.0f};
        bool  valid{false};
    };

    std::function<LivePose()>                                                       readLivePose;
    std::function<void(float x, float y, float z, float yaw, float pitch, float fov)> applyCameraPose;
    std::function<void(bool thirdPerson)>                                           setThirdPerson;
    std::function<void(bool paused)>                                                setSimPaused;
    std::function<void(float speed)>                                                setSimTimeScale;
    std::function<void(bool hidden)>                                                setHudHidden;
    std::function<std::vector<state::ViewportEntityView>()>                         queryWorldEntities;
    std::function<bool()>                                                           isInWorld;
    std::function<std::string()>                                                    currentGameVersion;
    std::function<std::string()>                                                    currentTopScreen;
    std::function<bool(std::vector<uint8_t>& outRgba, int& outW, int& outH)>        captureFrameRgba;
    std::function<int()>                                                            currentProtocolVersion;
    std::function<bool()>                                                           canLaunchReplayWorld;
    std::function<bool()>                                                           isInServer;
    std::function<bool()>                                                           isLeaveGameDone;
    std::function<std::filesystem::path()>                                          worldsRootPath;
    std::function<void(std::string levelId, std::string levelName, std::function<void(bool, std::string)> onResult)>
                                                                                    launchReplayWorldAsync;
    std::function<void()>                                                           requestLeaveGameAsync;
    std::function<void(std::string levelId, std::filesystem::path worldsRoot)>      deleteWorldAsync;
};

class AndroidEditorSession {
public:
    static AndroidEditorSession& instance();

    AndroidEditorSession();
    ~AndroidEditorSession();

    AndroidEditorSession(AndroidEditorSession const&)            = delete;
    AndroidEditorSession& operator=(AndroidEditorSession const&) = delete;

    void initialize(AndroidGameBridge bridge);

    void openBrowser();
    void closeBrowser();
    void toggleBrowser();
    void openLiveEditor();
    void closeEditor();

    [[nodiscard]] bool     startRecording();
    [[nodiscard]] bool     toggleRecordingPause();
    [[nodiscard]] bool     stopRecordingAndSave();
    [[nodiscard]] bool     isRecording() const noexcept;
    [[nodiscard]] bool     isRecordingPaused() const noexcept;
    [[nodiscard]] int      recordedTicks() const noexcept;
    [[nodiscard]] uint64_t recordedPacketCount() const noexcept;

    void onGameTick(int tickDelta, uint32_t packetsThisTick);
    void tickFrame(float dtSeconds);
    void submitAction(state::EditorAction action);

    [[nodiscard]] bool        isReplayWorldTransitioning() const noexcept;
    [[nodiscard]] std::string replayWorldStatusBanner() const;

    [[nodiscard]] state::EditorState snapshotState() const;

private:
    enum class ReplayWorldPhase {
        Idle,
        LeavingExistingWorld,
        LaunchingWorld,
        ActiveInReplayWorld,
        LeavingReplayWorld,
    };

    struct ExportJobState {
        bool                                         active{false};
        bool                                         paused{false};
        exporting::CompiledExportPlan                plan;
        state::editing::model::EditorStateExt        project;
        keyframe::CameraTimelineHandle               timeline;
        uint64_t                                     frameIndex{0};
        std::optional<int>                           preExportTick;
        std::deque<state::QueuedExportJob>           pendingBatch;
        uint32_t                                     batchIndex{0};
        uint32_t                                     batchTotal{0};
        std::string                                  batchLabel;
    };

    [[nodiscard]] std::filesystem::path replaysDir() const;
    [[nodiscard]] std::string           runtimeGameVersionLocked() const;
    [[nodiscard]] int                   runtimeProtocolVersionLocked() const;

    void refreshBrowserLocked();
    void ensureProjectLocked(int totalTicks, std::string_view replayPath);
    void loadProjectForReplayLocked(std::string_view replayPath);
    bool saveProjectLocked(std::filesystem::path const& path);
    void autosaveIfDueLocked();
    void flushProjectOnCloseLocked();
    void clearReplayEditorStateLocked();
    void publishCameraTimelineLocked();
    void applyProjectCommandActionLocked(state::EditorAction const& action);
    void rebuildStateLocked();
    void syncLiveEntitiesLocked(std::vector<state::ViewportEntityView> liveEntities);
    void seedFreeCameraFromReplayLocked();
    bool startExportJobLocked(state::QueuedExportJob job, std::optional<int> preExportTick);
    void clearExportLocked(bool restoreState);

    [[nodiscard]] std::optional<keyframe::CameraRenderState>
    sampleReplayPoseLocked(double tick, std::string_view subject) const;
    [[nodiscard]] std::optional<state::editing::model::CameraKeyframe> captureCameraKeyframeLocked() const;

    mutable std::mutex                      mMutex;
    AndroidGameBridge                       mBridge;
    state::EditorState                      mState;
    state::editing::model::EditorStateExt   mProject;
    state::editing::command::CommandStack   mCommandStack;
    std::shared_ptr<AndroidReplayData>      mActiveReplay;
    keyframe::CameraTimelineHandle          mPublishedTimeline;
    std::shared_ptr<state::ReplayBrowserSnapshot const> mBrowserSnapshot;

    bool        mHasActiveReplay{false};
    bool        mReplayVisible{false};
    bool        mEditorVisible{false};
    bool        mHudVisible{true};
    bool        mPaused{true};
    bool        mFollowingRecordedPlayer{false};
    bool        mFollowThirdPerson{false};
    bool        mPreviewFreeView{false};
    bool        mBrowserVisible{false};
    state::ReplayBrowserOperation mBrowserOperation{state::ReplayBrowserOperation::None};
    std::string mBrowserError;
    std::uint64_t mBrowserRevision{0};

    std::string                mActiveReplayPath;
    std::string                mReplaySubjectChoice;
    std::optional<std::string> mPreviewCameraId;
    std::filesystem::path      mProjectFile;
    std::string                mProjectError;
    state::EditorHistoryEvent  mLastHistoryEvent;
    std::chrono::steady_clock::time_point mLastAutosave{};
    std::chrono::system_clock::time_point mLastSavedAt{};

    int   mCurrentTick{0};
    int   mTotalTicks{0};
    float mPlaybackSpeed{1.0f};
    float mTickAccumulator{0.0f};

    float mFreeX{0.0f};
    float mFreeY{72.0f};
    float mFreeZ{0.0f};
    float mFreeYaw{0.0f};
    float mFreePitch{0.0f};
    float mFreeFov{70.0f};

    float                       mOrbitYaw{0.0f};
    float                       mOrbitPitch{15.0f};
    float                       mOrbitDist{4.0f};
    state::editing::model::Vec3 mOrbitOffset{0.0f, 0.0f, 0.0f};

    std::atomic<bool>                  mRecording{false};
    std::atomic<bool>                  mRecordingPaused{false};
    std::atomic<int>                   mRecordedTicks{0};
    std::atomic<uint64_t>              mRecordedPacketCount{0};
    std::vector<AndroidRecordedSample> mRecordedSamples;
    std::vector<AndroidRecordedEntity> mRecordedEntities;
    std::string                        mRecordedWorldName;
    std::string                        mRecordedGameVersion;
    int                                mRecordedProtocolVersion{0};

    std::vector<state::ViewportEntityView> mCachedLiveEntities;
    exporting::ExportStatus                mExportStatus;
    ExportJobState                         mExport;

    std::atomic<ReplayWorldPhase> mWorldPhase{ReplayWorldPhase::Idle};
    bool                          mOrphanSweepDone{false};
    std::string                   mLaunchedReplayWorldId;
    std::string                   mPendingLaunchLevelName;
    std::string                   mPendingDeleteWorldId;
    float                         mWorldPhaseElapsedSec{0.0f};
    float                         mLeaveSettleSec{0.0f};
    float                         mLaunchSettleSec{0.0f};
    float                         mLeaveGraceSec{0.0f};
    bool                          mLaunchCallInFlight{false};
    bool                          mLaunchResultReady{false};
    bool                          mLaunchResultOk{false};
    std::string                   mLaunchResultError;
};

} // namespace playback::platform::android
