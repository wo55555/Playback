#pragma once

#include "playback/core/replay/EntityVisibilityDiff.h"
#include "playback/core/replay/ReplayDimensionCoordinator.h"
#include "playback/core/replay/ReplayPacketStreamer.h"
#include "playback/core/replay/ReplayScoreboardTracker.h"
#include "playback/core/replay/ReplayScreenPreviewState.h"
#include "playback/core/replay/ReplayWorldLifecycle.h"
#include "playback/core/replay/WorldEnvironmentApplier.h"
#include "playback/ports/IGameRuntime.h"
#include "playback/ports/IReplayBackend.h"
#include "playback/ports/IWorldEnvironment.h"
#include "playback/ports/NativeReplayPorts.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

namespace playback::core::replay {

// Platform-independent replay backend adapter bridging ports::IGameRuntime,
// ReplayWorldLifecycle, and ReplayPacketStreamer into ports::IReplayBackend.
class GameRuntimeReplayBackend final : public ports::IReplayBackend {
public:
    explicit GameRuntimeReplayBackend(ports::IGameRuntime& runtime, ports::NativeReplayPorts nativePorts = {});
    ~GameRuntimeReplayBackend() override;

    GameRuntimeReplayBackend(GameRuntimeReplayBackend const&)            = delete;
    GameRuntimeReplayBackend& operator=(GameRuntimeReplayBackend const&) = delete;
    GameRuntimeReplayBackend(GameRuntimeReplayBackend&&)                 = delete;
    GameRuntimeReplayBackend& operator=(GameRuntimeReplayBackend&&)      = delete;

    void                               setNativePorts(ports::NativeReplayPorts ports) noexcept;
    [[nodiscard]] ports::IWorldPicker* worldPicker() const noexcept { return mNativePorts.observerCamera; }
    void                               setTargetGameVersion(std::string_view version) override;
    void                               resetWorldLifecycle() override;
    void                               setPacketCaptureEnabled(bool enabled) override;
    [[nodiscard]] ports::LivePose      readLivePose() const override;
    [[nodiscard]] std::vector<ports::WorldEntitySnapshot> queryWorldEntities() const override;
    [[nodiscard]] uint64_t                                entityBindingRevision() const override;
    void setAudioListenerSample(ports::AudioListenerSample const& sample) override;
    void setSimulationPaused(bool paused) override;
    void setSimulationTimeScale(float scale) override;
    void clearCameraOverride() override;
    void setThirdPerson(bool enabled) override;
    void setHudHidden(bool hidden) override;
    void syncNativeFollowPresentation(
        std::optional<int64_t> subjectId,
        bool                   followActive,
        bool                   followingRecorder,
        bool                   thirdPerson
    );
    [[nodiscard]] std::optional<keyframe::CameraRenderState>
    sampleNativeEntityAnchorFallback(core::replay::ReplaySampleTime const& time, int64_t actorId) const;

    [[nodiscard]] ports::IGameRuntime&                    runtime() noexcept;
    [[nodiscard]] ports::IGameRuntime const&              runtime() const noexcept;
    [[nodiscard]] ReplayWorldLifecycle&                   lifecycle() noexcept;
    [[nodiscard]] ReplayWorldLifecycle const&             lifecycle() const noexcept;
    [[nodiscard]] ReplayPacketStreamer&                   streamer() noexcept;
    [[nodiscard]] ReplayPacketStreamer const&             streamer() const noexcept;
    [[nodiscard]] ReplayDimensionTransitionTracker&       dimensionTracker() noexcept;
    [[nodiscard]] ReplayDimensionTransitionTracker const& dimensionTracker() const noexcept;

    // Test seam. Production leaves this empty and polls with steady_clock::now, matching PC.
    void setDimensionPollTime(std::optional<std::chrono::steady_clock::time_point> now) noexcept;

    // Latched until dimension tracking is reset.
    [[nodiscard]] bool dimensionTransitionFailed() const noexcept { return mDimensionTransitionFailed; }

    [[nodiscard]] ports::ReplayBackendCapabilities capabilities() const noexcept override;
    void                                           setUsingPersistentChunks(bool enabled) override;
    [[nodiscard]] ports::ServerResourcePackStatus  serverResourcePackStatus() const noexcept override;
    [[nodiscard]] bool
    onArchiveOpened(ports::ReplayArchiveContext const& context, std::string* error = nullptr) override;
    [[nodiscard]] bool
    reloadReplayResourcePacks(std::filesystem::path const& replayFile, std::string* error = nullptr) override;
    [[nodiscard]] bool hasPendingReload() const noexcept override;
    [[nodiscard]] bool schedulePendingReload(
        std::filesystem::path const& filePath,
        int                          restoreTick,
        std::string*                 error = nullptr
    ) override;
    void mergeCompatibilityStats(format::ReplayCompatibilityReport& report) const override;

    // World lifecycle
    [[nodiscard]] bool                    enterReplayWorld(ReplayWorldSpec const& spec, std::string* error) override;
    void                                  leaveReplayWorld() override;
    void                                  tickWorldLifecycle(float dtSeconds) override;
    [[nodiscard]] ports::ReplayWorldState worldState() const override;
    void                                  sweepOrphanWorldsIfIdle() override;

    // Packet & camera dispatch
    [[nodiscard]] ports::SnapshotPrepareResult
         prepareSnapshot(int32_t chunkIndex, core::format::PlaybackSnapshotContext const& ctx) override;
    void beginSnapshot(int32_t chunkIndex, core::format::PlaybackSnapshotContext const& ctx) override;
    void endSnapshot(int32_t chunkIndex) override;
    void applyConfigurationPacket(uint16_t packetId, std::string_view payload) override;
    void applyGamePacket(uint16_t packetId, std::string_view payload) override;
    void applyPersistentChunk(std::string_view payload) override;
    void applyPersistentBlockUpdates(format::PersistentBlockUpdates const& batch) override;
    void applyPersistentBlockUpdate(format::PersistentBlockUpdateEntry const& entry) override;
    void applyPersistentItemUpdate(format::PersistentItemUpdateEntry const& entry) override;
    void beginDimensionChange(int32_t dimensionId) override;
    void applyLocalPlayerPayload(std::string_view payload) override;
    void applyEntityMoves(std::span<core::format::EntityMoveSample const> moves) override;
    void onLocalViewSamples(std::span<ports::ReplayLocalViewSample const> samples) override;
    void onLocalCameraOffset(ports::ReplayCameraOffsetEvent const& event) override;
    void onPlaybackSpeedChanged(float speed) override;
    void publishCompatSnapshot() const override;
    void onExportCompatCameraChanged(
        state::editing::model::CameraKeyframeMode mode,
        std::optional<std::string_view>           subject
    ) override;
    [[nodiscard]] bool shouldDispatchMemorySounds() const noexcept override;
    void               onMemorySound(ports::ReplayMemorySoundEvent const& event) override;
    void               onModData(ports::ReplayModRecordEvent const& event) override;
    void               onTickAdvanced(int32_t currentTick, bool bulkSeek) override;
    void               onPausedChanged(bool paused) override;
    void               onSeekRequested(int targetTick, bool exportSeek, bool forceSnapshot) override;
    void beforeSeekCatchUpTick(int currentTick, int targetTick, bool exportSeek, bool bulkCatchUp) override;
    void onSeekFinished(int landedTick, bool resumeAfterSeek) override;
    void onSeekRedirectedInPlace(int newTargetTick, bool duringChunkInjection) override;
    [[nodiscard]] bool canRedirectSeekInPlace(int newTargetTick, bool duringChunkInjection) const override;
    [[nodiscard]] bool onSeekWindowEntered(int currentTick, int targetTick, bool exportSeek) override;
    [[nodiscard]] bool flushSeekLandingChunks() override;
    void               enforceReplayWorldTime(std::optional<float> partialTickOverride = std::nullopt) override;
    [[nodiscard]] bool beginClientTick() override;
    void               endClientTick(bool freezeLevel) override;
    void               onWorldReady() override;
    [[nodiscard]] ports::InjectionDrainStatus
    drainPendingInjection(std::optional<std::chrono::steady_clock::time_point> deadline, bool isExportSeek) override;
    [[nodiscard]] bool chunkInjectionHoldsReplay() const noexcept override;
    void               holdItemUseBetweenTicks() override;
    void               beforePreviewTickAdvance(int nextTick) override;
    void               setTimeOfDayOverride(std::optional<double> ticks) override;
    void               setWeatherOverride(ReplayWeatherMode mode) override;
    void               setSolidSky(bool enabled, uint32_t color) override;
    void               setBulkSeekMode(bool active) override;
    void               clearPendingDispatches() override;
    [[nodiscard]] bool isSeekDrainPending() const noexcept override;
    [[nodiscard]] bool shouldInterruptCurrentTick() const noexcept override;
    void               onSessionFailure(std::string_view reason) override;

    [[nodiscard]] bool                      isWaitingForScreenClose() const noexcept override;
    [[nodiscard]] ports::MutationGateStatus prepareMutationForSnapshot() override;
    [[nodiscard]] ports::MutationGateStatus prepareMutationForSeek(int targetTick, bool fastForward) override;
    void                                    setFollowingRecorder(bool following, bool firstPerson = true) override;
    void                                    syncPreviewAfterSeek() override;
    void                                    afterReplayTickAdvanced(bool bulkCatchUp) override;

    void setObserverPose(keyframe::CameraRenderState const& pose) override;
    [[nodiscard]] std::optional<ports::CapturedCameraPose> captureClientCamera() const override;
    [[nodiscard]] state::editing::model::Vec3
    clipCameraRay(state::editing::model::Vec3 const& anchor, state::editing::model::Vec3 const& target) const override;

    // Export timeline
    [[nodiscard]] bool isReplaySettled() const override;
    void               moveExportObserver(keyframe::CameraRenderState const& pose) override;
    void               onExportTimeline(bool active) override;
    void               onExportInitFinished() override;

    void applyEntityVisibility(
        state::editing::model::SceneVisibility const& visibility,
        uint64_t                                      subjectGeneration
    ) override;
    void clearEntityVisibility() override;
    void invalidateEntityVisibility() noexcept override;

private:
    struct NativeFollowPresentation {
        std::optional<int64_t> subjectId;
        bool                   followActive;
        bool                   followingRecorder;
        bool                   thirdPerson;

        bool operator==(NativeFollowPresentation const&) const = default;
    };
    struct NativeEntityPacket {
        uint16_t    packetId;
        std::string payload;
        bool        localPlayer;
    };
    void resetNativeFollowPresentation();
    void forwardNativeEntityPacket(uint16_t packetId, std::string_view payload, bool localPlayer = false);
    [[nodiscard]] std::optional<int64_t> nativeActorId(uint64_t runtimeId);

    [[nodiscard]] bool     hasJoinedReplayWorld() const noexcept;
    void                   consumeChunkReceipts();
    DimensionEnsureOutcome ensureDimension(
        int32_t                               dimensionId,
        std::optional<ports::LivePose>        pose,
        std::chrono::steady_clock::time_point now
    );
    void pollDimensionTransition(std::chrono::steady_clock::time_point now);
    void resetDimensionTracking() noexcept;
    void publishReplayIsolation(std::optional<bool> dimensionPendingOverride = std::nullopt);

    using PendingPersistentOp = std::variant<format::PersistentBlockUpdates, format::PersistentItemUpdateEntry>;
    struct PersistentDrops {
        std::atomic<uint32_t> mDroppedFrames{0};
        std::atomic<uint32_t> mDroppedBlocks{0};
        std::atomic<uint32_t> mDroppedItems{0};
    };

    [[nodiscard]] std::optional<int32_t> persistentDimension(int32_t recordedId = -1) const;
    void                                 clearPendingPersistentOps();
    void                                 flushPendingPersistentOps();
    void                                 discardQueuedDispatches();
    void                                 resetSeekState();
    void                                 finishSeekDrainIfSettled();

    struct PendingScreenProbe;
    struct PendingScreenOpen;

    void               resetScreenPreview();
    void               cancelScreenProbe();
    void               consumeScreenProbe();
    void               trackScreenPacket(uint16_t packetId, std::string_view payload);
    [[nodiscard]] bool canOpenScreenPreview() const;
    void               openScreenPreview(RecordedScreen const& screen);
    void               queueScreenOpen(ActiveScreenPreview preview, std::string payload);
    void               consumeScreenOpen();
    void               dispatchScreenPacket(uint16_t packetId, std::string payload, bool closing = false);
    bool               closeScreenPreview();

    void               resetPauseState();
    void               advanceEnvironmentGeneration();
    void               applyStartGameDaylightStop();
    [[nodiscard]] bool invalidateInjectedEnvironment();
    [[nodiscard]] bool shouldFreezeLevel() const noexcept;
    void               syncLevelSimPause(bool freeze);
    [[nodiscard]] ports::WorldEnvironmentSample
    buildEnvironmentSample(std::optional<float> partialTickOverride = std::nullopt) const;

    // Forwards world writes and visual environment state/overrides to the runtime.
    // readLevelTime stays absent, so the applier dedups against its own last-applied cache.
    // Holds the runtime, not this, and is declared before the applier: the class is non-movable,
    // so the reference the applier stores stays valid for the backend's lifetime.
    class GameRuntimeWorldEnvironment final : public ports::IWorldEnvironment {
    public:
        explicit GameRuntimeWorldEnvironment(ports::IGameRuntime& runtime) noexcept : mRuntime(runtime) {}

        [[nodiscard]] std::optional<int> readLevelTime() const override { return std::nullopt; }
        [[nodiscard]] bool               alwaysApplyWeatherAndDaylight() const noexcept override { return false; }
        void                             notePrimeWeatherRenderer() override {}

        void applyLevelTime(int ticks) override;
        void
        applyLevelTimeAsync(int ticks, ApplyCallback onComplete, ports::WorldWriteGuard const& guard = {}) override;
        void writeWeather(float rain, float lightning, bool writeFog, float fog) override;
        void writeWeatherAsync(
            float                         rain,
            float                         lightning,
            bool                          writeFog,
            float                         fog,
            ApplyCallback                 onComplete,
            ports::WorldWriteGuard const& guard = {}
        ) override;
        void setDaylightCycleStopped(bool stopped) override;
        void setDaylightCycleStoppedAsync(
            bool                          stopped,
            ApplyCallback                 onComplete,
            ports::WorldWriteGuard const& guard = {}
        ) override;
        void publishTimeState(int recordedTicks, bool daylightRunning, float partialTick) override;
        void publishTimeOverride(std::optional<double> ticks) override;
        void publishWeatherOverride(ReplayWeatherMode mode) override;

    private:
        ports::IGameRuntime& mRuntime;
    };

    ports::IGameRuntime&                    mRuntime;
    ports::NativeReplayPorts                mNativePorts{};
    std::optional<NativeFollowPresentation> mNativeFollow;
    std::vector<NativeEntityPacket>         mNativeSnapshotPackets;
    std::unordered_map<uint64_t, int64_t>   mNativeActorIds;
    uint64_t                                mNativeRosterRevision{0};
    std::vector<format::SerializedPacket>   mNativeConfigPackets;
    uint32_t                                mFailedNativeChunks{0};
    int32_t                                 mTotalTicks{0};
    float                                   mPlaybackSpeed{1.0f};
    bool                                    mHudHidden{false};
    GameRuntimeWorldEnvironment             mWorldEnvironment{mRuntime};
    WorldEnvironmentApplier                 mEnvironment{mWorldEnvironment};
    ReplayWorldLifecycle                    mLifecycle;
    std::string                             mExpectedWorldName;
    ReplayPacketStreamer                    mStreamer;
    ReplayDimensionCoordinator              mDimensionCoordinator;
    ReplayScoreboardTracker                 mScoreboardTracker;
    EntityVisibilityDiff                    mEntityVisibility;
    bool                                    mBulkSeekMode{false};
    bool                                    mIsPaused{false};
    int                                     mSeekTargetTick{-1};
    bool                                    mSeekIsExport{false};
    bool                                    mSeekParticlesCleared{false};
    bool                                    mSeekParticlesStale{false};
    std::optional<int>                      mLastAgedSeekTick;
    bool                                    mExportTimelineActive{false};
    bool                                    mLevelSimFrozen{false};
    std::atomic<bool>                       mSeekDrainActive{false};
    int32_t                                 mCurrentTick{0};

    bool                                         mIncludeClientBiomeUpdate{false};
    bool                                         mCrossVersionMode{false};
    bool                                         mUsingPersistentChunks{false};
    bool                                         mArchiveHasServerResourcePacks{false};
    std::atomic<ports::ServerResourcePackStatus> mServerResourcePackStatus{ports::ServerResourcePackStatus::None};
    uint8_t                                      mStorageVersion{0};

    std::deque<PendingPersistentOp>        mPendingPersistentOps;
    std::shared_ptr<std::atomic<uint64_t>> mPersistentGeneration{std::make_shared<std::atomic<uint64_t>>(0)};
    std::shared_ptr<std::atomic<int>>      mPersistentInFlight{std::make_shared<std::atomic<int>>(0)};
    std::shared_ptr<PersistentDrops>       mPersistentDrops{std::make_shared<PersistentDrops>()};

    ReplayScreenPreviewState            mScreenPreviewState;
    std::shared_ptr<PendingScreenProbe> mPendingScreenProbe;
    std::shared_ptr<PendingScreenOpen>  mPendingScreenOpen;
    // One token per world. A new generation invalidates queued opens and outstanding world checks.
    std::shared_ptr<std::atomic<uint64_t>> mScreenGeneration;
    std::atomic<bool>                      mWaitingForScreenClose{false};
    bool                                   mFollowingRecorder{false};
    bool                                   mFollowingRecorderFirstPerson{false};
    bool                                   mExportInitializing{false};
    std::mutex                             mAudioListenerMutex;
    ports::AudioListenerSample             mAudioListenerSample{};

    // Last dimension this backend has accepted. -1 until a snapshot or ChangeDimension names one.
    int32_t                                              mAcceptedDimensionId{-1};
    bool                                                 mDimensionTransitionFailed{false};
    bool                                                 mSessionFailed{false};
    std::optional<std::chrono::steady_clock::time_point> mDimensionPollTime;
    // True between beginSnapshot and endSnapshot. GameRulesChanged daylight rules are swallowed then.
    bool                  mInSnapshot{false};
    bool                  mSnapshotLocalPlayerApplied{false};
    std::atomic<uint32_t> mDroppedLocalPlayerPackets{0};
    // StartGame records no time, so evaluate cannot publish the locked-cycle stop. This one-shot
    // mirrors that immediate setDaylightCycleStopped(true) and is cleared with the applier cache.
    std::shared_ptr<std::atomic<bool>> mStartGameDaylightStop{std::make_shared<std::atomic<bool>>(false)};
    std::optional<ReplayPacketStreamer::PacketTicket> mEnvTimeTicket;
    std::optional<ReplayPacketStreamer::PacketTicket> mEnvWeatherTicket;
    // True only while this backend owns an active ModDataRegistry replay session.
    bool mModSessionActive{false};
};

} // namespace playback::core::replay
