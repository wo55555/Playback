#pragma once

#include "playback/core/format/ReplayCompatibility.h"
#include "playback/core/replay/GameRuntimeReplayBackend.h"
#include "playback/core/replay/LegacyReplayTypes.h"
#include "playback/core/replay/ReplayArchiveDispatch.h"
#include "playback/core/replay/ReplayCameraController.h"
#include "playback/core/replay/ReplayClock.h"
#include "playback/core/replay/ReplayWeatherMode.h"
#include "playback/ports/IGameRuntime.h"
#include "playback/ports/IReplayBackend.h"
#include "playback/ports/IReplaySession.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace playback::core::replay {

// Unified platform-independent replay engine implementing ports::IReplaySession
// over ReplayClock, ReplayCameraController, ReplayArchiveDispatch, and ports::IReplayBackend.
class ReplayEngine final : public ports::IReplaySession {
public:
    explicit ReplayEngine(ports::IReplayBackend& backend);
    explicit ReplayEngine(ports::IGameRuntime& runtime);
    ~ReplayEngine() override;

    ReplayEngine(ReplayEngine const&)            = delete;
    ReplayEngine& operator=(ReplayEngine const&) = delete;
    ReplayEngine(ReplayEngine&&)                 = delete;
    ReplayEngine& operator=(ReplayEngine&&)      = delete;

    // Optional host callbacks and configuration
    void setLegacyReplayLoader(LegacyReplayLoaderFn fn);
    void setSaveLayoutPreferencesCallback(SaveLayoutPreferencesFn fn);
    void setWorldPlatformId(int32_t platformId) noexcept;

    // Session lifecycle helpers
    void sweepOrphanWorldsIfIdle();
    void enterLiveSession();
    void exitLiveSession();
    void tickFrame(float dtSeconds);
    void setFullscreenNativeControl(bool enabled, bool suppressTimelinePreview = false) noexcept;

    [[nodiscard]] bool                                    isReplayWorldTransitioning() const noexcept;
    [[nodiscard]] std::string                             replayWorldStatusBanner() const;
    [[nodiscard]] std::vector<ports::WorldEntitySnapshot> snapshotReplayWorldEntities() const;

    // ports::IReplaySession: Lifecycle
    [[nodiscard]] bool                              start(std::filesystem::path const& filePath) override;
    void                                            requestStop() override;
    [[nodiscard]] bool                              requestReloadCurrentReplay(int restoreTick) override;
    [[nodiscard]] bool                              isActive() const noexcept override;
    [[nodiscard]] bool                              hasJoinedReplayWorld() const noexcept override;
    [[nodiscard]] bool                              isReplayWorldReady() const override;
    [[nodiscard]] std::filesystem::path             getReplayFilePath() const override;
    [[nodiscard]] std::string                       recordedGameVersion() const override;
    [[nodiscard]] format::ReplayCompatibilityReport compatibilityReport() const override;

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
    [[nodiscard]] std::optional<ReplaySampleTime> getEntityRenderSampleTime() const noexcept override;
    [[nodiscard]] std::optional<ReplaySampleTime> getCameraRenderSampleTime() const noexcept override;
    [[nodiscard]] std::optional<keyframe::CameraRenderState>
    sampleEntityAnchor(ReplaySampleTime const& time, std::string const& choice) const override;
    [[nodiscard]] state::editing::model::Vec3
    clipCameraRay(state::editing::model::Vec3 const& anchor, state::editing::model::Vec3 const& target) const override;
    [[nodiscard]] std::optional<ports::CapturedCameraPose> captureClientCamera() const override;
    [[nodiscard]] ports::OrbitCameraSnapshot               thirdPersonOrbitSnapshot() const override;
    [[nodiscard]] std::string                              userReplaySubjectChoice() const override;
    void                                                   setReplaySubjectChoice(std::string choice) override;
    [[nodiscard]] std::optional<int64_t> resolveReplaySubjectRawId(std::string const& choice) const override;
    [[nodiscard]] bool                   isFollowingRecordedPlayer() const noexcept override;
    void                                 setFollowRecordedPlayer(bool follow) override;
    [[nodiscard]] bool                   isFollowThirdPerson() const noexcept override;
    void                                 setFollowThirdPerson(bool thirdPerson) override;
    void adjustThirdPersonOrbit(float deltaYaw, float deltaPitch, float deltaDistance) override;
    void adjustFreeCamera(float forward, float right, float up, float deltaYaw, float deltaPitch) override;
    void resetThirdPersonOrbit() override;
    void requestParkObserver(keyframe::CameraRenderState const& pose) override;
    void requestTeleportToRecordedPlayer() override;
    [[nodiscard]] std::vector<ports::ReplayPlayerInfo> replayPlayers() const override;
    [[nodiscard]] std::vector<ports::ReplayEntityInfo> replayEntities() const override;

    // ports::IReplaySession: World environment & entity visibility
    void setTimeOfDayOverride(std::optional<double> ticks) noexcept override;
    void setWeatherOverride(ReplayWeatherMode mode) noexcept override;
    void setSolidSky(bool enabled, uint32_t color) noexcept override;
    void applyEntityVisibility(
        state::editing::model::SceneVisibility const& visibility,
        uint64_t                                      subjectGeneration
    ) override;
    void clearEntityVisibility() override;
    void invalidateEntityVisibility() noexcept override;

    [[nodiscard]] bool replayHasServerResourcePacks() const noexcept override;
    [[nodiscard]] bool loadedWithServerResourcePacksDisabled() const noexcept override;

    // ports::IReplaySession: Layout persistence hook
    void saveLayoutPreferences() override;

private:
    void clearSessionStateLocked() noexcept;
    void syncAtomicsLocked() noexcept;
    [[nodiscard]] std::optional<keyframe::CameraRenderState>
    sampleEntityAnchorLocked(ReplaySampleTime const& time, std::string_view choice) const;

    std::unique_ptr<GameRuntimeReplayBackend> mOwnedRuntimeBackend;
    ports::IReplayBackend&                    mBackend;
    ports::IGameRuntime*                      mRuntime{nullptr};

    mutable std::mutex     mMutex;
    ReplayClock            mClock;
    ReplayCameraController mCamera;
    ReplayArchiveDispatch  mDispatch;

    std::filesystem::path                   mReplayFilePath;
    LegacyReplayLoaderFn                    mLegacyLoader;
    SaveLayoutPreferencesFn                 mSaveLayoutFn;
    int32_t                                 mWorldPlatformId{2};
    bool                                    mLiveSession{false};
    bool                                    mFullscreenNativeControl{false};
    bool                                    mSnapshotPrimed{false};
    bool                                    mSawWorldActive{false};
    std::optional<int>                      mPendingSeekTick;
    bool                                    mHasLegacyData{false};
    LegacyReplayData                        mLegacyData;
    std::vector<ports::WorldEntitySnapshot> mCachedLiveEntities;
    std::string                             mRecordedGameVersion;
    format::ReplayCompatibilityReport       mCompatibilityReport{};
    bool                                    mReplayHasServerResourcePacks{false};
    bool                                    mLoadedWithServerResourcePacksDisabled{false};

    std::atomic<bool>  mActive{false};
    std::atomic<bool>  mLiveSessionAtomic{false};
    std::atomic<bool>  mSeekPending{false};
    std::atomic<int>   mCurrentTickAtomic{0};
    std::atomic<int>   mAppliedTickAtomic{0};
    std::atomic<float> mPreviewPartialTickAtomic{0.0f};
    std::atomic<bool>  mFollowingRecordedPlayerAtomic{false};
    std::atomic<bool>  mFollowThirdPersonAtomic{false};
};

} // namespace playback::core::replay
