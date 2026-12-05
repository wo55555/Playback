#pragma once

#include "playback/platform/android/runtime/AndroidReplayStore.h"
#include "playback/ports/IReplaySession.h"
#include "playback/state/EditorState.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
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

// Android implementation of ports::IReplaySession consumed by shared state::EditorController.
class AndroidReplaySessionAdapter final : public ports::IReplaySession {
public:
    AndroidReplaySessionAdapter();
    ~AndroidReplaySessionAdapter() override;

    AndroidReplaySessionAdapter(AndroidReplaySessionAdapter const&)            = delete;
    AndroidReplaySessionAdapter& operator=(AndroidReplaySessionAdapter const&) = delete;

    void initialize(AndroidGameBridge bridge);

    // Live-editor session support for the in-world Android HUD pill.
    void enterLiveSession();
    void exitLiveSession();

    // Recording controls.
    [[nodiscard]] bool     startRecording();
    [[nodiscard]] bool     toggleRecordingPause();
    [[nodiscard]] bool     stopRecordingAndSave();
    [[nodiscard]] bool     isRecording() const noexcept;
    [[nodiscard]] bool     isRecordingPaused() const noexcept;
    [[nodiscard]] int      recordedTicks() const noexcept;
    [[nodiscard]] uint64_t recordedPacketCount() const noexcept;

    void onGameTick(int tickDelta, uint32_t packetsThisTick);
    void tickFrame(float dtSeconds);

    // Replay world transition status for overlay toast.
    [[nodiscard]] bool        isReplayWorldTransitioning() const noexcept;
    [[nodiscard]] std::string replayWorldStatusBanner() const;

    // ports::IReplaySession: Lifecycle
    [[nodiscard]] bool                  start(std::filesystem::path const& filePath) override;
    void                                requestStop() override;
    [[nodiscard]] bool                  requestReloadCurrentReplay(int restoreTick) override;
    [[nodiscard]] bool                  isActive() const noexcept override;
    [[nodiscard]] bool                  hasJoinedReplayWorld() const noexcept override;
    [[nodiscard]] bool                  isReplayWorldReady() const override;
    [[nodiscard]] std::filesystem::path getReplayFilePath() const override;
    [[nodiscard]] std::string           recordedGameVersion() const override;
    [[nodiscard]] core::format::ReplayCompatibilityReport compatibilityReport() const override;

    // ports::IReplaySession: Playback clock & speed
    [[nodiscard]] bool             isPaused() const override;
    [[nodiscard]] bool             setPaused(bool paused) override;
    [[nodiscard]] int              getCurrentTick() const override;
    [[nodiscard]] int              getAppliedReplayTick() const override;
    [[nodiscard]] int              getTotalTicks() const override;
    [[nodiscard]] float            previewPartialTick() const noexcept override;
    [[nodiscard]] bool             isSeekPending() const noexcept override;
    void                           requestSeek(int tick) override;
    [[nodiscard]] float            getPlaybackSpeed() const override;
    void                           adjustPlaybackSpeed(int direction) override;
    void                           setPlaybackSpeed(float speed) override;
    void                           setClipSpeedScale(float scale) noexcept override;
    [[nodiscard]] std::vector<int> getDimensionTransitionTicks() const override;

    // ports::IReplaySession: Camera / subject / spatial
    void setPreviewFreezeTrack(state::editing::model::FreezeTrack const& track) override;
    [[nodiscard]] std::optional<core::replay::ReplaySampleTime> getEntityRenderSampleTime() const noexcept override;
    [[nodiscard]] std::optional<core::replay::ReplaySampleTime> getCameraRenderSampleTime() const noexcept override;
    [[nodiscard]] std::optional<keyframe::CameraRenderState>
    sampleEntityAnchor(core::replay::ReplaySampleTime const& time, std::string const& choice) const override;
    [[nodiscard]] state::editing::model::Vec3
    clipCameraRay(state::editing::model::Vec3 const& anchor, state::editing::model::Vec3 const& target) const override;
    [[nodiscard]] std::optional<ports::CapturedCameraPose> captureClientCamera() const override;
    [[nodiscard]] ports::OrbitCameraSnapshot               thirdPersonOrbitSnapshot() const override;
    [[nodiscard]] std::string                              userReplaySubjectChoice() const override;
    void                                                   setReplaySubjectChoice(std::string choice) override;
    [[nodiscard]] bool                                     isFollowingRecordedPlayer() const noexcept override;
    void                                                   setFollowRecordedPlayer(bool follow) override;
    [[nodiscard]] bool                                     isFollowThirdPerson() const noexcept override;
    void                                                   setFollowThirdPerson(bool thirdPerson) override;
    void adjustThirdPersonOrbit(float deltaYaw, float deltaPitch, float deltaDistance) override;
    void adjustFreeCamera(float forward, float right, float up, float deltaYaw, float deltaPitch) override;
    void resetThirdPersonOrbit() override;
    void requestParkObserver(keyframe::CameraRenderState const& pose) override;
    void requestTeleportToRecordedPlayer() override;
    [[nodiscard]] std::vector<ports::ReplayPlayerInfo> replayPlayers() const override;
    [[nodiscard]] std::vector<ports::ReplayEntityInfo> replayEntities() const override;

    // ports::IReplaySession: Layout persistence hook
    void saveLayoutPreferences() override;

private:
    enum class ReplayWorldPhase : uint8_t {
        Idle,
        LeavingExistingWorld,
        LaunchingWorld,
        InReplayWorld,
        LeavingReplayWorld,
        DeletingWorld,
    };

    [[nodiscard]] std::filesystem::path replaysDir() const;
    [[nodiscard]] std::string           runtimeGameVersionLocked() const;
    [[nodiscard]] int                   runtimeProtocolVersionLocked() const;
    void                                clearReplayDataLocked();
    void                                seedFreeCameraFromReplayLocked();
    void                                sweepOrphanWorldsIfIdle(AndroidGameBridge const& bridge);

    [[nodiscard]] std::optional<keyframe::CameraRenderState>
    sampleReplayPoseLocked(double tick, std::string_view subject) const;

    mutable std::mutex                      mMutex;
    std::shared_ptr<std::atomic<bool>>      mAlive;
    AndroidGameBridge                       mBridge;
    std::shared_ptr<AndroidReplayData>      mActiveReplay;
    std::filesystem::path                   mActiveReplayPath;

    std::atomic<bool>             mHasActiveReplay{false};
    std::atomic<ReplayWorldPhase> mWorldPhase{ReplayWorldPhase::Idle};
    bool                          mLiveSession{false};

    bool               mPaused{true};
    int                mCurrentTick{0};
    int                mTotalTicks{0};
    float              mPlaybackSpeed{1.0f};
    float              mTickAccumulator{0.0f};
    std::atomic<int>   mCurrentTickAtomic{0};
    std::atomic<float> mPreviewPartialTick{0.0f};
    std::atomic<float> mClipSpeedScale{1.0f};

    std::atomic<bool> mFollowingRecordedPlayer{false};
    std::atomic<bool> mFollowThirdPerson{false};
    std::string       mReplaySubjectChoice;

    float mFreeX{0.0f};
    float mFreeY{72.0f};
    float mFreeZ{0.0f};
    float mFreeYaw{0.0f};
    float mFreePitch{0.0f};
    float mFreeFov{70.0f};

    bool                        mHasAppliedCameraPose{false};
    keyframe::CameraRenderState mLastAppliedCameraPose{};

    float                       mOrbitYaw{0.0f};
    float                       mOrbitPitch{15.0f};
    float                       mOrbitDist{4.0f};
    state::editing::model::Vec3 mOrbitOffset{0.0f, 0.0f, 0.0f};

    std::vector<state::ViewportEntityView> mCachedLiveEntities;

    std::atomic<bool>                  mRecording{false};
    std::atomic<bool>                  mRecordingPaused{false};
    std::atomic<int>                   mRecordedTicks{0};
    std::atomic<uint64_t>              mRecordedPacketCount{0};
    std::vector<AndroidRecordedSample> mRecordedSamples;
    std::vector<AndroidRecordedEntity> mRecordedEntities;
    std::string                        mRecordedWorldName;
    std::string                        mRecordedGameVersion;
    int                                mRecordedProtocolVersion{0};

    bool        mOrphanSweepDone{false};
    std::string mLaunchedReplayWorldId;
    std::string mPendingLaunchLevelName;
    std::string mPendingDeleteWorldId;
    float       mWorldPhaseElapsedSec{0.0f};
    float       mLeaveSettleSec{0.0f};
    float       mLaunchSettleSec{0.0f};
    float       mLeaveGraceSec{0.0f};
    bool        mLaunchCallInFlight{false};
    bool        mLaunchResultReady{false};
    bool        mLaunchResultOk{false};
    std::string mLaunchResultError;
};

} // namespace playback::platform::android
