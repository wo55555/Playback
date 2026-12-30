#pragma once

#include "playback/core/model/BlockOverride.h"
#include "playback/core/model/CameraKeyframeMode.h"

#include "playback/core/replay/CameraSubjectPolicy.h"
#include "playback/core/replay/ChunkInjectionQueue.h"
#include "playback/core/replay/EntityRenderPoseStore.h"
#include "playback/core/replay/EntityVisibilityDiff.h"
#include "playback/core/replay/ObserverSync.h"
#include "playback/core/replay/PacketStreamer.h"
#include "playback/core/replay/ReplayEnvironmentObserver.h"
#include "playback/core/replay/ReplayScoreboardTracker.h"
#include "playback/core/replay/ReplayScreenPreviewState.h"
#include "playback/core/replay/ReplayTypes.h"
#include "playback/core/replay/WorldDriverTypes.h"
#include "playback/core/replay/WorldSync.h"
#include "playback/game/PlatformHost.h"
#include "playback/game/caps/CameraPresentationCap.h"
#include "playback/game/caps/WorldTypes.h"
#include <map>
#include <memory>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace playback::core::replay {

struct WorldDriverTelemetry {
    // Timing / playback.
    int32_t currentTick{};
    int32_t totalTicks{};
    float   playbackSpeed{1.0f};
    bool    paused{};
    bool    bulkSeekMode{};
    bool    inSnapshot{};
    bool    seekDrainActive{};
    int     seekTargetTick{-1};
    bool    sessionFailed{};
    bool    waitingForScreenClose{};
    bool    replaySettled{};
    bool    chunkInjectionHoldsReplay{};

    // Dropped counters.
    uint32_t droppedPackets{};
    uint32_t droppedFrames{};
    uint32_t droppedBlocks{};
    uint32_t droppedItems{};

    // Queue / override counters.
    std::size_t pendingPersistentOps{};
    std::size_t deferredOverrides{};
    uint32_t    blockOverrideRetries{};
    bool        blockOverrideFailed{};
    bool        blockOverrideExhausted{};

    // Chunk injection summary.
    std::size_t pendingChunkPackets{};
    std::size_t pendingChunkColumns{};
    std::size_t dirtyChunkColumns{};

    // Native terrain observations.
    std::optional<bool>     terrainLoadsPending;
    std::optional<uint64_t> terrainRenderProgress;

    // Screen preview summary.
    std::string topScreen;
    bool        screenOpen{false};
    int         scheduledPopCount{-1};
    bool        replayPreview{false};
    bool        hasActiveScreenPreview{};
    int         screenPreviewTicks{};
    int         screenPreviewTriedOpenTick{-1};
    int         screenPreviewCloseWaitTicks{};
    std::size_t recordedScreenCount{};
};

// The game thread owns world mutations. The context outlives the driver and its stream.
class WorldDriver final {
public:
    // WorldDriver.cpp: archive and world lifetime.
    explicit WorldDriver(game::IPlatformHost& host);
    explicit WorldDriver(game::Context& context);
    ~WorldDriver();
    WorldDriver(WorldDriver const&)            = delete;
    WorldDriver& operator=(WorldDriver const&) = delete;
    WorldDriver(WorldDriver&&)                 = delete;
    WorldDriver& operator=(WorldDriver&&)      = delete;

    [[nodiscard]] game::IPlatformHost&     host() noexcept { return mHost; }
    [[nodiscard]] game::IPlatformHost const& host() const noexcept { return mHost; }
    [[nodiscard]] game::Context&           context() noexcept { return mHost.context(); }
    [[nodiscard]] game::Context const&     context() const noexcept { return mHost.context(); }
    [[nodiscard]] WorldSync&               sync() noexcept { return mSync; }
    [[nodiscard]] WorldSync const&         sync() const noexcept { return mSync; }
    [[nodiscard]] PacketStreamer&          streamer() noexcept { return mStreamer; }
    [[nodiscard]] PacketStreamer const&    streamer() const noexcept { return mStreamer; }
    [[nodiscard]] ReplayCapabilities       capabilities() const noexcept;
    [[nodiscard]] game::Presentation       presentation() const { return mPresentation; }
    [[nodiscard]] game::Status             present(game::WorldGuard, game::Presentation const&);
    [[nodiscard]] bool observerPending() const noexcept {
        return mServerMove->load() || mPendingServerTarget.queued || mObserver->hasPending();
    }
    [[nodiscard]] ReplayWorldState worldState() const;
    [[nodiscard]] bool             hasJoinedReplayWorld() const noexcept;
    void                           resetWorldLifecycle();
    [[nodiscard]] bool             dimensionTransitionFailed() const noexcept;
    [[nodiscard]] bool             onArchiveOpened(ReplayArchiveContext const& archive, std::string* error = nullptr);
    void               enterLiveSession();
    void               exitLiveSession();
    [[nodiscard]] bool enterReplayWorld(ReplayWorldSpec const& spec, std::string* error = nullptr);
    void               leaveReplayWorld();
    void               tickWorldLifecycle(float dtSeconds);
    void               requestStop();
    void               onSessionFailure(std::string_view reason);

    // WorldDriver.cpp: client tick, seek, injection and mutation gates.
    [[nodiscard]] bool                  beginClientTick();
    void                                endClientTick(bool freezeLevel);
    void                                onWorldReady();
    [[nodiscard]] SnapshotPrepareResult prepareSnapshot(int32_t chunkIndex, format::PlaybackSnapshotContext const& ctx);
    [[nodiscard]] ChunkDrainStatus
                       drainPendingInjection(std::optional<WorldSync::TimePoint> deadline, bool isExportSeek);
    [[nodiscard]] bool chunkInjectionHoldsReplay() const noexcept;
    [[nodiscard]] bool isReplaySettled() const;
    [[nodiscard]] bool isSeekDrainPending() const noexcept;
    void               cancelSeekDrain() noexcept;
    void               setBulkSeekMode(bool active);
    void               clearPendingDispatches();
    [[nodiscard]] MutationGateStatus prepareMutationForSnapshot();
    [[nodiscard]] MutationGateStatus prepareMutationForSeek(int targetTick, bool inPlace);
    [[nodiscard]] bool canRedirectSeekInPlace(int newTargetTick, bool duringChunkInjection, bool inPlacePlan = true) const;
    void                             onSeekRedirectedInPlace(int newTargetTick);
    void               beforeSeekCatchUpTick(int currentTick, int targetTick, bool exportSeek, bool bulkCatchUp);
    [[nodiscard]] bool flushSeekLandingChunks();
    void               beforePreviewTickAdvance(int nextTick);
    void               onTickAdvanced(int32_t currentTick, bool bulkSeek);
    void               afterReplayTickAdvanced(bool bulkCatchUp);
    void               holdItemUseBetweenTicks();
    void               onPausedChanged(bool paused);
    void               onPlaybackSpeedChanged(float speed);
    void               onSeekRequested(int targetTick, bool exportSeek, bool forceSnapshot);
    void               onSeekFinished(int landedTick, bool resumeAfterSeek);
    void               onExportTimeline(bool active);
    void               onExportInitFinished();
    [[nodiscard]] bool shouldInterruptCurrentTick() const noexcept;
    void               setSimulationPaused(bool paused);
    void               setSimulationTimeScale(float scale);

    // WorldDriver.cpp: batch and incremental archive dispatch.
    void beginSnapshot(int32_t chunkIndex, format::PlaybackSnapshotContext const& ctx);
    void endSnapshot(int32_t chunkIndex);
    void injectConfigurationPackets(std::span<format::SerializedPacket const> packets);
    void injectSnapshotPackets(
        format::PlaybackSnapshotContext const&    ctx,
        std::span<format::SerializedPacket const> packets,
        std::span<format::SerializedPacket const> configuration = {}
    );
    void injectGamePacket(uint16_t packetId, std::string_view payload, bool isLocalPlayer = false);
    void applyConfigurationPacket(uint16_t packetId, std::string_view payload);
    void applyLocalPlayerPayload(std::string_view payload);
    void beginDimensionChange(int32_t dimensionId);
    void supplyTerrainChunks(std::span<format::SerializedPacket const> packets);
    // True acknowledges this column for archive terrain coverage only after queue admission.
    bool               supplyTerrainChunks(format::PersistentChunkColumn const& column);
    bool               applyPersistentChunk(std::string_view payload);
    void               applyPersistentBlockUpdates(format::PersistentBlockUpdates const& batch);
    void               applyPersistentBlockUpdate(format::PersistentBlockUpdateEntry const& entry);
    void               applyPersistentItemUpdate(format::PersistentItemUpdateEntry const& entry);
    void               setBlockOverrides(model::BlockOverrideSet overrides);
    [[nodiscard]] bool hasBlockOverrides() const noexcept;
    void               reapplyBlockOverrides(bool force = false);
    void               applyEntityMoves(std::span<format::EntityMoveSample const> moves);
    void               queueRecordedCamera(EntityRenderPosition offset, float fov, std::optional<EntityRenderPose> view);
    void               commitEntityPoses(int64_t tick);
    void               onEntityRemoved(int64_t actorUniqueId);
    void               setAudioListenerSample(AudioListenerSample const& sample);
    [[nodiscard]] bool shouldDispatchMemorySounds() const noexcept;
    void               dispatchMemorySound(ReplayMemorySoundEvent const& event);
    void               dispatchModRecord(ReplayModRecordEvent const& event);
    [[nodiscard]] std::vector<WorldEntitySnapshot> queryWorldEntities() const;
    [[nodiscard]] uint64_t                         entityBindingRevision() const;
    void mergeCompatibilityStats(format::ReplayCompatibilityReport& report) const;
    // Game-thread only: reads non-atomic counters, containers, and screen preview state.
    // Phase 2 HTTP must read an immutable value-copied CQRS ControlSnapshot published from
    // the game thread, never call telemetry() directly from another thread.
    [[nodiscard]] WorldDriverTelemetry telemetry() const;
    void publishCompatSnapshot() const;

    // WorldDriverPresentation.cpp: camera, follow, visibility and screen preview.
    [[nodiscard]] LivePoseSample readLivePose() const;
    bool                         clearCameraOverride(game::ClearCameraMode mode = game::ClearCameraMode::ParkAtPose);
    void                         setThirdPerson(bool enabled);
    void                         setHudHidden(bool hidden);
    void                         syncNativeFollowPresentation(
                                std::optional<int64_t> subjectId,
                                bool                   followActive,
                                bool                   followingRecorder,
                                bool                   thirdPerson
                            );
    void onExportCompatCameraChanged(model::CameraKeyframeMode mode, std::optional<std::string_view> subject);
    bool setObserverPose(keyframe::CameraRenderState const& pose, bool force = false, bool* overrideCommitted = nullptr);
    [[nodiscard]] game::Presentation
    pausedPreviewPresentation(keyframe::CameraRenderState const& pose, float frozenPartial) const;
    [[nodiscard]] std::optional<CapturedCameraPose> captureClientCamera() const;
    [[nodiscard]] model::Vec3 clipCameraRay(model::Vec3 const& anchor, model::Vec3 const& target) const;
    bool moveExportObserver(keyframe::CameraRenderState const& pose);
    bool moveExportObserver(
        keyframe::CameraRenderState const& pose, model::CameraKeyframeMode mode, std::optional<int64_t> subjectId
    );
    void               applyEntityVisibility(model::SceneVisibility const& visibility, uint64_t subjectGeneration);
    void               clearEntityVisibility();
    void               invalidateEntityVisibility() noexcept;
    [[nodiscard]] bool isWaitingForScreenClose() const noexcept;
    void               setFollowingRecorder(bool following, bool firstPerson = true);
    void               syncPreviewAfterSeek();

    // WorldDriverEnvironment.cpp: recorded time, weather and sky.
    void enforceReplayWorldTime(std::optional<float> partialTickOverride = std::nullopt);
    void setTimeOfDayOverride(std::optional<double> ticks);
    void setWeatherOverride(ReplayWeatherMode mode);
    void setSolidSky(bool enabled, uint32_t color);

private:
    void observeStartGameType(std::string_view payload);

    // WorldDriverPresentation.cpp: synchronous game-thread preview helpers.
    void               resetNativeFollowPresentation();
    struct SubjectBinding {
        CameraSubjectKind kind;
        uint64_t          runtimeId;
    };
    [[nodiscard]] SubjectBinding resolveSubjectBinding(std::optional<int64_t> subjectId) const;
    [[nodiscard]] game::CameraPose cameraPose(keyframe::CameraRenderState const& pose) const;
    bool applyFollowPresentation(
        game::Presentation next, std::optional<int64_t> subjectId, bool followActive, bool thirdPerson
    );
    void               resetScreenPreview();
    void               trackScreenPacket(uint16_t packetId, std::string_view payload);
    [[nodiscard]] bool canOpenScreenPreview(game::SessionState const& top) const;
    void               openScreenPreview(RecordedScreen const& screen, game::SessionState const& top, bool reopen);
    bool               closeScreenPreview();
    bool               closeScreenPreview(game::SessionState const& top);
    void               tickScreenPreview();

    // WorldDriverEnvironment.cpp: restore provider overrides before leaving the world.
    void               resetEnvironment();
    bool               commit(game::Presentation next);
    bool               setScreenPreview(ActiveScreenPreview const* preview);
    void               resetObserver(game::WorldGuard guard);
    bool               syncObserver(bool force = false, bool clientTick = true);
    void               finishServerObserver();
    bool               flushServerObserver();
    void               cancelTerrain();
    void               cancelTerrainForSnapshot();
    bool               enqueueTerrain(std::vector<ChunkPacket> packets);
    ChunkDispatchHooks chunkHooks(game::WorldGuard guard);

    // WorldDriver.cpp: shared helpers and state.
    struct PendingServerObserverTarget {
        game::WorldGuard     guard;
        ServerObserverColumn column;
        model::Vec3          feet;
        float                yaw{}, pitch{};
        bool                 explicitForce{};
    };

    struct ServerObserverCompletion {
        std::mutex                  mutex;
        uint64_t                    sequence{};
        std::optional<game::Status> result;
    };

    struct ServerObserverState {
        game::WorldGuard                           lastSucceededGuard{};
        std::optional<ServerObserverColumn>        lastSucceededColumn;
        std::optional<PendingServerObserverTarget> inFlight, queued;
        std::shared_ptr<ServerObserverCompletion>  completion;
        uint64_t                                   sequence{};
        unsigned                                   failures{}, retryTicks{};

        void reset() noexcept { *this = {}; }
    };

    void                              report(game::Status const& status) const;
    [[nodiscard]] game::WorldGuard    activeGuard() const;
    void                              releaseSession();
    void                              resetDimensionState();
    WorldSync::DimensionEnsureOutcome ensureDimension(int32_t dimensionId, std::optional<LivePoseSample> pose);
    [[nodiscard]] bool                nativeChunksAvailable() const noexcept;
    void                              discardQueuedDispatches();
    void                              clearPendingPersistentOps();
    void                              flushPendingPersistentOps();
    // Returns false on terminal losses; remaining entries still need retrying.
    bool applyBlockBatch(
        game::WorldGuard guard, std::vector<format::PersistentBlockUpdateEntry>& updates, uint32_t retries, uint32_t limit
    );
    [[nodiscard]] std::vector<format::PersistentBlockUpdateEntry> filterPersistentBlockUpdates(
        int32_t                                             dimensionId,
        std::span<format::PersistentBlockUpdateEntry const> entries
    ) const;
    void                              resetSeekState();
    void                              finishSeekDrainIfSettled();
    [[nodiscard]] bool                shouldFreezeLevel() const noexcept;
    void                              syncLevelSimPause(bool freeze);

    game::IPlatformHost&                         mHost;
    std::shared_ptr<EntityRenderPoseStore>       mEntityPoseStore{std::make_shared<EntityRenderPoseStore>()};
    WorldSync                                    mSync;
    PacketStreamer                               mStreamer;
    ReplayScoreboardTracker                      mScoreboardTracker;
    ReplayScreenPreviewState                     mScreenPreviewState;
    EntityVisibilityDiff                         mEntityVisibility;
    ReplayEnvironmentState                       mEnvironment;
    int32_t                                      mRecordedWorldDefaultGameType{};
    ReplayEnvironmentObserver                    mEnvironmentObserver{mEnvironment};
    bool                                         mSolidSky{};
    uint32_t                                     mSolidSkyColor{};
    game::Presentation                           mPresentation{};
    std::shared_ptr<ObserverSync>                mObserver{std::make_shared<ObserverSync>()};
    std::shared_ptr<std::atomic_bool>            mServerMove{std::make_shared<std::atomic_bool>(false)};
    ServerObserverState                         mPendingServerTarget; // Game thread only.
    uint64_t                                    mServerSequence{};
    game::WorldGuard                             mObserverGuard{}, mTerrainGuard{};
    ChunkInjectionQueue                          mChunks;
    std::map<game::ColumnKey, game::ColumnLease> mPins;
    std::vector<ChunkPacket>                     mSnapshotTerrain;
    uint64_t                                     mTerrainGeneration{};
    model::CameraKeyframeMode                    mExportCameraMode{};
    std::optional<std::string>                   mExportCameraSubject;
    bool                                         mFollowingRecorder{};
    bool                                         mFollowingRecorderFirstPerson{};
    std::atomic<bool>                            mWaitingForScreenClose{};
    bool                                         mLiveSession{};
    bool                                         mModSessionActive{};
    bool                                         mSessionFailed{};
    bool                                         mCrossVersionMode{};
    bool                                         mUsingPersistentChunks{};
    bool                                         mInSnapshot{};
    bool                                         mSnapshotLocalPlayerApplied{};
    bool                                         mBulkSeekMode{};
    bool                                         mIsPaused{};
    bool                                         mSeekIsExport{};
    bool                                         mSeekParticlesStale{};
    bool                                         mExportTimelineActive{};
    bool                                         mExportInitializing{};
    std::atomic<bool>                            mSeekDrainActive{};
    int                                          mSeekTargetTick{-1};
    int32_t                                      mCurrentTick{};
    int32_t                                      mTotalTicks{};
    float                                        mPlaybackSpeed{1.0f};
    std::mutex                                   mAudioListenerMutex;
    AudioListenerSample                          mAudioListenerSample{};
    std::atomic<bool>                            mHasBlockOverrides{false};
    mutable std::mutex                           mBlockOverridesMutex;
    model::BlockOverrideSet                      mBlockOverrides;
    void resetAppliedBlockOverrides() noexcept {
        mAppliedBlockOverridesRevision = 0;
        mAppliedBlockOverridesGuard    = {};
        mBlockOverridesRetryCooldown   = 0;
        mBlockOverridesRetryRevision   = 0;
        mBlockOverridesRetryGuard      = {};
        mBlockOverridesRetries         = 0;
        mBlockOverridesFailed          = false;
        mBlockOverridesExhausted       = false;
        mDeferredOverrides.clear();
    }

    uint64_t                                     mBlockOverridesRevision{0};
    uint64_t                                     mAppliedBlockOverridesRevision{0};
    game::WorldGuard                             mAppliedBlockOverridesGuard{};
    uint32_t                                     mBlockOverridesRetryCooldown{0};
    uint64_t                                     mBlockOverridesRetryRevision{0};
    game::WorldGuard                             mBlockOverridesRetryGuard{};
    uint32_t                                     mBlockOverridesRetries{};
    bool                                         mBlockOverridesFailed{}, mBlockOverridesExhausted{};
    std::vector<format::PersistentBlockUpdateEntry> mDeferredOverrides;
    struct PersistentOp {
        game::WorldGuard                                                                                 guard;
        std::variant<std::vector<format::PersistentBlockUpdateEntry>, format::PersistentItemUpdateEntry> data;
        uint32_t retries{};
    };
    std::vector<PersistentOp> mPendingPersistentOps;
    uint32_t                  mDroppedPackets{};
    uint32_t                  mDroppedFrames{};
    uint32_t                  mDroppedBlocks{};
    uint32_t                  mDroppedItems{};
};

} // namespace playback::core::replay
