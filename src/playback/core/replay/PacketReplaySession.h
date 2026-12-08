#pragma once

#include "playback/core/format/ReplayCompatibility.h"
#include "playback/core/replay/ReplayCameraController.h"
#include "playback/core/replay/ReplayClock.h"
#include "playback/core/replay/ReplayPacketStreamer.h"
#include "playback/core/replay/ReplayWorldLifecycle.h"
#include "playback/ports/IGameRuntime.h"
#include "playback/ports/IReplaySession.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace playback::core::replay {

struct LegacyReplaySample {
    float tick{0.0f};
    float x{0.0f};
    float y{70.0f};
    float z{0.0f};
    float yaw{0.0f};
    float pitch{0.0f};
    float fov{70.0f};
};

struct LegacyReplayData {
    std::string                          displayName;
    std::string                          gameVersion;
    int                                  protocolVersion{0};
    int                                  totalTicks{0};
    std::vector<LegacyReplaySample>      samples;
    std::vector<ports::ReplayPlayerInfo> players;
    std::vector<ports::ReplayEntityInfo> entities;
    format::ReplayCompatibilityReport    compatibility;
};

using LegacyReplayLoaderFn = std::function<bool(
    std::filesystem::path const& path,
    LegacyReplayData&            outData,
    std::string&                 outError,
    std::string_view             runtimeGameVersion,
    int                          runtimeProtocolVersion
)>;

using SaveLayoutPreferencesFn = std::function<void()>;

// Platform-independent replay session composing ReplayClock, ReplayCameraController,
// ReplayWorldLifecycle, and ReplayPacketStreamer over ports::IGameRuntime.
class PacketReplaySession final : public ports::IReplaySession {
public:
    explicit PacketReplaySession(ports::IGameRuntime& runtime);
    ~PacketReplaySession() override;

    PacketReplaySession(PacketReplaySession const&)            = delete;
    PacketReplaySession& operator=(PacketReplaySession const&) = delete;
    PacketReplaySession(PacketReplaySession&&)                 = delete;
    PacketReplaySession& operator=(PacketReplaySession&&)      = delete;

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

    // ports::IReplaySession: Layout persistence hook
    void saveLayoutPreferences() override;

private:
    void clearSessionStateLocked() noexcept;
    void syncAtomicsLocked() noexcept;
    [[nodiscard]] std::optional<keyframe::CameraRenderState>
    sampleEntityAnchorLocked(ReplaySampleTime const& time, std::string_view choice) const;

    ports::IGameRuntime& mRuntime;

    mutable std::mutex     mMutex;
    ReplayClock            mClock;
    ReplayCameraController mCamera;
    ReplayWorldLifecycle   mLifecycle;
    ReplayPacketStreamer   mStreamer;

    std::filesystem::path                   mReplayFilePath;
    LegacyReplayLoaderFn                    mLegacyLoader;
    SaveLayoutPreferencesFn                 mSaveLayoutFn;
    int32_t                                 mWorldPlatformId{2};
    bool                                    mLiveSession{false};
    bool                                    mFullscreenNativeControl{false};
    bool                                    mHasLegacyData{false};
    LegacyReplayData                        mLegacyData;
    std::vector<ports::WorldEntitySnapshot> mCachedLiveEntities;
    std::string                             mRecordedGameVersion;
    format::ReplayCompatibilityReport       mCompatibilityReport{};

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
