#pragma once

#include "playback/core/replay/EntityVisibilityDiff.h"
#include "playback/core/replay/PacketStreamer.h"
#include "playback/core/replay/ReplayEnvironmentObserver.h"
#include "playback/core/replay/ReplayScoreboardTracker.h"
#include "playback/core/replay/ReplayScreenPreviewState.h"
#include "playback/core/replay/WorldDriverTypes.h"
#include "playback/core/replay/WorldSync.h"
#include "playback/game/View.h"
#include "playback/ports/IReplaySession.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace playback::core::replay {

// The game thread owns world mutations. The context outlives the driver and its stream.
class WorldDriver final {
public:
    // WorldDriver.cpp: archive and world lifetime.
    explicit WorldDriver(game::Context& context);
    ~WorldDriver();
    WorldDriver(WorldDriver const&)            = delete;
    WorldDriver& operator=(WorldDriver const&) = delete;
    WorldDriver(WorldDriver&&)                 = delete;
    WorldDriver& operator=(WorldDriver&&)      = delete;

    [[nodiscard]] game::Context&                  context() noexcept { return mContext; }
    [[nodiscard]] game::Context const&            context() const noexcept { return mContext; }
    [[nodiscard]] WorldSync&                      sync() noexcept { return mSync; }
    [[nodiscard]] WorldSync const&                sync() const noexcept { return mSync; }
    [[nodiscard]] PacketStreamer&                 streamer() noexcept { return mStreamer; }
    [[nodiscard]] PacketStreamer const&           streamer() const noexcept { return mStreamer; }
    [[nodiscard]] ReplayCapabilities              capabilities() const noexcept;
    [[nodiscard]] ports::ServerResourcePackStatus serverResourcePackStatus() const noexcept;
    [[nodiscard]] ReplayWorldState                worldState() const;
    [[nodiscard]] bool                            hasJoinedReplayWorld() const noexcept;
    void                                          resetWorldLifecycle();
    void                                          setPacketCaptureEnabled(bool enabled);
    void               setDimensionPollTime(std::optional<WorldSync::TimePoint> now) noexcept;
    [[nodiscard]] bool dimensionTransitionFailed() const noexcept;
    [[nodiscard]] bool onArchiveOpened(ReplayArchiveContext const& archive, std::string* error = nullptr);
    [[nodiscard]] bool hasPendingReload() const noexcept;
    [[nodiscard]] bool
    schedulePendingReload(std::filesystem::path const& path, int restoreTick, std::string* error = nullptr);
    [[nodiscard]] std::optional<WorldSync::PendingReload>
    takePendingReload(std::optional<PendingReloadInputs> menu = std::nullopt, PendingReloadAction* action = nullptr);
    [[nodiscard]] bool reloadReplayResourcePacks(std::filesystem::path const& path, std::string* error = nullptr);
    void               sweepOrphanWorldsIfIdle();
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
    [[nodiscard]] InjectionDrainStatus
                       drainPendingInjection(std::optional<WorldSync::TimePoint> deadline, bool isExportSeek);
    [[nodiscard]] bool chunkInjectionHoldsReplay() const noexcept;
    [[nodiscard]] bool isReplaySettled() const;
    [[nodiscard]] bool isSeekDrainPending() const noexcept;
    void               cancelSeekDrain() noexcept;
    void               setBulkSeekMode(bool active);
    void               clearPendingDispatches();
    [[nodiscard]] MutationGateStatus prepareMutationForSnapshot();
    [[nodiscard]] MutationGateStatus prepareMutationForSeek(int targetTick, bool fastForward);
    [[nodiscard]] bool               canRedirectSeekInPlace(int newTargetTick, bool duringChunkInjection) const;
    void                             onSeekRedirectedInPlace(int newTargetTick, bool duringChunkInjection);
    [[nodiscard]] bool               onSeekWindowEntered(int currentTick, int targetTick, bool exportSeek);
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
    void applyGamePacket(uint16_t packetId, std::string_view payload);
    void applyLocalPlayerPayload(std::string_view payload);
    void beginDimensionChange(int32_t dimensionId);
    void supplyTerrainChunks(std::span<format::SerializedPacket const> packets);
    // True acknowledges this column for archive terrain coverage only after queue admission.
    bool               supplyTerrainChunks(format::PersistentChunkColumn const& column);
    bool               applyPersistentChunk(std::string_view payload);
    void               applyPersistentBlockUpdates(format::PersistentBlockUpdates const& batch);
    void               applyPersistentBlockUpdate(format::PersistentBlockUpdateEntry const& entry);
    void               applyPersistentItemUpdate(format::PersistentItemUpdateEntry const& entry);
    void               applyEntityMoveSample(format::EntityMoveSample const& sample);
    void               applyEntityMoves(std::span<format::EntityMoveSample const> moves);
    void               setAudioListenerSample(AudioListenerSample const& sample);
    [[nodiscard]] bool shouldDispatchMemorySounds() const noexcept;
    void               dispatchMemorySound(ReplayMemorySoundEvent const& event);
    void               dispatchModRecord(ReplayModRecordEvent const& event);
    void               onMemorySound(ReplayMemorySoundEvent const& event) { dispatchMemorySound(event); }
    void               onModData(ReplayModRecordEvent const& event) { dispatchModRecord(event); }
    [[nodiscard]] std::vector<WorldEntitySnapshot> queryWorldEntities() const;
    [[nodiscard]] uint64_t                         entityBindingRevision() const;
    void mergeCompatibilityStats(format::ReplayCompatibilityReport& report) const;
    void publishCompatSnapshot() const;

    // WorldDriverPresentation.cpp: camera, follow, visibility and screen preview.
    [[nodiscard]] LivePoseSample readLivePose() const;
    void                         clearCameraOverride();
    void                         setThirdPerson(bool enabled);
    void                         setHudHidden(bool hidden);
    void                         syncNativeFollowPresentation(
                                std::optional<int64_t> subjectId,
                                bool                   followActive,
                                bool                   followingRecorder,
                                bool                   thirdPerson
                            );
    [[nodiscard]] std::optional<keyframe::CameraRenderState>
         sampleNativeEntityAnchorFallback(ReplaySampleTime const& time, int64_t actorId) const;
    void onLocalViewSamples(std::span<ReplayLocalViewSample const> samples);
    void onLocalCameraOffset(ReplayCameraOffsetEvent const& event);
    void onExportCompatCameraChanged(model::CameraKeyframeMode mode, std::optional<std::string_view> subject);
    void setObserverPose(keyframe::CameraRenderState const& pose);
    [[nodiscard]] std::optional<ports::CapturedCameraPose> captureClientCamera() const;
    [[nodiscard]] model::Vec3 clipCameraRay(model::Vec3 const& anchor, model::Vec3 const& target) const;
    void                      moveExportObserver(keyframe::CameraRenderState const& pose);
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
    // WorldDriverPresentation.cpp: synchronous game-thread preview helpers.
    void               resetNativeFollowPresentation();
    void               resetScreenPreview();
    void               trackScreenPacket(uint16_t packetId, std::string_view payload);
    [[nodiscard]] bool canOpenScreenPreview() const;
    void               openScreenPreview(RecordedScreen const& screen);
    bool               closeScreenPreview();
    void               tickScreenPreview();

    // WorldDriverEnvironment.cpp: restore provider overrides before leaving the world.
    void resetEnvironment();

    // WorldDriver.cpp: shared helpers and state.
    void                              report(game::Status const& status) const;
    [[nodiscard]] game::WorldGuard    activeGuard() const;
    void                              releaseSession();
    void                              resetDimensionState();
    WorldSync::DimensionEnsureOutcome ensureDimension(int32_t dimensionId, std::optional<LivePoseSample> pose);
    [[nodiscard]] bool                nativeChunksAvailable() const noexcept;
    void                              discardQueuedDispatches();
    void                              clearPendingPersistentOps();
    void                              flushPendingPersistentOps();
    void                              resetSeekState();
    void                              finishSeekDrainIfSettled();
    [[nodiscard]] bool                shouldFreezeLevel() const noexcept;
    void                              syncLevelSimPause(bool freeze);

    game::Context&                               mContext;
    WorldSync                                    mSync;
    PacketStreamer                               mStreamer;
    ReplayScoreboardTracker                      mScoreboardTracker;
    ReplayScreenPreviewState                     mScreenPreviewState;
    EntityVisibilityDiff                         mEntityVisibility;
    ReplayEnvironmentState                       mEnvironment;
    ReplayEnvironmentObserver                    mEnvironmentObserver{mEnvironment};
    bool                                         mSolidSky{};
    uint32_t                                     mSolidSkyColor{};
    bool                                         mHideParticles{};
    std::optional<game::FollowPresentationState> mNativeFollow;
    std::optional<ReplayCameraOffsetEvent>       mLocalCameraOffset;
    std::vector<ReplayLocalViewSample>           mLocalViewSamples;
    model::CameraKeyframeMode                    mExportCameraMode{};
    std::optional<std::string>                   mExportCameraSubject;
    bool                                         mHudHidden{};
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
    bool                                         mNativeSnapshotPending{};
    bool                                         mBulkSeekMode{};
    bool                                         mIsPaused{};
    bool                                         mLevelSimFrozen{};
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
    struct PersistentOp {
        game::WorldGuard                                                                           guard;
        std::variant<std::vector<game::PersistentBlockUpdateData>, game::PersistentItemUpdateData> data;
    };
    std::vector<PersistentOp> mPendingPersistentOps;
    uint32_t                  mDroppedPackets{};
    uint32_t                  mDroppedFrames{};
    uint32_t                  mDroppedBlocks{};
    uint32_t                  mDroppedItems{};
};

} // namespace playback::core::replay
