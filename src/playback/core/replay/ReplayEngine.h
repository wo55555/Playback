#pragma once

#include "playback/core/format/ReplayCompatibility.h"
#include "playback/core/model/CameraKeyframeMode.h"
#include "playback/core/model/FreezeTrack.h"
#include "playback/core/model/SceneVisibility.h"
#include "playback/core/model/Vec3.h"
#include "playback/core/replay/LegacyReplayTypes.h"
#include "playback/core/replay/ReplayArchiveDispatch.h"
#include "playback/core/replay/ReplayCameraController.h"
#include "playback/core/replay/ReplayClock.h"
#include "playback/core/replay/ReplayExportTimelineState.h"
#include "playback/core/replay/ReplayPlaybackClock.h"
#include "playback/core/replay/ReplayWeatherMode.h"
#include "playback/core/replay/WorldDriver.h"
#include "playback/game/Client.h"
#include "playback/ports/IReplaySession.h"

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

namespace playback::exporting {
class ReplayExportService;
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

// Client ticks own replay advancement; updates service world lifecycle and presentation.
class ReplayEngine final : public ports::IReplaySession {
public:
    explicit ReplayEngine(game::Context& context);
    ~ReplayEngine() override;

    [[nodiscard]] ports::ReplaySessionCapabilities capabilities() const noexcept override;
    [[nodiscard]] ports::ServerResourcePackStatus  serverResourcePackStatus() const noexcept override;

    ReplayEngine(ReplayEngine const&)            = delete;
    ReplayEngine& operator=(ReplayEngine const&) = delete;
    ReplayEngine(ReplayEngine&&)                 = delete;
    ReplayEngine& operator=(ReplayEngine&&)      = delete;

    // Optional host callbacks and configuration
    // Non-owning. The platform sets this before use and must detach (pass nullptr) or destroy the service before the
    // engine; the service holds an IReplaySession& back to this engine. Null keeps the inert export defaults.
    void attachExportService(exporting::ReplayExportService* service) noexcept;
    void setLegacyReplayLoader(LegacyReplayLoaderFn fn);
    void setSaveLayoutPreferencesCallback(SaveLayoutPreferencesFn fn);

    // Session lifecycle helpers
    void                               sweepOrphanWorldsIfIdle();
    void                               enterLiveSession();
    void                               exitLiveSession();
    void                               notifyLiveWorldExited() noexcept;
    [[nodiscard]] game::Context&       context() noexcept { return mContext; }
    [[nodiscard]] game::Context const& context() const noexcept { return mContext; }
    [[nodiscard]] WorldDriver&         driver() noexcept { return mDriver; }
    [[nodiscard]] WorldDriver const&   driver() const noexcept { return mDriver; }
    void                               onClientTick(game::TickSample const& sample);
    void                               onClientUpdate(game::ClientUpdateSample const& sample);
    void                               onSessionChanged(game::SessionState const& session);
    void                               openIngress();
    // Call outside ingress callbacks before releasing the context.
    void                                 closeIngress();
    [[nodiscard]] game::IngressCallbacks makeIngressCallbacks();
    void                                 tickClientTick();
    void                                 updateControlPlane();
    void                                 evaluateCameraPresentation();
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

    // ports::IReplaySession: Lifecycle
    [[nodiscard]] bool                              start(std::filesystem::path const& filePath) override;
    void                                            requestStop() override;
    [[nodiscard]] bool                              requestReloadCurrentReplay(int restoreTick) override;
    [[nodiscard]] bool                              isActive() const noexcept override;
    [[nodiscard]] bool                              hasJoinedReplayWorld() const noexcept override;
    [[nodiscard]] bool                              isReplayWorldReady() const override;
    [[nodiscard]] bool                              hasPendingReload() const noexcept override;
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
    void                                          setPreviewFreezeTrack(core::model::FreezeTrack const& track) override;
    [[nodiscard]] std::optional<ReplaySampleTime> getEntityRenderSampleTime() const noexcept override;
    [[nodiscard]] std::optional<ReplaySampleTime> getCameraRenderSampleTime() const noexcept override;
    [[nodiscard]] std::optional<keyframe::CameraRenderState>
    sampleEntityAnchor(ReplaySampleTime const& time, std::string const& choice) const override;
    // Recorded-player eye view at `time`. The keyframe port passes the entity render sample time; an empty pose
    // returns empty. Signature matches exporting::ExportKeyframePorts::sampleRecordedPlayerView.
    [[nodiscard]] std::optional<keyframe::CameraRenderState>
    sampleRecordedPlayerView(ReplaySampleTime const& time) const;
    [[nodiscard]] core::model::Vec3
         clipCameraRay(core::model::Vec3 const& anchor, core::model::Vec3 const& target) const override;
    void setShotSubject(std::optional<std::string> subject) override;
    [[nodiscard]] keyframe::CameraRenderState thirdPersonView(keyframe::CameraRenderState const& eye) const override;
    void                                      publishCompatSnapshot() const override;
    [[nodiscard]] std::optional<ports::CapturedCameraPose> captureClientCamera() const override;
    [[nodiscard]] ports::OrbitCameraSnapshot               thirdPersonOrbitSnapshot() const override;
    [[nodiscard]] std::string                              userReplaySubjectChoice() const override;
    void                                                   setReplaySubjectChoice(std::string choice) override;
    [[nodiscard]] std::optional<int64_t> resolveReplaySubjectRawId(std::string const& choice) const override;
    [[nodiscard]] uint64_t               entityBindingRevision() const override;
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
    void enforceReplayWorldTime(std::optional<float> partialTickOverride = std::nullopt) override;
    void setSolidSky(bool enabled, uint32_t color) noexcept override;
    void applyEntityVisibility(core::model::SceneVisibility const& visibility, uint64_t subjectGeneration) override;
    void clearEntityVisibility() override;
    void invalidateEntityVisibility() noexcept override;

    // ports::IReplaySession: Export pipeline. Forwarded to the attached ReplayExportService; inert while none is set.
    [[nodiscard]] bool                    isExportAvailable() const override;
    [[nodiscard]] bool                    isExportFormatAvailable(exporting::ExportFormat format) const override;
    [[nodiscard]] bool                    isExportActive() const override;
    [[nodiscard]] exporting::ExportStatus exportStatus() const override;
    void                                  setExportRendererAvailable(bool available) override;
    [[nodiscard]] bool                    startExport(
                           exporting::ExportSettings                    settings,
                           state::editing::model::EditorStateExt const& project,
                           std::optional<std::string>                   cameraFallback = std::nullopt
                       ) override;
    void               failExport(exporting::ExportError error, std::string message) override;
    void               cancelExport() override;
    [[nodiscard]] bool pauseExport() override;
    [[nodiscard]] bool resumeExport() override;
    void               resetExport() override;
    void               tickExportBeforeClientUpdate() override;
    void               tickExportDuringGraphics() override;
    void               tickExport() override;

    // ports::IReplaySession: Export timeline. The export driver lives in a session adapter; the engine only
    // owns the shared timeline leaf and the seeks it queues.
    [[nodiscard]] std::optional<keyframe::CameraRenderState> currentCameraViewpoint() const noexcept override;
    [[nodiscard]] std::optional<keyframe::CameraRenderState> exportCameraViewpoint() const noexcept override;
    void setExportCameraViewpoint(std::optional<keyframe::CameraRenderState> viewpoint) noexcept override;
    void updateExportObserver(keyframe::CameraRenderState const& viewpoint) override;
    void setExportCompatCamera(core::model::CameraKeyframeMode mode, std::optional<std::string> subject) override;
    [[nodiscard]] bool                         beginExportTimeline(int startTick) override;
    [[nodiscard]] bool                         beginExportCutSeek(int targetTick, bool forceSnapshot = true) override;
    [[nodiscard]] ports::ReplayExportTickState prepareExportTick(int targetTick) override;
    [[nodiscard]] bool                         finishExportTimelineInitialization() override;
    void                                       endExportTimeline() override;
    [[nodiscard]] bool                         isDimensionTransitionPending() const noexcept override;
    [[nodiscard]] bool                         isReadyForExport() const override;

    [[nodiscard]] bool replayHasServerResourcePacks() const noexcept override;
    [[nodiscard]] bool loadedWithServerResourcePacksDisabled() const noexcept override;

    // ports::IReplaySession: Preview audio & layout persistence hook
    void                setPreviewClipMuted(bool muted) noexcept override;
    [[nodiscard]] float previewAudioVolume() const noexcept override;
    [[nodiscard]] bool  isPreviewAudioMuted() const noexcept override;
    void                updateExternalAudioPreview(
                       state::editing::model::EditorStateExt const& project,
                       long double                                  replayTick,
                       bool                                         playing,
                       bool                                         seeking,
                       bool                                         exporting,
                       float                                        masterVolume,
                       bool                                         masterMuted
                   ) override;
    void stopExternalAudioPreview() override;
    void saveLayoutPreferences() override;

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
        std::vector<ports::ReplayPlayerInfo>       players;
        std::vector<ports::ReplayEntityInfo>       entities;
        std::vector<WorldEntitySnapshot>           worldEntities;
        // A detached sampler: no reader, archive or driver. Readers never retain it past mMutex.
        std::unique_ptr<ReplayArchiveDispatch> poses{std::make_unique<ReplayArchiveDispatch>()};
    };

    void handleSessionChanged(game::SessionState const& session);
    // Owner-only helpers. Never reacquire the owner lock.
    [[nodiscard]] bool startOwned(std::filesystem::path const& filePath);
    [[nodiscard]] bool requireClientTick() const;
    void               notifyPendingSeekOwned();
    void               evaluateCameraPresentationOwned();
    void               stopOwned();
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
    void                              failReplaySession(std::string_view reason);
    [[nodiscard]] MutationGateStatus  gateSnapshotMutation(std::string_view failure);
    [[nodiscard]] MutationGateStatus  gatePendingChunkBoundarySnapshot();
    [[nodiscard]] std::optional<bool> takePauseNotificationLocked() noexcept;
    // Caller holds mMutex. Reads only engine state; world and injection facts come from the caller.
    [[nodiscard]] ReplayExportTimelineSettle
    exportTimelineSettleLocked(ReplayWorldState const& world, bool injectionPending) const;
    // Publish under mMutex without moving the clock. Only the archive owner can start the drain.
    void               queueArchiveSeekLocked(int tick, bool pauseOnLanding, bool exportSeek);
    void               queueExportSeekLocked(int tick, bool forceSnapshot);
    [[nodiscard]] bool exportFollowsRecorderLocked() const;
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

    // Set by the platform. Not owned; null means the export front end stays inert.
    exporting::ReplayExportService* mExportService{nullptr};
    game::Context&                  mContext;
    WorldDriver                     mDriver;
    struct CallbackGate;
    std::shared_ptr<CallbackGate> mIngress;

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
    std::optional<keyframe::CameraRenderState>       mPendingObserverPark;
    std::unique_ptr<ReplayArchiveDispatch>           mDispatch{std::make_unique<ReplayArchiveDispatch>()};
    std::shared_ptr<PublishedDispatchSnapshot const> mPublishedSnapshot{std::make_shared<PublishedDispatchSnapshot>()};
    // Fold source changes into one generation even when a new session restarts its dispatch counter.
    mutable uint64_t mBindingGeneration{0};
    mutable uint64_t mLastDriverBindingRevision{0};

    std::filesystem::path   mReplayFilePath;
    LegacyReplayLoaderFn    mLegacyLoader;
    SaveLayoutPreferencesFn mSaveLayoutFn;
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
    bool                              mLastNotifiedPaused{false};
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

    std::atomic<uint64_t> mSeekFinishCount{0};
    std::atomic<bool>     mActive{false};
    std::atomic<bool>     mLiveSessionAtomic{false};
    std::atomic<bool>     mLiveWorldExitPending{false};
    std::atomic<bool>     mSeekPending{false};
    std::atomic<int>      mPreviewPlayheadTickAtomic{0};
    std::atomic<int>      mAppliedTickAtomic{0};
    std::atomic<bool>     mFollowingRecordedPlayerAtomic{false};
    std::atomic<bool>     mFollowThirdPersonAtomic{false};
};

} // namespace playback::core::replay
