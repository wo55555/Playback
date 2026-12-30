#pragma once

#include "playback/core/format/ReplayCompatibility.h"
#include "playback/core/model/BlockOverride.h"
#include "playback/core/model/CameraKeyframeMode.h"
#include "playback/core/model/FreezeTrack.h"
#include "playback/core/model/SceneVisibility.h"
#include "playback/core/model/Vec3.h"
#include "playback/core/replay/LegacyReplayLoader.h"
#include "playback/core/replay/PreviewFramePolicy.h"
#include "playback/core/replay/ReplayArchiveDispatch.h"
#include "playback/core/replay/ReplayCameraController.h"
#include "playback/core/replay/ReplayClock.h"
#include "playback/core/replay/ReplayExportTimelineState.h"
#include "playback/core/replay/ReplayPlaybackClock.h"
#include "playback/core/replay/ReplayTypes.h"
#include "playback/core/replay/ReplayWeatherMode.h"
#include "playback/core/replay/WorldDriver.h"
#include "playback/game/PlatformHost.h"
#include "playback/game/caps/CameraPresentationCap.h"
#include "playback/game/caps/PacketBridgeCap.h"
#include "playback/game/caps/SessionCap.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace playback::state::editing::model {
struct EditorStateExt;
}

namespace playback::core::replay {

struct ObserverRenderSnapshot {
    bool                                       followViewActive{false};
    std::optional<int64_t>                     effectiveSubjectId;
    bool                                       followingRecorder{false};
    bool                                       thirdPerson{false};
    std::optional<keyframe::CameraRenderState> evaluatedCamera;
    std::optional<keyframe::CameraRenderState> eyeAnchor;
    bool                                       parkPending{false};
    uint64_t                                   bindingRevision{0};
    bool                                       waitingForScreenClose{false};
};

struct DegradedFollowKey {
    uint64_t               sessionId{0};
    int                    dimensionId{0};
    uint64_t               bindingRevision{0};
    std::optional<int64_t> subjectId;
    uint64_t               runtimeId{0};
    bool                   followActive{false};
    bool                   followingRecorder{false};
    bool                   thirdPerson{false};
    bool                   paused{false};
    uint64_t               seekFinishCount{0};

    bool operator==(DegradedFollowKey const&) const = default;
};

struct DegradedFollowRetryState {
    static constexpr uint32_t kMaxRetries = 3;

    struct Decision {
        bool skip{false};
        bool retryDue{false};
    };

    std::optional<DegradedFollowKey>      key;
    std::chrono::steady_clock::time_point retryAt{};
    uint32_t                              retries{0};

    static constexpr std::chrono::seconds retryDelay(uint32_t attempt) noexcept {
        // 1s -> 2s -> 4s backoff for transient follow failures on the same binding.
        return std::chrono::seconds{uint64_t{1} << attempt};
    }

    void reset() noexcept {
        key.reset();
        retryAt = {};
        retries = 0;
    }

    [[nodiscard]] Decision evaluate(
        DegradedFollowKey const& followKey, std::chrono::steady_clock::time_point now
    ) const noexcept {
        if (key != followKey) return {};
        if (retries < kMaxRetries && retryAt != std::chrono::steady_clock::time_point{} && now >= retryAt) {
            return {.skip = false, .retryDue = true};
        }
        return {.skip = true, .retryDue = false};
    }

    void recordOutcome(
        DegradedFollowKey const&              followKey,
        bool                                  degraded,
        bool                                  retryDue,
        std::chrono::steady_clock::time_point now
    ) noexcept {
        if (!degraded) {
            reset();
        } else if (key != followKey) {
            key     = followKey;
            retries = 0;
            retryAt = now + retryDelay(0);
        } else if (retryDue) {
            ++retries;
            retryAt = retries < kMaxRetries ? now + retryDelay(retries) : std::chrono::steady_clock::time_point{};
        }
    }
};

// Client ticks own replay advancement; updates service world lifecycle only.
class Replayer final {
public:
    explicit Replayer(game::IPlatformHost& host);
    explicit Replayer(game::Context& context);
    ~Replayer();

    [[nodiscard]] ReplaySessionCapabilities capabilities() const noexcept;
    [[nodiscard]] ServerResourcePackStatus  serverResourcePackStatus() const noexcept;

    Replayer(Replayer const&)            = delete;
    Replayer& operator=(Replayer const&) = delete;
    Replayer(Replayer&&)                 = delete;
    Replayer& operator=(Replayer&&)      = delete;

    void setLegacyReplayLoader(LegacyReplayLoaderFn fn);

    // Session lifecycle helpers
    void                                 sweepOrphanWorldsIfIdle();
    void                                 enterLiveSession();
    void                                 exitLiveSession();
    void                                 notifyLiveWorldExited() noexcept;
    [[nodiscard]] game::IPlatformHost&       host() noexcept { return mHost; }
    [[nodiscard]] game::IPlatformHost const& host() const noexcept { return mHost; }
    [[nodiscard]] game::Context&         context() noexcept { return mHost.context(); }
    [[nodiscard]] game::Context const&   context() const noexcept { return mHost.context(); }
    void                                 onTick(game::TickSample const& sample);
    void                                 onPacket(game::PacketView const& packet);
    [[nodiscard]] bool                   observerSyncPending() const noexcept;
    [[nodiscard]] game::Presentation     presentation() const;
    [[nodiscard]] game::Status           present(game::WorldGuard guard, game::Presentation const& value);
    [[nodiscard]] game::Status           setOfflineGate(bool gated, std::optional<std::uint64_t> grantTick);
    [[nodiscard]] game::Status           shutdown();
    void                                 onClientUpdate(game::ClientUpdateSample const& sample);
    void                                 onSessionChanged(game::SessionState const& session);
    void                                 evaluateCameraPresentation();
    void                                 noteUserCameraTakeover() noexcept;
    [[nodiscard]] ObserverRenderSnapshot observerRenderSnapshot() const;
    [[nodiscard]] uint64_t               seekFinishCount() const noexcept;
    void setFullscreenNativeControl(bool enabled, bool suppressTimelinePreview = false) noexcept;

    [[nodiscard]] bool                             isReplayWorldTransitioning() const noexcept;
    [[nodiscard]] std::string                      replayWorldStatusBanner() const;
    [[nodiscard]] std::vector<WorldEntitySnapshot> snapshotReplayWorldEntities() const;

    [[nodiscard]] ReplayExportTimelinePhase exportPhase() const noexcept;
    [[nodiscard]] bool                      isExportSeekRequested() const noexcept;
    [[nodiscard]] int                       activeSeekTarget() const noexcept;
    [[nodiscard]] int                       currentChunkIndex() const noexcept;
    [[nodiscard]] bool                      hasPendingChunkBoundary() const noexcept;
    [[nodiscard]] bool                      hasDeferredSnapshot() const noexcept;
    [[nodiscard]] bool                      isWaitingForScreenClose() const noexcept;
    [[nodiscard]] bool                      isSeekDrainPending() const noexcept;
    // Game-thread only — copy into immutable ControlSnapshot before cross-thread reads.
    [[nodiscard]] WorldDriverTelemetry worldDriverTelemetry() const { return mDriver.telemetry(); }
    // Game-thread only.
    [[nodiscard]] WorldSync::Phase worldSyncPhase() const noexcept { return mDriver.sync().phase(); }

    // Lifecycle
    [[nodiscard]] bool                              start(std::filesystem::path const& filePath);
    void                                            requestStop();
    [[nodiscard]] bool                              requestReloadCurrentReplay(int restoreTick);
    [[nodiscard]] bool                              isActive() const noexcept;
    [[nodiscard]] bool                              isLiveSession() const noexcept;
    [[nodiscard]] bool                              hasJoinedReplayWorld() const noexcept;
    [[nodiscard]] bool                              isReplayWorldReady() const;
    [[nodiscard]] bool                              hasPendingReload() const noexcept;
    [[nodiscard]] std::filesystem::path             getReplayFilePath() const;
    [[nodiscard]] std::string                       recordedGameVersion() const;
    [[nodiscard]] format::ReplayCompatibilityReport compatibilityReport() const;

    // Playback clock & speed
    [[nodiscard]] bool             isPaused() const;
    [[nodiscard]] bool             setPaused(bool paused);
    [[nodiscard]] int              getCurrentTick() const;
    [[nodiscard]] int              appliedTick() const noexcept;
    [[nodiscard]] int              getTotalTicks() const;
    [[nodiscard]] float            previewPartialTick() const noexcept;
    [[nodiscard]] LiveRenderClockState liveRenderClock() const noexcept;
    [[nodiscard]] bool             isSeekPending() const noexcept;
    void                           requestSeek(int tick);
    [[nodiscard]] float            getPlaybackSpeed() const;
    void                           adjustPlaybackSpeed(int direction);
    void                           setPlaybackSpeed(float speed);
    void                           setClipSpeedScale(float scale) noexcept;
    [[nodiscard]] std::vector<int> getDimensionTransitionTicks() const;

    // Camera / subject / spatial
    void                                          setPreviewFreezeTrack(core::model::FreezeTrack const& track);
    [[nodiscard]] std::optional<ReplaySampleTime> getEntityRenderSampleTime() const noexcept;
    [[nodiscard]] std::optional<ReplaySampleTime> getCameraRenderSampleTime() const noexcept;
    [[nodiscard]] std::optional<keyframe::CameraRenderState>
    sampleEntityAnchor(ReplaySampleTime const& time, std::string const& choice) const;
    // Recorded-player eye view at the entity render sample time.
    [[nodiscard]] std::optional<keyframe::CameraRenderState>
    sampleRecordedPlayerView(ReplaySampleTime const& time) const;
    [[nodiscard]] std::optional<keyframe::CameraRenderState>
    sampleManualFollowCamera(ReplaySampleTime const& time, int64_t subjectId, bool thirdPerson) const;
    [[nodiscard]] core::model::Vec3
         clipCameraRay(core::model::Vec3 const& anchor, core::model::Vec3 const& target) const;
    void setShotSubject(std::optional<std::string> subject);
    [[nodiscard]] keyframe::CameraRenderState       thirdPersonView(keyframe::CameraRenderState const& eye) const;
    void                                            publishCompatSnapshot() const;
    [[nodiscard]] std::optional<CapturedCameraPose> captureClientCamera() const;
    [[nodiscard]] OrbitCameraSnapshot               thirdPersonOrbitSnapshot() const;
    [[nodiscard]] std::string                       userReplaySubjectChoice() const;
    void                                            setReplaySubjectChoice(std::string choice);
    [[nodiscard]] std::optional<int64_t>            resolveReplaySubjectRawId(std::string const& choice) const;
    [[nodiscard]] uint64_t                          entityBindingRevision() const;
    [[nodiscard]] bool                              timelinePreviewActive() const;
    [[nodiscard]] bool                              isFollowingRecordedPlayer() const noexcept;
    void                                            setFollowRecordedPlayer(bool follow);
    [[nodiscard]] bool                              isFollowThirdPerson() const noexcept;
    void                                            setFollowThirdPerson(bool thirdPerson);
    void adjustThirdPersonOrbit(float deltaYaw, float deltaPitch, float deltaDistance);
    void adjustFreeCamera(
        float forward,
        float right,
        float up,
        float deltaYaw,
        float deltaPitch,
        float deltaRoll = 0.0f,
        bool  resetRoll = false
    );
    void resetThirdPersonOrbit();
    void requestParkObserver(keyframe::CameraRenderState const& pose);
    void requestTeleportToRecordedPlayer();
    [[nodiscard]] std::vector<ReplayPlayerInfo> replayPlayers() const;
    [[nodiscard]] std::vector<ReplayEntityInfo> replayEntities() const;

    // World environment & entity visibility
    void setTimeOfDayOverride(std::optional<double> ticks) noexcept;
    void setWeatherOverride(ReplayWeatherMode mode) noexcept;
    void enforceReplayWorldTime(std::optional<float> partialTickOverride = std::nullopt);
    void setSolidSky(bool enabled, uint32_t color) noexcept;
    void applyEntityVisibility(core::model::SceneVisibility const& visibility, uint64_t subjectGeneration);
    void clearEntityVisibility();
    void invalidateEntityVisibility() noexcept;
    void applyBlockOverrides(core::model::BlockOverrideSet overrides);
    void invalidateBlockOverrides();

    [[nodiscard]] std::optional<keyframe::CameraRenderState> currentCameraViewpoint() const noexcept;
    [[nodiscard]] std::optional<keyframe::CameraRenderState> exportCameraViewpoint() const noexcept;
    void               setExportCameraViewpoint(std::optional<keyframe::CameraRenderState> viewpoint) noexcept;
    // True once this pose and its subject are committed; server movement settles separately.
    bool               updateExportObserver(keyframe::CameraRenderState const& viewpoint);
    void               setExportCompatCamera(core::model::CameraKeyframeMode mode, std::optional<std::string> subject);
    [[nodiscard]] bool beginExportTimeline(int startTick);
    [[nodiscard]] bool beginExportCutSeek(int targetTick, bool forceSnapshot = true);
    [[nodiscard]] ReplayExportTickState prepareExportTick(int targetTick);
    [[nodiscard]] bool                  finishExportTimelineInitialization();
    void                                endExportTimeline();
    [[nodiscard]] bool                  isDimensionTransitionPending() const noexcept;
    [[nodiscard]] bool                  isReadyForExport() const;

    [[nodiscard]] bool replayHasServerResourcePacks() const noexcept;
    [[nodiscard]] bool loadedWithServerResourcePacksDisabled() const noexcept;

    // Preview audio & layout persistence hook
    void                setPreviewClipMuted(bool muted) noexcept;
    [[nodiscard]] float previewAudioVolume() const noexcept;
    [[nodiscard]] bool  isPreviewAudioMuted() const noexcept;
    void                updateExternalAudioPreview(
                       state::editing::model::EditorStateExt const& project,
                       long double                                  replayTick,
                       bool                                         playing,
                       bool                                         seeking,
                       bool                                         exporting,
                       float                                        masterVolume,
                       bool                                         masterMuted
                   );
    void stopExternalAudioPreview();

private:
    struct PublishedDispatchSnapshot {
        bool                                       isOpen{};
        uint64_t                                   dispatchBindingRevision{0};
        int                                        currentChunkIndex{};
        bool                                       hasPendingChunkBoundary{};
        bool                                       hasDeferredSnapshot{};
        bool                                       hasInterruptedTick{};
        bool                                       readersExhausted{};
        int                                        appliedTick{};
        int                                        totalTicks{};
        std::vector<int>                           dimensionTransitionTicks;
        format::ReplayCompatibilityReport          compatibilityReport{};
        std::optional<keyframe::CameraRenderState> initialCameraPose;
        std::vector<ReplayPlayerInfo>              players;
        std::vector<ReplayEntityInfo>              entities;
        std::vector<WorldEntitySnapshot>           worldEntities;
        // A detached sampler: no reader, archive or driver. Readers never retain it past mMutex.
        std::unique_ptr<ReplayArchiveDispatch> poses{std::make_unique<ReplayArchiveDispatch>()};
    };

    // Owner-only helpers. Never reacquire the owner lock.
    [[nodiscard]] bool startOwned(std::filesystem::path const& filePath);
    [[nodiscard]] bool requireClientTick() const;
    void               notifyPendingSeekOwned();
    void               evaluateCameraPresentationOwned();
    void               stopOwned();
    void               endExportTimelineOwned();
    void               restorePresentationOwned();
    bool               drainRequests(game::WorldGuard guard);
    void               tickClientTickOwned();
    [[nodiscard]] bool checkWorldLifecycleOwned(ReplayWorldState const& world);
    void               publishDispatch(bool newSession = false);
    template <class Operation>
    bool mutateDispatch(Operation operation) {
        bool const result = operation(*mDispatch);
        publishDispatch();
        return result;
    }
    void                              clearSessionStateLocked() noexcept;
    void                              syncAtomicsLocked() noexcept;
    void                                                     syncPreviewFreezeLocked() noexcept;
    void                              failReplaySession(std::string_view reason);
    [[nodiscard]] MutationGateStatus  gateSnapshotMutation(std::string_view failure);
    [[nodiscard]] MutationGateStatus  gatePendingChunkBoundarySnapshot();
    [[nodiscard]] std::optional<bool> takePauseNotificationLocked() noexcept;
    [[nodiscard]] std::optional<keyframe::CameraRenderState> parkPausedPreviewLocked();
    void presentPausedPreview(keyframe::CameraRenderState const& pose, float frozenPartial);
    [[nodiscard]] game::ClearCameraMode takeCameraClearModeLocked(CameraClearContext context) noexcept;
    void clearCameraOverrideOwned(CameraClearContext context);
    // Caller holds mMutex. Reads only engine state; world and injection facts come from the caller.
    [[nodiscard]] ReplayExportTimelineSettle
    exportTimelineSettleLocked(ReplayWorldState const& world, bool injectionPending) const;
    // Publish under mMutex without moving the clock. Only the archive owner can start the drain.
    void               queueArchiveSeekLocked(int tick, bool pauseOnLanding, bool exportSeek);
    void               queueExportSeekLocked(int tick, bool forceSnapshot);
    [[nodiscard]] std::optional<int64_t> resolveReplaySubjectRawIdLocked(std::string_view choice) const;
    [[nodiscard]] std::optional<keyframe::CameraRenderState>
                       sampleEntityAnchorLocked(ReplaySampleTime const& time, std::string_view choice) const;
    [[nodiscard]] int  previewWorldTargetTickLocked(int playheadTick) const noexcept;
    [[nodiscard]] bool beginClientTickSeek(
        int          targetTick,
        bool         exportSeek,
        bool         forceSnapshot,
        bool&        outStartedSnapshot,
        std::string* error
    );
    void               finishClientTickSeek();
    [[nodiscard]] bool tryRedirectClientTickSeek(bool duringChunkInjection);

    game::IPlatformHost&              mHost;
    WorldDriver                       mDriver;
    std::optional<game::Presentation> mPreExportPresentation;
    bool                              mShuttingDown{};
    bool                              mShutdownComplete{};

    // Only game-thread sends can confirm indexed admission. Network callbacks append owned bytes for the next tick.
    std::mutex               mRequestMutex;
    game::WorldGuard         mRequestGuard{};
    std::uint64_t            mConnectionId{}, mRequestCount{};
    std::vector<std::string> mRequests;
    std::size_t              mAdmittedRequests{};
    std::size_t              mRequestBytes{};
    bool                     mRequestOverflow{};

    // Writers acquire archive owner before session state. Readers only acquire mMutex.
    mutable std::mutex mArchiveOwnerMutex;
    // Only the archive owner advances the baseline. Seek requests can arrive on other threads.
    std::chrono::steady_clock::time_point            mLastLifecycleTick{std::chrono::steady_clock::now()};
    std::atomic<bool>                                mLifecycleResetRequested{false};
    mutable std::mutex                               mMutex;
    ReplayClock                                      mClock;
    ReplayPlaybackClock                              mClientTickClock;
    ReplayCameraController                           mCamera;
    ObserverRenderSnapshot                           mObserverRenderSnapshot;
    uint64_t                                         mObserverRenderPoseGeneration{0};
    std::optional<keyframe::CameraRenderState>       mPendingObserverPark;
    std::unique_ptr<ReplayArchiveDispatch>           mDispatch{std::make_unique<ReplayArchiveDispatch>()};
    std::shared_ptr<PublishedDispatchSnapshot const> mPublishedSnapshot{std::make_shared<PublishedDispatchSnapshot>()};
    // Fold source changes into one generation even when a new session restarts its dispatch counter.
    mutable uint64_t mBindingGeneration{0};
    mutable uint64_t mLastDriverBindingRevision{0};

    std::filesystem::path   mReplayFilePath;
    LegacyReplayLoaderFn    mLegacyLoader;
    bool                    mLiveSession{false};
    bool                    mFullscreenNativeControl{false};
    bool                    mSnapshotPrimed{false};
    bool                    mSawWorldActive{false};
    bool                    mWorldFailureHandled{false};
    std::optional<int>      mPendingSeekTick;
    // A replacement at the same tick is still a new request. Only the archive owner notifies the driver.
    uint64_t                          mPendingSeekSeq{0};
    uint64_t                          mLastNotifiedSeekSeq{0};
    bool                              mPendingExportSeek{false};
    int                               mPreviewPlayheadTick{0};
    int                               mActiveSeekTarget{-1};
    bool                              mPendingPauseOnLanding{true};
    bool                              mActivePauseOnLanding{true};
    bool                     mLastNotifiedPaused{false};
    float                    mNotifiedTimeScale{1.0f};
    DegradedFollowRetryState mDegradedFollowRetry;
    bool                              mClientTickSeekWindowEntered{false};
    bool                              mClientTickBulkCatchUpActive{false};
    bool                              mClientTickWorldReadyNotified{false};
    bool                              mHasLegacyData{false};
    LegacyReplayData                  mLegacyData;
    std::vector<WorldEntitySnapshot>  mCachedLiveEntities;
    std::string                       mRecordedGameVersion;
    format::ReplayCompatibilityReport mCompatibilityReport{};
    bool                              mReplayHasServerResourcePacks{false};
    bool                              mLoadedWithServerResourcePacksDisabled{false};

    // Export timeline. mExportForceSnapshot stays set until the queued seek is consumed, so a later preview seek
    // cannot inherit the export's snapshot rebuild. mExportFailed latches a failed export seek until the timeline ends.
    ReplayExportTimelineState mExport;
    bool                      mExportForceSnapshot{false};
    bool                      mExportFailed{false};

    enum class PreviewFreeze : uint8_t { None, Easing, Frozen };
    static_assert(std::atomic<PreviewFreeze>::is_always_lock_free);
    std::atomic<PreviewFreeze> mPreviewFreeze{PreviewFreeze::None};

    // A completed seek can revisit the same preview pose after native free flight.
    std::atomic<uint64_t> mSeekFinishCount{0};
    std::atomic<bool>     mActive{false};
    std::atomic<bool>     mUserCameraTakeoverPending{false};
    std::atomic<bool>     mLiveSessionAtomic{false};
    std::atomic<bool>     mLiveWorldExitPending{false};
    std::atomic<bool>     mSeekPending{false};
    std::atomic<int>      mTotalTicksAtomic{0};
    std::atomic<int>      mPreviewPlayheadTickAtomic{0};
    std::atomic<int>      mAppliedTickAtomic{0};
    std::atomic<bool>     mFollowingRecordedPlayerAtomic{false};
    std::atomic<bool>     mFollowThirdPersonAtomic{false};
};

} // namespace playback::core::replay
