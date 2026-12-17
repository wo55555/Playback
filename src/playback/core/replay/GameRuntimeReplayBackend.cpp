#include "playback/core/replay/GameRuntimeReplayBackend.h"

#include "playback/CompatApi.h"
#include "playback/audio/PreviewAudio.h"
#include "playback/core/format/ByteBuffer.h"
#include "playback/core/protocol/BedrockWireCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/replay/CameraSubjectPolicy.h"
#include "playback/core/replay/ReplayArchiveDispatch.h"
#include "playback/core/replay/ReplayMemorySoundCache.h"
#include "playback/core/replay/ReplayPacketPolicy.h"
#include "playback/core/replay/ReplayStartGameEnvironment.h"
#include "playback/integration/CompatClock.h"
#include "playback/integration/ModDataRegistry.h"
#include "playback/ports/PacketCodec.h"
#include "playback/ports/PlatformHost.h"

#include <algorithm>
#include <cmath>
#include <exception>
#include <iterator>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace playback::core::replay {

namespace {

ports::INativeObserverCamera::Perspective nativePerspective(bool thirdPerson) {
    using Perspective = ports::INativeObserverCamera::Perspective;
    return thirdPerson ? Perspective::ThirdPersonBack : Perspective::FirstPerson;
}

// Trade and equipment screens identify an entity, but have no block position.
std::optional<ports::ContainerOpenHeader> screenHeader(uint16_t packetId, std::string_view payload) {
    using namespace protocol::PacketIds;
    if (packetId == ContainerOpen) {
        auto const open = ports::packetCodec().parseContainerOpenHeader(payload);
        if (!open || open->containerType == -1) return std::nullopt; // Inventory
        return open;
    }
    ports::ContainerOpenHeader header{.containerType = -1};
    if (packetId == UpdateTrade) {
        auto const trade = ports::packetCodec().parseUpdateTradeHeader(payload);
        if (!trade) return std::nullopt;
        header.containerId    = trade->containerId;
        header.containerType  = trade->containerType;
        header.entityUniqueId = trade->entityUniqueId;
    } else if (packetId == UpdateEquip) {
        auto const equip = ports::packetCodec().parseUpdateEquipHeader(payload);
        if (!equip) return std::nullopt;
        header.containerId    = equip->containerId;
        header.containerType  = equip->containerType;
        header.entityUniqueId = equip->entityUniqueId;
    } else if (packetId != ShowModalForm) {
        return std::nullopt;
    }
    return header;
}

bool requiresBlockEntity(int type) {
    return type == 0 || type == 2 || type == 4 || type == 6 || type == 7 || type == 8 || type == 27 || type == 28;
}

std::pair<uint16_t, std::string> screenClosePacket(ActiveScreenPreview const& preview) {
    if (!isContainerScreenOpener(preview.packetId)) return {protocol::PacketIds::ClientboundCloseScreen, {}};
    return {
        protocol::PacketIds::ContainerClose,
        ports::packetCodec().encodeContainerClose(
            static_cast<int8_t>(preview.id),
            static_cast<int8_t>(preview.type),
            /*serverInitiatedClose=*/true
        )
    };
}

ports::ServerResourcePackStatus unmountedPackStatus(bool hasPacks, bool supported) {
    using ports::ServerResourcePackStatus;
    if (!hasPacks) return ServerResourcePackStatus::None;
    if (ports::platformHost().withConfigLock([](auto const& cfg) { return cfg.replay.disableServerResourcePacks; })) {
        return ServerResourcePackStatus::Skipped;
    }
    return supported ? ServerResourcePackStatus::None : ServerResourcePackStatus::Unavailable;
}

} // namespace

struct GameRuntimeReplayBackend::PendingScreenProbe {
    uint64_t            generation{};
    ActiveScreenPreview preview;
    std::string         payload;
    bool                found{false};
    std::atomic<bool>   done{false};
};

struct GameRuntimeReplayBackend::PendingScreenOpen {
    enum class State : uint8_t { Pending, Completed, Rejected, Cancelled };
    uint64_t            generation{};
    ActiveScreenPreview preview;
    std::atomic<State>  state{State::Pending};
};

GameRuntimeReplayBackend::GameRuntimeReplayBackend(ports::IGameRuntime& runtime, ports::NativeReplayPorts nativePorts)
: mRuntime(runtime),
  mNativePorts(nativePorts),
  mDimensionCoordinator(mRuntime.dimensionRuntime()) {
    mLifecycle.setPhaseChangeCallback([this]() { publishReplayIsolation(); });
    mIncludeClientBiomeUpdate = protocol::isGameVersionAtLeast(ports::platformHost().currentGameVersion(), 60);
}

GameRuntimeReplayBackend::~GameRuntimeReplayBackend() {
    resetPauseState();
    mPersistentGeneration.reset();
    resetScreenPreview();
    mScreenGeneration.reset();
    if (mModSessionActive) {
        mModSessionActive = false;
        integration::ModDataRegistry::instance().endReplaySession();
    }
    clearEntityVisibility();
    mRuntime.setExportTimelineActive(false);
    if (auto* launch = mNativePorts.worldLaunch) {
        if (mStreamer.hasActiveStream() || serverResourcePackStatus() == ports::ServerResourcePackStatus::Loaded)
            (void)launch->disableReplayResourcePacks(nullptr);
    } else if (!mRuntime.unmountReplayResourcePacks()) {
        ports::logError("GameRuntimeReplayBackend: failed to unmount replay resource packs during destruction");
    }
    mRuntime.setWorldEnvActive(false);
}

void GameRuntimeReplayBackend::setNativePorts(ports::NativeReplayPorts ports) noexcept {
    if (ports.entityView != mNativePorts.entityView || ports.observerCamera != mNativePorts.observerCamera) {
        mEntityVisibility.invalidate();
        mNativeFollow.reset();
    }
    if (ports.entityView != mNativePorts.entityView) mNativeSnapshotPackets.clear();
    mNativePorts = ports;
}

void GameRuntimeReplayBackend::resetWorldLifecycle() {
    resetPauseState();
    resetScreenPreview();
    setAudioListenerSample({});
    mStreamer.clearAcceptedNativeEntities();
    if (mNativePorts.worldLaunch) mNativePorts.worldLaunch->cancelPendingWorldLaunch();
    else mRuntime.cancelPendingWorldLaunch();
    mLifecycle.reset();
    mSessionFailed = false;
    resetDimensionTracking();
    mExpectedWorldName.clear();
}

void GameRuntimeReplayBackend::setPacketCaptureEnabled(bool enabled) { mRuntime.setPacketCaptureEnabled(enabled); }

ports::LivePose GameRuntimeReplayBackend::readLivePose() const { return mRuntime.readLivePose(); }

uint64_t GameRuntimeReplayBackend::entityBindingRevision() const { return mStreamer.bindingRevision(); }

void GameRuntimeReplayBackend::setAudioListenerSample(ports::AudioListenerSample const& sample) {
    std::lock_guard lock(mAudioListenerMutex);
    mAudioListenerSample = sample;
}

std::vector<ports::WorldEntitySnapshot> GameRuntimeReplayBackend::queryWorldEntities() const {
    return mRuntime.queryWorldEntities();
}

void GameRuntimeReplayBackend::setSimulationPaused(bool paused) { mRuntime.setSimulationPaused(paused); }

void GameRuntimeReplayBackend::setSimulationTimeScale(float scale) { mRuntime.setSimulationTimeScale(scale); }

void GameRuntimeReplayBackend::clearCameraOverride() { mRuntime.clearCameraOverride(); }

void GameRuntimeReplayBackend::setThirdPerson(bool enabled) {
    mRuntime.setThirdPerson(enabled);
    if (mNativeFollow) {
        syncNativeFollowPresentation(
            mNativeFollow->subjectId,
            mNativeFollow->followActive,
            mNativeFollow->followingRecorder,
            enabled
        );
    } else if (auto* camera = mNativePorts.observerCamera) {
        camera->setPerspective(nativePerspective(enabled));
    }
}

void GameRuntimeReplayBackend::syncNativeFollowPresentation(
    std::optional<int64_t> subjectId,
    bool                   followActive,
    bool                   followingRecorder,
    bool                   thirdPerson
) {
    auto* view   = mNativePorts.entityView;
    auto* camera = mNativePorts.observerCamera;
    if (!view && !camera) return;

    NativeFollowPresentation const next{subjectId, followActive, followingRecorder, thirdPerson};
    if (mNativeFollow == next) return;
    auto const previous = std::exchange(mNativeFollow, next);
    auto const oldId    = previous && previous->followActive ? previous->subjectId : std::nullopt;
    auto const newId    = followActive ? subjectId : std::nullopt;
    bool const changed  = !previous || previous->followActive != followActive || oldId != newId
                      || previous->followingRecorder != followingRecorder;
    if (view) {
        if (oldId && oldId != newId) {
            view->setSubjectHidden(*oldId, false);
            view->restoreObserverSkin();
            view->restoreFollowedPlayerHud();
        }
        if (newId) {
            if (changed) {
                view->applyObserverSkin(*newId);
                view->syncFollowedPlayerHud(*newId);
                view->syncFollowedPlayerHotbar(*newId);
            }
            auto const policy = playback::core::replay::evaluateFollowSubjectPolicy(followActive, thirdPerson);
            view->setSubjectHidden(*newId, policy.hideSubject);
        }
    }
    if (camera) {
        if (previous && previous->followActive && (!followActive || (oldId && !newId))) {
            camera->invalidateObserverServerSync();
        }
        if (changed || previous->thirdPerson != thirdPerson) camera->setPerspective(nativePerspective(thirdPerson));
    }
}

void GameRuntimeReplayBackend::resetNativeFollowPresentation() {
    if (auto* view = mNativePorts.entityView) {
        if (mNativeFollow && mNativeFollow->followActive && mNativeFollow->subjectId) {
            view->setSubjectHidden(*mNativeFollow->subjectId, false);
        }
        view->restoreObserverSkin();
        view->restoreFollowedPlayerHud();
    }
    mNativeFollow.reset();
    if (auto* camera = mNativePorts.observerCamera) camera->invalidateObserverServerSync();
}

std::optional<keyframe::CameraRenderState> GameRuntimeReplayBackend::sampleNativeEntityAnchorFallback(
    core::replay::ReplaySampleTime const& time,
    int64_t                               actorId
) const {
    if (auto* view = mNativePorts.entityView) return view->sampleEntityAnchor(time, actorId);
    return std::nullopt;
}

void GameRuntimeReplayBackend::setHudHidden(bool hidden) {
    mHudHidden = hidden;
    mRuntime.setHudHidden(hidden);
}

ports::IGameRuntime& GameRuntimeReplayBackend::runtime() noexcept { return mRuntime; }

ports::IGameRuntime const& GameRuntimeReplayBackend::runtime() const noexcept { return mRuntime; }

ReplayWorldLifecycle& GameRuntimeReplayBackend::lifecycle() noexcept { return mLifecycle; }

ReplayWorldLifecycle const& GameRuntimeReplayBackend::lifecycle() const noexcept { return mLifecycle; }

ReplayPacketStreamer& GameRuntimeReplayBackend::streamer() noexcept { return mStreamer; }

ReplayPacketStreamer const& GameRuntimeReplayBackend::streamer() const noexcept { return mStreamer; }

ReplayDimensionTransitionTracker& GameRuntimeReplayBackend::dimensionTracker() noexcept {
    return mDimensionCoordinator.tracker();
}

ReplayDimensionTransitionTracker const& GameRuntimeReplayBackend::dimensionTracker() const noexcept {
    return mDimensionCoordinator.tracker();
}

void GameRuntimeReplayBackend::setDimensionPollTime(std::optional<std::chrono::steady_clock::time_point> now) noexcept {
    mDimensionPollTime = now;
}

ports::ReplayBackendCapabilities GameRuntimeReplayBackend::capabilities() const noexcept {
    auto const  caps        = mRuntime.capabilities();
    auto* const launch      = mNativePorts.worldLaunch;
    bool const  launchReady = launch && launch->isWorldLaunchReady();
    auto        result      = ports::ReplayBackendCapabilities{
                    .supportsLiveWorld       = launch ? launchReady : caps.worldLaunch,
                    .supportsSeekFreeze      = caps.seekFreeze,
                    .supportsDimensionChange = caps.dimensionChange,
                    .supportsPersistentChunks =
            caps.packetReplay && caps.packetCodec && caps.persistentBlocks && caps.persistentItems,
                    .supportsResourcePacks    = launch ? launch->areResourcePacksReady() : caps.resourcePacks,
                    .supportsMemoryAudio      = caps.memoryAudio,
                    .supportsModData          = true,
                    .supportsScreenPreview    = caps.screenPreview,
                    .supportsBlockRaycast     = caps.blockRaycast,
                    .supportsAsyncWorldReload = launchReady || (launch && hasJoinedReplayWorld()),
                    .usesClientTickLoop       = caps.clientTick && mNativePorts.worldLaunch != nullptr,
    };
    result.supportsCameraRoll      = caps.cameraRoll;
    result.supportsHideParticles   = caps.hideParticles;
    result.supportsSolidSky        = caps.solidSky;
    result.usesFreeCameraViewpoint = (mNativePorts.observerCamera == nullptr);
    return result;
}

bool GameRuntimeReplayBackend::onArchiveOpened(ports::ReplayArchiveContext const& context, std::string* error) {
    mArchiveHasServerResourcePacks = context.hasServerResourcePacks;
    mServerResourcePackStatus =
        unmountedPackStatus(mArchiveHasServerResourcePacks, capabilities().supportsResourcePacks);
    advanceEnvironmentGeneration();
    mStreamer.resetInjectCounts();
    mDroppedLocalPlayerPackets = 0;
    clearPendingPersistentOps();
    mCrossVersionMode      = context.compatibilityReport.mode != format::ReplayCompatibilityMode::SameProtocol;
    mUsingPersistentChunks = context.usingPersistentChunks;
    mStorageVersion        = static_cast<uint8_t>(std::clamp(context.meta.storageVersion, 0, 255));
    mPersistentDrops       = std::make_shared<PersistentDrops>();
    mFailedNativeChunks    = 0;
    mTotalTicks            = context.meta.totalTicks;
    if (error) error->clear();
    if (auto* launch = mNativePorts.worldLaunch) {
        try {
            mNativeConfigPackets = context.initialConfigPackets;
            auto const& packets  = mNativeConfigPackets;
            if (reloadReplayResourcePacks(context.filePath, error) && launch->prepareStartGame(packets, error)
                && launch->prepareRecordedBlockRegistry(packets, error)
                && launch->prepareRecordedItemRegistry(packets, error)) {
                launch->prepareCustomDimensions(packets, context.snapshotContexts);
                return true;
            }
        } catch (std::exception const& ex) {
            if (error) *error = ex.what();
        } catch (...) {
            if (error) *error = "Unable to prepare replay world";
        }

        // Keep the original preparation error and any failed mount status during rollback.
        try {
            if (serverResourcePackStatus() == ports::ServerResourcePackStatus::Failed) {
                (void)launch->disableReplayResourcePacks(nullptr);
            } else {
                (void)reloadReplayResourcePacks({}, nullptr);
            }
        } catch (...) {
            mServerResourcePackStatus = ports::ServerResourcePackStatus::Failed;
        }
        mNativeConfigPackets.clear();
        return false;
    }
    return true;
}

bool GameRuntimeReplayBackend::reloadReplayResourcePacks(std::filesystem::path const& replayFile, std::string* error) {
    using ports::ServerResourcePackStatus;
    auto status = unmountedPackStatus(
        mArchiveHasServerResourcePacks || !replayFile.empty(),
        capabilities().supportsResourcePacks
    );
    if (auto* launch = mNativePorts.worldLaunch) {
        bool const mount          = !replayFile.empty() && status == ServerResourcePackStatus::None;
        bool const ok             = mount ? launch->mountReplayResourcePacks(replayFile, mNativeConfigPackets, error)
                                          : launch->disableReplayResourcePacks(error);
        mServerResourcePackStatus = ok ? launch->replayResourcePackStatus() : ServerResourcePackStatus::Failed;
        return ok;
    }
    if (!replayFile.empty() && status == ServerResourcePackStatus::None) {
        status = mRuntime.mountReplayResourcePacks(replayFile) ? ServerResourcePackStatus::Loaded
                                                               : ServerResourcePackStatus::Failed;
    } else if (!mRuntime.unmountReplayResourcePacks()) {
        mServerResourcePackStatus = ServerResourcePackStatus::Failed;
        if (error) *error = "failed to unmount replay resource packs";
        return false;
    }
    mServerResourcePackStatus = status;
    if (status == ServerResourcePackStatus::Failed) {
        if (error) *error = "failed to mount replay resource packs";
        return false;
    }
    if (error) error->clear();
    return true;
}

bool GameRuntimeReplayBackend::hasPendingReload() const noexcept {
    return mNativePorts.worldLaunch && mNativePorts.worldLaunch->hasPendingReload();
}

bool GameRuntimeReplayBackend::schedulePendingReload(
    std::filesystem::path const& filePath,
    int                          restoreTick,
    std::string*                 error
) {
    if (mNativePorts.worldLaunch) {
        return mNativePorts.worldLaunch->schedulePendingReload(filePath, restoreTick, error);
    }
    if (error) *error = "async world reload unsupported";
    return false;
}

ports::ServerResourcePackStatus GameRuntimeReplayBackend::serverResourcePackStatus() const noexcept {
    return mServerResourcePackStatus.load();
}

void GameRuntimeReplayBackend::setUsingPersistentChunks(bool enabled) { mUsingPersistentChunks = enabled; }

void GameRuntimeReplayBackend::mergeCompatibilityStats(format::ReplayCompatibilityReport& report) const {
    report.droppedPackets +=
        static_cast<uint32_t>(std::min<uint64_t>(mStreamer.injectedFailCount(), std::numeric_limits<uint32_t>::max()));
    report.droppedPackets += mDroppedLocalPlayerPackets.load(std::memory_order_relaxed);
    report.droppedPackets += mFailedNativeChunks;
    report.droppedFrames  += mPersistentDrops->mDroppedFrames.load(std::memory_order_relaxed);
    report.droppedBlocks  += mPersistentDrops->mDroppedBlocks.load(std::memory_order_relaxed);
    report.droppedItems   += mPersistentDrops->mDroppedItems.load(std::memory_order_relaxed);
}

bool GameRuntimeReplayBackend::enterReplayWorld(ReplayWorldSpec const& spec, std::string* error) {
    resetPauseState();
    clearPendingPersistentOps();
    resetScreenPreview();
    mSessionFailed     = false;
    auto const  caps   = mRuntime.capabilities();
    auto* const launch = mNativePorts.worldLaunch;
    auto const  rollbackNativeLaunch = [this] {
        mNativeConfigPackets.clear();
        (void)reloadReplayResourcePacks({}, nullptr);
    };
    if (!(launch ? launch->isWorldLaunchReady() : caps.worldLaunch)) {
        if (error != nullptr) {
            *error = "replay world launcher not ready";
        }
        if (launch) rollbackNativeLaunch();
        return false;
    }
    if (!launch && mRuntime.worldsRootPath().empty()) {
        if (error != nullptr) {
            *error = "replay worlds directory unavailable";
        }
        return false;
    }

    mStreamer.beginExternalStream();
    if (launch) {
        if (!launch->enterReplayWorld(spec, error)) {
            mStreamer.endExternalStream();
            rollbackNativeLaunch();
            return false;
        }
        publishReplayIsolation();
    } else {
        auto const outcome = mLifecycle.beginReplayWorld(mRuntime, spec);
        if (!outcome.ok) {
            mStreamer.endExternalStream();
            if (error) *error = outcome.error;
            return false;
        }
    }
    mExpectedWorldName = spec.levelName;
    if (caps.screenPreview) mScreenGeneration = std::make_shared<std::atomic<uint64_t>>(0);
    mCurrentTick = 0;
    resetDimensionTracking();
    mScoreboardTracker.clear();
    mInSnapshot = false;
    mEnvironment.state().reset();
    advanceEnvironmentGeneration();
    clearEntityVisibility();
    mRuntime.setWorldEnvActive(true);
    // Initial packs are optional; the pack status reports failures independently of world launch.
    if (!launch) (void)reloadReplayResourcePacks(spec.replayFile);
    integration::ModDataRegistry::instance().beginReplaySession();
    mModSessionActive = true;

    if (error != nullptr) {
        error->clear();
    }
    return true;
}

void GameRuntimeReplayBackend::leaveReplayWorld() {
    resetNativeFollowPresentation();
    mNativeSnapshotPackets.clear();
    if (auto* chunks = mNativePorts.chunkInjection) {
        chunks->clearPendingInjectionQueues();
        chunks->releaseRetainedChunks();
    }
    mArchiveHasServerResourcePacks = false;
    mServerResourcePackStatus      = ports::ServerResourcePackStatus::None;
    resetPauseState();
    clearPendingPersistentOps();
    if (mRuntime.capabilities().screenPreview
        && (mScreenPreviewState.active() || isReplayPoppableScreen(mRuntime.topScreenName()))) {
        (void)closeScreenPreview();
    }
    resetScreenPreview();
    mStreamer.endExternalStream();
    mStreamer.clearAcceptedNativeEntities();
    setAudioListenerSample({});
    mRuntime.clearMemorySoundCache();
    if (mModSessionActive) {
        mModSessionActive = false;
        integration::ModDataRegistry::instance().endReplaySession();
    }
    mCurrentTick = 0;
    resetDimensionTracking();
    mScoreboardTracker.clear();
    mInSnapshot = false;
    mEnvironment.state().reset();
    advanceEnvironmentGeneration();
    clearEntityVisibility();
    mRuntime.setExportTimelineActive(false);
    if (!mNativePorts.worldLaunch && !mRuntime.unmountReplayResourcePacks()) {
        mServerResourcePackStatus = ports::ServerResourcePackStatus::Failed;
        ports::logError("GameRuntimeReplayBackend: failed to unmount replay resource packs on world exit");
    }
    setSolidSky(false, 0);
    mRuntime.setWorldEnvActive(false);
    mRuntime.clearCameraOverride();
    if (auto* launch = mNativePorts.worldLaunch) {
        launch->leaveReplayWorld();
        (void)launch->disableReplayResourcePacks(nullptr);
        mNativeConfigPackets.clear();
        mExpectedWorldName.clear();
        mRuntime.setReplayIsolation(false, false, false);
    } else {
        mLifecycle.beginStop(mRuntime);
    }
}

void GameRuntimeReplayBackend::tickWorldLifecycle(float dtSeconds) {
    ReplayWorldLifecycle::TickOutcome outcome;
    if (auto* launch = mNativePorts.worldLaunch) {
        launch->tickWorldLaunch();
        auto const state = launch->observeWorldLaunchState();
        if (!state.joined || !state.networkReady || state.failed || state.cleanupPending) return;
    } else {
        outcome = mLifecycle.tick(mRuntime, dtSeconds);
    }
    if (outcome.launchFailed || outcome.justFinishedCleanup) {
        mExpectedWorldName.clear();
        resetPauseState();
        clearPendingPersistentOps();
        resetScreenPreview();
        mStreamer.endExternalStream();
        mStreamer.clearAcceptedNativeEntities();
        setAudioListenerSample({});
        if (mModSessionActive) {
            mModSessionActive = false;
            integration::ModDataRegistry::instance().endReplaySession();
        }
        mCurrentTick = 0;
        resetDimensionTracking();
        mScoreboardTracker.clear();
        mInSnapshot = false;
        mEnvironment.state().reset();
        advanceEnvironmentGeneration();
        clearEntityVisibility();
        mRuntime.setExportTimelineActive(false);
        if (mRuntime.unmountReplayResourcePacks()) {
            mServerResourcePackStatus = ports::ServerResourcePackStatus::None;
        } else {
            mServerResourcePackStatus = ports::ServerResourcePackStatus::Failed;
            ports::logError("GameRuntimeReplayBackend: failed to unmount replay resource packs during world cleanup");
        }
        setSolidSky(false, 0);
        mRuntime.setWorldEnvActive(false);
        mRuntime.clearCameraOverride();
    }

    if (!hasJoinedReplayWorld() || !mStreamer.hasActiveStream()) {
        return;
    }

    pollDimensionTransition(mDimensionPollTime.value_or(std::chrono::steady_clock::now()));
    consumeScreenProbe();

    if (outcome.justEnteredReplayWorld) {
        advanceEnvironmentGeneration();
        (void)mRuntime.takePendingSubChunkRequests();
    }

    uint64_t const                 subChunkReqCount = mRuntime.subChunkRequestCount();
    std::vector<std::string> const subChunkRequests = mRuntime.takePendingSubChunkRequests();
    mStreamer.tickSubChunkWaves(dtSeconds, subChunkReqCount, subChunkRequests);
    mStreamer.dispatchInjectBatch(mRuntime, !mDimensionCoordinator.isPending());
    applyStartGameDaylightStop();
    if (invalidateInjectedEnvironment()) mEnvironment.enforce(buildEnvironmentSample());
    if (!mDimensionCoordinator.isPending()) flushPendingPersistentOps();
    finishSeekDrainIfSettled();
}

bool GameRuntimeReplayBackend::hasJoinedReplayWorld() const noexcept {
    return mNativePorts.worldLaunch ? mNativePorts.worldLaunch->observeWorldLaunchState().joined
                                    : mLifecycle.hasJoinedReplayWorld();
}

ports::ReplayWorldState GameRuntimeReplayBackend::worldState() const {
    if (auto* launch = mNativePorts.worldLaunch) {
        auto const state  = launch->observeWorldLaunchState();
        bool const failed = state.failed || mDimensionTransitionFailed || mSessionFailed;
        bool const active = mStreamer.hasActiveStream() || state.joined;
        bool const ready  = state.joined && state.networkReady && !state.cleanupPending && !failed;
        return {
            .active        = active,
            .joined        = state.joined,
            .ready         = ready,
            .transitioning = state.cleanupPending || (active && (!ready || mDimensionCoordinator.isPending())),
            .dimensionTransitionPending = mDimensionCoordinator.isPending(),
            .networkReady               = state.networkReady,
            .failed                     = failed,
            .readerBoundaryPending      = chunkInjectionHoldsReplay(),
        };
    }
    bool const joined            = mLifecycle.hasJoinedReplayWorld();
    bool const transitioning     = mLifecycle.isTransitioning();
    bool const inWorld           = mRuntime.isInWorld();
    bool const packetReplayReady = mRuntime.capabilities().packetReplay;

    return ports::ReplayWorldState{
        .active                     = mLifecycle.phase() != ReplayWorldPhase::Idle,
        .joined                     = joined,
        .ready                      = joined && inWorld && packetReplayReady,
        .transitioning              = transitioning,
        .dimensionTransitionPending = mDimensionCoordinator.isPending(),
        .statusBanner               = mLifecycle.statusBanner(),
        .networkReady               = packetReplayReady,
        .failed                     = mDimensionTransitionFailed || mSessionFailed,
    };
}

bool GameRuntimeReplayBackend::shouldInterruptCurrentTick() const noexcept {
    return mSessionFailed || mDimensionTransitionFailed || mDimensionCoordinator.isPending();
}

void GameRuntimeReplayBackend::onSessionFailure(std::string_view reason) {
    ports::logError("GameRuntimeReplayBackend: replay failed at tick {}: {}", mCurrentTick, reason);
    mSessionFailed = true;
    leaveReplayWorld();
}

void GameRuntimeReplayBackend::sweepOrphanWorldsIfIdle() {
    if (mNativePorts.worldLaunch) mNativePorts.worldLaunch->sweepOrphanWorldsIfIdle();
    else mLifecycle.sweepOrphanWorldsIfIdle(mRuntime);
}

ports::SnapshotPrepareResult
GameRuntimeReplayBackend::prepareSnapshot(int32_t, core::format::PlaybackSnapshotContext const& ctx) {
    ports::LivePose const pose{ctx.x, ctx.y, ctx.z, ctx.yaw, ctx.pitch, 70.0f, true};
    auto const            now     = mDimensionPollTime.value_or(std::chrono::steady_clock::now());
    auto const            outcome = ensureDimension(ctx.dimensionId, pose, now);
    if (outcome == DimensionEnsureOutcome::Ready) return ports::SnapshotPrepareResult::Ready;
    if (outcome == DimensionEnsureOutcome::Pending) return ports::SnapshotPrepareResult::Deferred;
    return ports::SnapshotPrepareResult::Failed;
}

void GameRuntimeReplayBackend::beginSnapshot(int32_t, core::format::PlaybackSnapshotContext const& ctx) {
    if (mNativePorts.chunkInjection) mNativePorts.chunkInjection->resetForSnapshot();
    clearPendingPersistentOps();
    mSeekDrainActive = true;
    cancelScreenProbe();
    mInSnapshot                 = true;
    mSnapshotLocalPlayerApplied = false;
    mLastAgedSeekTick.reset();
    mRuntime.clearReplayParticles();
    if (mModSessionActive) {
        integration::ModDataRegistry::instance().resetReplayChannels();
    }
    mEnvironment.state().restoreInitialDaylightCycle();
    if (auto* view = mNativePorts.entityView) {
        mNativeSnapshotPackets.clear();
        if (mNativeFollow && mNativeFollow->followActive) resetNativeFollowPresentation();

        // Include both staged spawns and actors whose pending removal is about to be cancelled.
        auto ids = mStreamer.entityRoster().spawnedEntityUniqueIds();
        mStreamer.clearPendingQueues(); // Rolls the visible roster back to accepted native spawns.
        auto const accepted = mStreamer.entityRoster().spawnedEntityUniqueIds();
        ids.insert(ids.end(), accepted.begin(), accepted.end());
        std::sort(ids.begin(), ids.end());
        ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
        if (view->clearRecordedEntities(ids)) mStreamer.clearAcceptedNativeEntities();

        auto objectives = mScoreboardTracker;
        if (view->clearReplayObjectives(objectives.takeObjectives())) mScoreboardTracker.clear();
    }
    mStreamer.beginExternalSnapshot(mRuntime.subChunkRequestCount(), ctx);
    auto const removalPayloads = mScoreboardTracker.takeRemovalPayloads();
    for (auto const& payload : removalPayloads) {
        mStreamer.pushExternalPacket(
            protocol::PacketIds::RemoveObjective,
            payload,
            /*isConfiguration=*/false,
            /*isLocalPlayer=*/false,
            /*bulkSeek=*/false
        );
    }
}

void GameRuntimeReplayBackend::endSnapshot(int32_t chunkIndex) {
    (void)chunkIndex;
    mInSnapshot = false;
    mStreamer.endExternalSnapshot();
    // Snapshot spawns only become resolvable after the streamer orders and observes the whole batch.
    for (auto const& packet : mNativeSnapshotPackets) {
        forwardNativeEntityPacket(packet.packetId, packet.payload, packet.localPlayer);
    }
    mNativeSnapshotPackets.clear();
    flushPendingPersistentOps();
    finishSeekDrainIfSettled();
}

void GameRuntimeReplayBackend::applyConfigurationPacket(uint16_t packetId, std::string_view payload) {
    if (packetId == protocol::PacketIds::StartGame) {
        // StartGame is observed but stays out of the injected stream (the streamer refuses it).
        // Enforce immediately so a locked cycle emits the stopped flag before the next tick.
        // evaluate only publishes daylight once a time is known, and StartGame records none, so the
        // lock itself is what stops the cycle here (PC bakes the same lock into its own world).
        // That one-shot stop stays in the backend: the controller cannot publish daylight before a
        // time exists, and its daylight cache is private, so the skip lives here.
        applyStartGameEnvironment(mEnvironment.state(), payload);
        applyStartGameDaylightStop();
        mEnvironment.enforce(buildEnvironmentSample());
    }
    mStreamer.pushExternalPacket(packetId, payload, /*isConfiguration=*/true, /*isLocalPlayer=*/false, mBulkSeekMode);
}

void GameRuntimeReplayBackend::applyGamePacket(uint16_t packetId, std::string_view payload) {
    if (shouldDropCrossVersionBlockEdit(packetId, mCrossVersionMode, mStorageVersion)) {
        return;
    }
    if (isScreenPreviewPacket(packetId)) {
        if (mRuntime.capabilities().screenPreview) {
            trackScreenPacket(packetId, payload);
        }
        return;
    }
    if (mRuntime.capabilities().screenPreview && packetId == protocol::PacketIds::RemoveActor) {
        if (auto const id = ports::packetCodec().parseRemoveActorUniqueId(payload)) {
            if (mScreenPreviewState.shouldCloseForRemovedActor(*id)) closeScreenPreview();
            if ((mPendingScreenProbe && mPendingScreenProbe->preview.entityRaw == *id)
                || (mPendingScreenOpen && mPendingScreenOpen->preview.entityRaw == *id)) {
                cancelScreenProbe();
            }
        }
    }
    // Observed before the packet is pushed, matching the previous inline order.
    ObserveResult const observed = mEnvironment.observe(
        packetId,
        payload,
        /*processingSnapshot=*/mInSnapshot,
        /*chunkInjectionPending=*/chunkInjectionHoldsReplay(),
        /*timelineChunksStreaming=*/false
    );
    if (observed.consumed) {
        return;
    }
    std::string_view const forwarded = observed.rewritten ? std::string_view{*observed.rewritten} : payload;
    mScoreboardTracker.observePacket(packetId, forwarded);
    if (packetId == protocol::PacketIds::ChangeDimension) {
        if (auto const target = ports::packetCodec().parseChangeDimension(forwarded)) {
            auto const                     live = mRuntime.readLivePose();
            std::optional<ports::LivePose> pose;
            if (target->hasPosition) {
                pose = ports::LivePose{
                    target->x,
                    target->y,
                    target->z,
                    live.valid ? live.yaw : 0.0f,
                    live.valid ? live.pitch : 0.0f,
                    live.valid ? live.fov : 70.0f,
                    true,
                };
            } else if (live.valid) {
                pose = live;
            }
            auto const now = mDimensionPollTime.value_or(std::chrono::steady_clock::now());
            ensureDimension(target->dimensionId, pose, now);
        }
    }
    std::optional<std::string> adapted;
    if (mCrossVersionMode && packetId == protocol::PacketIds::FullChunkData) {
        adapted = protocol::adaptLevelChunkClientBiomeUpdate(forwarded, mIncludeClientBiomeUpdate);
    } else if (packetId == protocol::PacketIds::PlayerSkin) {
        if (auto transformed = ports::packetCodec().setPlayerSkinTrusted(forwarded, true); transformed.changed()) {
            adapted = std::move(transformed.payload);
        }
    } else if (packetId == protocol::PacketIds::PlayerList) {
        if (auto transformed = ports::packetCodec().setPlayerListSkinsTrusted(forwarded, true); transformed.changed()) {
            adapted = std::move(transformed.payload);
        }
    }
    auto const packet = adapted ? std::string_view{*adapted} : forwarded;
    if (auto* chunks = mNativePorts.chunkInjection; chunks && !mDimensionCoordinator.isPending()) {
        using ApplyResult = ports::INativeChunkInjection::ApplyResult;
        std::optional<ApplyResult> result;
        if (packetId == protocol::PacketIds::FullChunkData) {
            auto const meta = chunks->decodeLevelChunkMeta(0, packet);
            if (meta.decoded && !meta.cacheEnabled && meta.clientNeedsToRequestSubchunks)
                result = chunks->applyRequestModeLevelChunkDirect(packet);
        } else if (packetId == protocol::PacketIds::SubChunkPacket) {
            auto const meta = chunks->decodeSubChunkMeta(0, packet);
            if (meta.decoded && !meta.cacheEnabled) result = chunks->applySubChunkDirect(packet);
        }
        if (result) {
            consumeChunkReceipts();
            if (*result == ApplyResult::Applied) return;
            // A direct write that could not claim its target still needs normal queued delivery.
        }
    }
    bool const allowSeekParticles =
        mBulkSeekMode && isInSeekParticleWindow(mCurrentTick, mSeekTargetTick, mSeekIsExport);
    auto const ticket = mStreamer.pushExternalPacket(
        packetId,
        packet,
        /*isConfiguration=*/false,
        /*isLocalPlayer=*/false,
        mBulkSeekMode,
        allowSeekParticles
    );
    if (ticket.has_value()) {
        if (mNativePorts.entityView) forwardNativeEntityPacket(packetId, packet);
        if (packetId == protocol::PacketIds::SetTime) mEnvTimeTicket = ticket;
        if (observed.weatherEventChanged) mEnvWeatherTicket = ticket;
    }
}

std::optional<int64_t> GameRuntimeReplayBackend::nativeActorId(uint64_t runtimeId) {
    if (runtimeId == protocol::kRecordedPlayerRuntimeId) return protocol::kRecordedPlayerUniqueId;
    auto const& roster = mStreamer.entityRoster();
    if (mNativeRosterRevision != roster.bindingRevision()) {
        mNativeActorIds.clear();
        for (auto const id : roster.spawnedEntityUniqueIds()) {
            if (auto const runtime = roster.resolveRuntimeId(id)) mNativeActorIds.insert_or_assign(*runtime, id);
        }
        mNativeRosterRevision = roster.bindingRevision();
    }
    auto const it = mNativeActorIds.find(runtimeId);
    if (it == mNativeActorIds.end()) return std::nullopt;
    return it->second;
}

void GameRuntimeReplayBackend::forwardNativeEntityPacket(
    uint16_t         packetId,
    std::string_view payload,
    bool             localPlayer
) {
    using namespace protocol::PacketIds;
    auto* view = mNativePorts.entityView;
    if (!view) return;
    switch (packetId) {
    case AddActor:
    case AddItemActor:
    case AddPainting:
    case AddPlayer:
    case RemoveActor:
    case SetActorData:
    case PlayerEquipment:
    case MobArmorEquipment:
    case UpdateAttributes:
    case MobEffect:
    case ActorEvent:
        break;
    default:
        return;
    }
    if (mInSnapshot) {
        mNativeSnapshotPackets.push_back({packetId, std::string(payload), localPlayer});
        return;
    }

    std::optional<int64_t> actorId;
    auto const&            codec = ports::packetCodec();
    if (localPlayer) {
        actorId = protocol::kRecordedPlayerUniqueId;
    } else if (packetId == AddPlayer) {
        if (auto header = codec.parseAddPlayerHeader(payload)) actorId = nativeActorId(header->runtimeId);
    } else if (packetId == AddActor) {
        if (auto header = codec.parseAddActorHeader(payload)) actorId = header->uniqueId;
    } else if (packetId == AddItemActor || packetId == AddPainting) {
        auto const ids = packetId == AddItemActor ? codec.parseAddItemActor(payload) : codec.parseAddPainting(payload);
        if (ids) actorId = ids->uniqueId;
    } else if (packetId == RemoveActor) {
        actorId = codec.parseRemoveActorUniqueId(payload);
    } else {
        // All supported component packets start with an unsigned runtime ID, not a unique actor ID.
        auto const runtimeId = format::ByteBuffer(payload).getUnsignedVarInt64();
        if (runtimeId) actorId = nativeActorId(runtimeId.value());
    }
    if (actorId) view->updateEntityComponents(*actorId, packetId, payload);
}

std::optional<int32_t> GameRuntimeReplayBackend::persistentDimension(int32_t recordedId) const {
    if (mDimensionCoordinator.isPending() || mDimensionTransitionFailed) return std::nullopt;
    if (recordedId >= 0) return recordedId;
    if (!mRuntime.isInWorld()) return std::nullopt;
    auto const live = mRuntime.dimensionRuntime().readDimensionTransitionSnapshot();
    if (live.waitingForAck || live.loadingScreenVisible) return std::nullopt;
    if (live.localDimensionId >= 0) return live.localDimensionId;
    if (mAcceptedDimensionId >= 0) return mAcceptedDimensionId;
    return std::nullopt;
}

void GameRuntimeReplayBackend::applyPersistentChunk(std::string_view payload) {
    if (!mUsingPersistentChunks || !mCrossVersionMode || !capabilities().supportsPersistentChunks) return;
    auto       col       = format::decodePersistentChunkColumn(payload);
    auto const dimension = col ? persistentDimension(col->dimensionId) : std::nullopt;
    if (!dimension) {
        mPersistentDrops->mDroppedFrames.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    col->dimensionId   = *dimension;
    auto const packets = ports::packetCodec().encodePersistentChunkPackets(*col);
    if (packets.levelChunkPayload.empty() || (!col->subChunks.empty() && packets.subChunkPayload.empty())) {
        mPersistentDrops->mDroppedFrames.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    auto const levelTicket = mStreamer.pushExternalPacket(
        protocol::PacketIds::FullChunkData,
        packets.levelChunkPayload,
        /*isConfiguration=*/false,
        /*isLocalPlayer=*/false,
        mBulkSeekMode
    );
    if (!levelTicket) {
        mPersistentDrops->mDroppedFrames.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (!packets.subChunkPayload.empty()) {
        auto const subTicket = mStreamer.pushExternalPacket(
            protocol::PacketIds::SubChunkPacket,
            packets.subChunkPayload,
            /*isConfiguration=*/false,
            /*isLocalPlayer=*/false,
            mBulkSeekMode
        );
        if (!subTicket) {
            mPersistentDrops->mDroppedFrames.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    acknowledgePersistentColumn(*this, *col);
}

void GameRuntimeReplayBackend::applyPersistentBlockUpdates(format::PersistentBlockUpdates const& batch) {
    if (!mCrossVersionMode || batch.entries.empty()) return;
    auto const dimension = persistentDimension(batch.dimensionId);
    if (!dimension || !mRuntime.capabilities().persistentBlocks) {
        auto const count = static_cast<uint32_t>(batch.entries.size());
        mPersistentDrops->mDroppedBlocks.fetch_add(count, std::memory_order_relaxed);
        return;
    }
    auto& op                                                 = mPendingPersistentOps.emplace_back(batch);
    std::get<format::PersistentBlockUpdates>(op).dimensionId = *dimension;
}

void GameRuntimeReplayBackend::applyPersistentBlockUpdate(format::PersistentBlockUpdateEntry const& entry) {
    if (!mCrossVersionMode) return;
    applyPersistentBlockUpdates({.dimensionId = -1, .entries = {entry}});
}

void GameRuntimeReplayBackend::applyPersistentItemUpdate(format::PersistentItemUpdateEntry const& entry) {
    if (!mCrossVersionMode) return;
    if (!mRuntime.capabilities().persistentItems || !persistentDimension()) {
        mPersistentDrops->mDroppedItems.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    mPendingPersistentOps.emplace_back(entry);
}

void GameRuntimeReplayBackend::clearPendingPersistentOps() {
    mPersistentGeneration->fetch_add(1, std::memory_order_acq_rel);
    mPendingPersistentOps.clear();
}

void GameRuntimeReplayBackend::flushPendingPersistentOps() {
    if (mPendingPersistentOps.empty() || !hasJoinedReplayWorld() || !mRuntime.isInWorld()
        || mDimensionCoordinator.isPending() || !mStreamer.isSettled()
        || (mNativePorts.chunkInjection && !mNativePorts.chunkInjection->isReplaySettled())) {
        return;
    }

    std::vector<PendingPersistentOp> ops(
        std::make_move_iterator(mPendingPersistentOps.begin()),
        std::make_move_iterator(mPendingPersistentOps.end())
    );
    mPendingPersistentOps.clear();
    auto completion = std::make_shared<ports::GameThreadOnceGuard>([inFlight = mPersistentInFlight] {
        inFlight->fetch_sub(1, std::memory_order_acq_rel);
    });
    mPersistentInFlight->fetch_add(1, std::memory_order_acq_rel);
    mRuntime.enqueueGameThread([runtime    = &mRuntime,
                                session    = std::weak_ptr{mPersistentGeneration},
                                generation = mPersistentGeneration->load(),
                                completion = std::move(completion),
                                drops      = mPersistentDrops,
                                ops        = std::move(ops)] {
        for (auto const& op : ops) {
            auto const current = session.lock();
            if (!current || current->load() != generation) break;
            if (auto const* blocks = std::get_if<format::PersistentBlockUpdates>(&op)) {
                auto const result = runtime->applyPersistentBlockUpdatesOnGameThread(*blocks);
                drops->mDroppedBlocks.fetch_add(result.dropped, std::memory_order_relaxed);
            } else {
                auto const& item = std::get<format::PersistentItemUpdateEntry>(op);
                if (!runtime->applyPersistentItemUpdateOnGameThread(item)) {
                    drops->mDroppedItems.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
        completion->finish();
    });
}

void GameRuntimeReplayBackend::beginDimensionChange(int32_t dimensionId) {
    ensureDimension(dimensionId, std::nullopt, mDimensionPollTime.value_or(std::chrono::steady_clock::now()));
}

void GameRuntimeReplayBackend::applyLocalPlayerPayload(std::string_view payload) {
    if ((mInSnapshot && mSnapshotLocalPlayerApplied) || payload.empty()
        || !ports::packetCodec().parseAddPlayerHeader(payload)) {
        mDroppedLocalPlayerPackets.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (mInSnapshot) mSnapshotLocalPlayerApplied = true;
    auto const ticket = mStreamer.pushExternalPacket(
        protocol::PacketIds::AddPlayer,
        payload,
        /*isConfiguration=*/false,
        /*isLocalPlayer=*/true,
        mBulkSeekMode
    );
    if (ticket && mNativePorts.entityView) forwardNativeEntityPacket(protocol::PacketIds::AddPlayer, payload, true);
}

void GameRuntimeReplayBackend::applyEntityMoves(std::span<core::format::EntityMoveSample const> moves) {
    if (mNativePorts.entityView) return mNativePorts.entityView->applyEntityMoves(moves);
    mStreamer.pushExternalEntityMoves(moves, mCurrentTick, mBulkSeekMode);
}

void GameRuntimeReplayBackend::onLocalViewSamples(std::span<ports::ReplayLocalViewSample const> samples) {
    if (mNativePorts.entityView) mNativePorts.entityView->applyLocalViewSamples(samples);
}

void GameRuntimeReplayBackend::holdItemUseBetweenTicks() {
    if (mNativePorts.entityView) mNativePorts.entityView->holdItemUseBetweenTicks();
}

void GameRuntimeReplayBackend::beforePreviewTickAdvance(int nextTick) {
    if (mNativePorts.entityView) mNativePorts.entityView->beforePreviewTickAdvance(nextTick);
}

bool GameRuntimeReplayBackend::shouldDispatchMemorySounds() const noexcept {
    return shouldDispatchReplayMemorySounds(
        MemorySoundDispatchState{
            .seekPending          = mBulkSeekMode || mSeekTargetTick >= 0,
            .processingSnapshot   = mInSnapshot,
            .paused               = mIsPaused,
            .continuousExport     = mExportTimelineActive && !mExportInitializing,
            .dropNewPreviewSounds = audio::preview::shouldDropNewSounds(),
        }
    );
}

void GameRuntimeReplayBackend::onMemorySound(ports::ReplayMemorySoundEvent const& event) {
    if (!shouldDispatchMemorySounds() || !event.blob || event.blob->empty() || !mRuntime.capabilities().memoryAudio) {
        return;
    }

    ports::AudioListenerSample listener;
    {
        std::lock_guard lock(mAudioListenerMutex);
        listener = mAudioListenerSample;
    }
    bool const nativeSpatial = mRuntime.capabilities().nativeSpatialAudio;
    bool const software3D    = event.is3D && !nativeSpatial;
    bool const hasListener =
        listener.valid && std::isfinite(listener.x) && std::isfinite(listener.y) && std::isfinite(listener.z);
    bool const firstPerson = mFollowingRecorderFirstPerson && (!hasListener || listener.followingRecorder);
    float      distance    = -1.0f;
    if (software3D || (!event.is3D && !firstPerson)) {
        if (!hasListener) {
            auto const pose = mRuntime.readLivePose();
            listener        = {pose.x, pose.y, pose.z, pose.positionValid()};
        }
        if (listener.valid) {
            // Memory-sound records have no source position; the recorder is their spatial anchor.
            for (auto const& entity : mRuntime.queryWorldEntities()) {
                if (entity.recorder) {
                    distance = std::hypot(listener.x - entity.x, listener.y - entity.y, listener.z - entity.z);
                    break;
                }
            }
        }
    }

    // Legacy sounds use the existing recorder falloff (expanded range). Modern 3D sounds
    // fade across their authored range even when the runtime can only play a 2D channel.
    float volume = event.volume;
    if (software3D && !event.useLegacyMaxDistance && std::isfinite(distance) && distance >= 0.0f) {
        float const nearDist = std::isfinite(event.minDistance) ? std::max(0.0f, event.minDistance) : 0.0f;
        float const farDist  = std::isfinite(event.maxDistance) && event.maxDistance > nearDist
                                 ? event.maxDistance
                                 : std::max(32.0f, nearDist + 1.0f);
        if (distance >= farDist) return;
        if (distance > nearDist) {
            float const gain  = (farDist - distance) / (farDist - nearDist);
            volume           *= gain * gain;
        }
        distance = -1.0f; // Already attenuated; only apply the common audibility threshold below.
    }
    auto const effectiveVolume = resolveMemorySoundEffectiveVolume(
        volume,
        !event.is3D && firstPerson,
        event.is3D && nativeSpatial,
        event.minDistance,
        event.maxDistance,
        distance
    );
    if (!effectiveVolume) {
        return;
    }
    mRuntime.playMemorySound(
        ports::RuntimeMemorySoundRequest{
            .soundName            = event.soundName,
            .contentHash          = event.contentHash,
            .data                 = event.blob->data(),
            .size                 = event.blob->size(),
            .is3D                 = event.is3D,
            .minDistance          = event.minDistance,
            .maxDistance          = event.maxDistance,
            .volume               = *effectiveVolume,
            .pitch                = event.pitch,
            .useLegacyMaxDistance = event.useLegacyMaxDistance,
            .isTTS                = event.isTTS,
        }
    );
}

void GameRuntimeReplayBackend::onModData(ports::ReplayModRecordEvent const& event) {
    uint32_t const flags = (event.isBaseline ? PLAYBACK_RECORD_BASELINE : PLAYBACK_RECORD_NONE)
                         | (mBulkSeekMode ? PLAYBACK_RECORD_CATCH_UP : 0u);
    integration::ModDataRegistry::instance().deliverModRecord(
        event.channelName,
        event.kind,
        event.version,
        event.tick,
        event.actorRuntimeId,
        flags,
        event.payload
    );
}

void GameRuntimeReplayBackend::onTickAdvanced(int32_t currentTick, bool bulkSeek) {
    mCurrentTick = currentTick;
    mStreamer.setExternalAppliedTick(currentTick);
    flushPendingPersistentOps();
    // A bulk seek only advances the recorded clock; the apply happens once when the seek ends.
    mEnvironment.state().advanceRecordedTime();
    if (!bulkSeek) {
        mEnvironment.enforce(buildEnvironmentSample());
    }
}

void GameRuntimeReplayBackend::setTimeOfDayOverride(std::optional<double> ticks) {
    mEnvironment.setTimeOfDayOverride(ticks);
    mEnvironment.enforce(buildEnvironmentSample());
}

void GameRuntimeReplayBackend::setWeatherOverride(ReplayWeatherMode mode) {
    mEnvironment.setWeatherOverride(mode);
    mEnvironment.enforce(buildEnvironmentSample());
}

void GameRuntimeReplayBackend::setSolidSky(bool enabled, uint32_t color) {
    if (mNativePorts.observerCamera) mNativePorts.observerCamera->setSolidSky(enabled, color);
    else mRuntime.setSolidSky(enabled, color);
}

void GameRuntimeReplayBackend::resetSeekState() {
    bool const wasBulk    = std::exchange(mBulkSeekMode, false);
    mSeekTargetTick       = -1;
    mSeekIsExport         = false;
    mSeekParticlesCleared = false;
    mSeekParticlesStale   = false;
    mLastAgedSeekTick.reset();
    if (wasBulk && mNativePorts.chunkInjection) mNativePorts.chunkInjection->setNativeChunkSuppression(false);
}

void GameRuntimeReplayBackend::resetPauseState() {
    resetSeekState();
    mSeekDrainActive      = false;
    mIsPaused             = false;
    mExportTimelineActive = false;
    syncLevelSimPause(false);
}

bool GameRuntimeReplayBackend::shouldFreezeLevel() const noexcept {
    return mIsPaused && !mExportTimelineActive && mSeekTargetTick < 0 && !mBulkSeekMode && !mInSnapshot
        && hasJoinedReplayWorld();
}

void GameRuntimeReplayBackend::syncLevelSimPause(bool freeze) {
    if (mLevelSimFrozen == freeze) return;
    mRuntime.setLevelSimPaused(freeze);
    mLevelSimFrozen = freeze;
}

bool GameRuntimeReplayBackend::beginClientTick() {
    if (!mNativePorts.worldLaunch) return true;
    auto const world = worldState();
    if (!world.ready || world.dimensionTransitionPending) return false;
    enforceReplayWorldTime();
    return true;
}

void GameRuntimeReplayBackend::onWorldReady() {
    if (mNativePorts.worldLaunch) {
        publishReplayIsolation();
        advanceEnvironmentGeneration();
        (void)mRuntime.takePendingSubChunkRequests();
    }
    publishCompatSnapshot();
}

void GameRuntimeReplayBackend::endClientTick(bool freezeLevel) { syncLevelSimPause(freezeLevel); }

void GameRuntimeReplayBackend::enforceReplayWorldTime(std::optional<float> partialTickOverride) {
    (void)invalidateInjectedEnvironment();
    applyStartGameDaylightStop();
    mEnvironment.enforce(buildEnvironmentSample(partialTickOverride));
    if (mNativePorts.observerCamera) mNativePorts.observerCamera->tickWeatherRendererIfNeeded();
}

void GameRuntimeReplayBackend::advanceEnvironmentGeneration() {
    mEnvironment.advanceWorldGeneration();
    mStartGameDaylightStop = std::make_shared<std::atomic<bool>>(false);
    mEnvTimeTicket.reset();
    mEnvWeatherTicket.reset();
}

void GameRuntimeReplayBackend::applyStartGameDaylightStop() {
    if (!mEnvironment.state().startGameDaylightLocked() || mEnvironment.state().doDaylightCycle()) return;
    auto const token = mStartGameDaylightStop;
    if (token->load()) return;
    auto const sample = buildEnvironmentSample();
    if (!sample.supportsDaylightStop || token->exchange(true)) return;
    ports::WorldWriteGuard const guard{
        .worldGeneration        = sample.worldGeneration,
        .expectedWorldSessionId = sample.worldSessionId,
        .expectedLevelId        = sample.expectedLevelId,
        .expectedWorldName      = sample.expectedWorldName,
    };
    // A failure re-arms only this world's one-shot, even if the backend has since been destroyed.
    mWorldEnvironment.setDaylightCycleStoppedAsync(
        true,
        [token](bool applied) {
            if (!applied) token->store(false);
        },
        guard
    );
}

bool GameRuntimeReplayBackend::invalidateInjectedEnvironment() {
    auto const consumeCompleted = [this](std::optional<ReplayPacketStreamer::PacketTicket>& ticket) {
        if (!ticket) return false;
        if (mStreamer.isPacketTicketStale(*ticket)) {
            ticket.reset();
            return false;
        }
        if (!mStreamer.isPacketTicketCompleted(*ticket)) return false;
        ticket.reset();
        return true;
    };
    bool const timeCompleted    = consumeCompleted(mEnvTimeTicket);
    bool const weatherCompleted = consumeCompleted(mEnvWeatherTicket);
    if (timeCompleted) mEnvironment.invalidateAppliedTime();
    if (weatherCompleted) mEnvironment.invalidateAppliedWeather();
    return timeCompleted || weatherCompleted;
}

void GameRuntimeReplayBackend::onPausedChanged(bool paused) {
    mIsPaused = paused;
    syncLevelSimPause(shouldFreezeLevel());
    enforceReplayWorldTime();
}

void GameRuntimeReplayBackend::onSeekRequested(int targetTick, bool exportSeek, bool forceSnapshot) {
    if (mPendingScreenProbe || mPendingScreenOpen) cancelScreenProbe();
    mSeekDrainActive      = true;
    mSeekTargetTick       = targetTick;
    mSeekIsExport         = exportSeek;
    mSeekParticlesCleared = false;
    mLastAgedSeekTick.reset();
    if (forceSnapshot) mSeekParticlesStale = true;
    syncLevelSimPause(false);
}

void GameRuntimeReplayBackend::beforeSeekCatchUpTick(
    int  currentTick,
    int  targetTick,
    bool exportSeek,
    bool bulkCatchUp
) {
    mSeekDrainActive = true;
    mCurrentTick     = currentTick;
    mSeekTargetTick  = targetTick;
    mSeekIsExport    = exportSeek;
    if (!isInSeekParticleWindow(currentTick, targetTick, exportSeek)) {
        mSeekParticlesCleared = false;
        mSeekParticlesStale   = true;
        return;
    }
    if (!mSeekParticlesCleared) {
        mSeekParticlesCleared = true;
        if (mSeekParticlesStale) {
            mRuntime.clearReplayParticles();
            mSeekParticlesStale = false;
        }
    }
    // A suspended tick may re-enter here after a dimension change or an injection drain.
    if (!bulkCatchUp && mLastAgedSeekTick != currentTick && mRuntime.capabilities().particleAging) {
        mLastAgedSeekTick = currentTick;
        mRuntime.ageReplayParticles();
    }
}

bool GameRuntimeReplayBackend::canRedirectSeekInPlace(int newTargetTick, bool duringChunkInjection) const {
    return mNativePorts.worldLaunch && mSeekTargetTick >= 0 && newTargetTick >= mCurrentTick && !mSeekIsExport
        && !mExportTimelineActive && !mInSnapshot && !shouldInterruptCurrentTick()
        && (!duringChunkInjection || !chunkInjectionHoldsReplay());
}

bool GameRuntimeReplayBackend::onSeekWindowEntered(int /*currentTick*/, int /*targetTick*/, bool /*exportSeek*/) {
    return chunkInjectionHoldsReplay();
}

void GameRuntimeReplayBackend::onSeekRedirectedInPlace(int newTargetTick, bool /*duringChunkInjection*/) {
    if (mPendingScreenProbe || mPendingScreenOpen) cancelScreenProbe();
    mSeekTargetTick = newTargetTick;
}

void GameRuntimeReplayBackend::onSeekFinished(int landedTick, bool resumeAfterSeek) {
    if (mSeekParticlesStale || mSeekIsExport) mRuntime.clearReplayParticles();
    resetSeekState();
    mSeekDrainActive = mInSnapshot || !isReplaySettled();
    mCurrentTick     = landedTick;
    mIsPaused        = !resumeAfterSeek;
    syncLevelSimPause(shouldFreezeLevel());
    enforceReplayWorldTime();
}

void GameRuntimeReplayBackend::setBulkSeekMode(bool active) {
    if (mNativePorts.chunkInjection) mNativePorts.chunkInjection->setNativeChunkSuppression(active);
    mBulkSeekMode = active;
    if (active) {
        syncLevelSimPause(false);
        mSeekDrainActive = true;
        if (mPendingScreenProbe || mPendingScreenOpen) cancelScreenProbe();
    } else {
        syncLevelSimPause(shouldFreezeLevel());
        finishSeekDrainIfSettled();
    }
}

void GameRuntimeReplayBackend::discardQueuedDispatches() {
    mNativeSnapshotPackets.clear();
    if (mNativePorts.chunkInjection) mNativePorts.chunkInjection->clearPendingInjectionQueues();
    clearPendingPersistentOps();
    mStreamer.clearPendingQueues();
    if (mPendingScreenProbe || mPendingScreenOpen) cancelScreenProbe();
}

void GameRuntimeReplayBackend::clearPendingDispatches() {
    discardQueuedDispatches();
    resetSeekState();
    mSeekDrainActive = false;
}

void GameRuntimeReplayBackend::cancelSeekDrain() noexcept {
    // Cancellation ends the seek, but already submitted world writes must still drain.
    try {
        resetSeekState();
        finishSeekDrainIfSettled();
        syncLevelSimPause(shouldFreezeLevel());
    } catch (...) {
        mSessionFailed = true;
    }
}

void GameRuntimeReplayBackend::finishSeekDrainIfSettled() {
    // A preview seek leaves bulk mode before its final particle ticks. Landing or cancellation closes that window.
    if (isSeekDrainPending() && mSeekTargetTick < 0 && !mBulkSeekMode && !mInSnapshot && isReplaySettled()) {
        mSeekDrainActive = false;
    }
}

bool GameRuntimeReplayBackend::isSeekDrainPending() const noexcept {
    return mSeekDrainActive.load(std::memory_order_acquire);
}

void GameRuntimeReplayBackend::onLocalCameraOffset(ports::ReplayCameraOffsetEvent const& event) {
    if (mNativePorts.observerCamera) mNativePorts.observerCamera->applyLocalCameraOffset(event);
}

void GameRuntimeReplayBackend::onPlaybackSpeedChanged(float speed) {
    mPlaybackSpeed = speed;
    if (mNativePorts.observerCamera) mNativePorts.observerCamera->onPlaybackSpeedChanged(speed);
}

void GameRuntimeReplayBackend::onExportCompatCameraChanged(
    state::editing::model::CameraKeyframeMode mode,
    std::optional<std::string_view>           subject
) {
    if (mNativePorts.observerCamera) mNativePorts.observerCamera->onExportCompatCameraChanged(mode, subject);
}

void GameRuntimeReplayBackend::publishCompatSnapshot() const {
    if (!mNativePorts.observerCamera) return;
    integration::CompatSessionSnapshot snapshot{};
    if (mStreamer.hasActiveStream()) {
        snapshot.replayActive      = true;
        snapshot.previewing        = !mExportTimelineActive;
        snapshot.paused            = mIsPaused && !mExportTimelineActive;
        snapshot.catchingUp        = mSeekTargetTick >= 0 || mBulkSeekMode;
        snapshot.firstPersonFollow = mFollowingRecorderFirstPerson;
        snapshot.thirdPersonFollow = mFollowingRecorder && !mFollowingRecorderFirstPerson;
        snapshot.wholeHudHidden    = mHudHidden;
        snapshot.currentTick       = mCurrentTick;
        snapshot.totalTicks        = mTotalTicks;
        snapshot.playbackSpeed     = mPlaybackSpeed;
        snapshot.replayTimeSeconds = mCurrentTick / 20.0;
    }
    mNativePorts.observerCamera->publishCompatSnapshot(snapshot);
}

void GameRuntimeReplayBackend::setObserverPose(keyframe::CameraRenderState const& pose) {
    if (auto* camera = mNativePorts.observerCamera) {
        camera->setObserverPose(pose);
        camera->pinCameraForRender(pose);
        camera->setCameraRoll(pose.roll);
        return;
    }
    mRuntime.applyCameraOverride(pose.x, pose.y, pose.z, pose.yaw, pose.pitch, pose.fov);
}

state::editing::model::Vec3 GameRuntimeReplayBackend::clipCameraRay(
    state::editing::model::Vec3 const& anchor,
    state::editing::model::Vec3 const& target
) const {
    if (mNativePorts.observerCamera) return mNativePorts.observerCamera->clipCameraRay(anchor, target);
    if (!mRuntime.capabilities().blockRaycast || !hasJoinedReplayWorld() || !mRuntime.isInWorld()
        || mDimensionCoordinator.isPending())
        return target;
    float const distance = std::hypot(target.x - anchor.x, target.y - anchor.y, target.z - anchor.z);
    if (!std::isfinite(distance) || distance <= 1e-4f) return target;
    auto const hit = mRuntime.clipCameraRay({anchor.x, anchor.y, anchor.z}, {target.x, target.y, target.z});
    if (!hit) return target;
    return {hit->x, hit->y, hit->z};
}

void GameRuntimeReplayBackend::consumeChunkReceipts() {
    auto* chunks = mNativePorts.chunkInjection;
    for (auto const& receipt : chunks->takeCompletionReceipts()) {
        if (receipt.succeeded) (void)chunks->retainChunk(receipt.dimensionId, receipt.column);
        else ++mFailedNativeChunks;
    }
}

ports::InjectionDrainStatus GameRuntimeReplayBackend::drainPendingInjection(
    std::optional<std::chrono::steady_clock::time_point> deadline,
    bool                                                 isExportSeek
) {
    if (!mNativePorts.chunkInjection) return ports::InjectionDrainStatus::Idle;
    auto const status = mNativePorts.chunkInjection->drainPendingInjection(deadline, isExportSeek);
    consumeChunkReceipts();
    return status;
}

bool GameRuntimeReplayBackend::chunkInjectionHoldsReplay() const noexcept {
    return mNativePorts.chunkInjection && mNativePorts.chunkInjection->chunkInjectionHoldsReplay();
}

bool GameRuntimeReplayBackend::flushSeekLandingChunks() {
    if (!mNativePorts.chunkInjection) return true;
    bool const ok = mNativePorts.chunkInjection->flushSeekLandingChunks();
    consumeChunkReceipts();
    return ok;
}

bool GameRuntimeReplayBackend::isReplaySettled() const {
    return !mStreamer.drainState().anyPending() && mPendingPersistentOps.empty()
        && mPersistentInFlight->load(std::memory_order_acquire) == 0 && !worldState().dimensionTransitionPending
        && (!mNativePorts.chunkInjection || mNativePorts.chunkInjection->isReplaySettled());
}

void GameRuntimeReplayBackend::moveExportObserver(keyframe::CameraRenderState const& pose) { setObserverPose(pose); }

void GameRuntimeReplayBackend::onExportTimeline(bool active) {
    mExportTimelineActive = active;
    syncLevelSimPause(shouldFreezeLevel());
    mRuntime.setExportTimelineActive(active);
    mExportInitializing = active;
    if (active && mScreenGeneration) closeScreenPreview();
}

void GameRuntimeReplayBackend::onExportInitFinished() {
    mExportInitializing = false;
    syncPreviewAfterSeek();
}

void GameRuntimeReplayBackend::resetScreenPreview() {
    cancelScreenProbe();
    mScreenPreviewState.reset();
    mWaitingForScreenClose        = false;
    mFollowingRecorder            = false;
    mFollowingRecorderFirstPerson = false;
    mExportInitializing           = false;
    (void)mRuntime.setContainerKeepOpen(false);
}

void GameRuntimeReplayBackend::cancelScreenProbe() {
    if (mScreenGeneration) mScreenGeneration->fetch_add(1, std::memory_order_acq_rel);
    mPendingScreenProbe.reset();
    if (auto pending = std::move(mPendingScreenOpen)) {
        using State = PendingScreenOpen::State;
        // The native open may have succeeded since our last poll. Queue its close before any replacement.
        if (pending->state.exchange(State::Cancelled) == State::Completed) {
            auto [id, payload] = screenClosePacket(pending->preview);
            dispatchScreenPacket(id, std::move(payload), true);
        }
    }
}

bool GameRuntimeReplayBackend::isWaitingForScreenClose() const noexcept {
    return mWaitingForScreenClose.load(std::memory_order_acquire);
}

ports::MutationGateStatus GameRuntimeReplayBackend::prepareMutationForSnapshot() {
    return prepareMutationForSeek(0, false);
}

ports::MutationGateStatus GameRuntimeReplayBackend::prepareMutationForSeek(int targetTick, bool fastForward) {
    if (!mRuntime.capabilities().screenPreview) return ports::MutationGateStatus::Ready;
    bool const keep = fastForward && mScreenPreviewState.activeMatchesLanding(targetTick);
    if (!keep && closeScreenPreview() && mScreenPreviewState.tryBeginCloseWaitTick()) {
        mWaitingForScreenClose = true;
        return ports::MutationGateStatus::Wait;
    }
    mScreenPreviewState.resetCloseWaitTicks();
    mWaitingForScreenClose = false;
    return ports::MutationGateStatus::Ready;
}

void GameRuntimeReplayBackend::setFollowingRecorder(bool following, bool firstPerson) {
    // The caller resolves manual, timeline and preview cameras. Perspective only affects audio.
    mFollowingRecorderFirstPerson = following && firstPerson;
    if (mFollowingRecorder == following) return;
    mFollowingRecorder = following;
    if (following) {
        if (canOpenScreenPreview()) {
            if (auto const* wanted = mScreenPreviewState.recordedScreenOpenAt(mCurrentTick)) openScreenPreview(*wanted);
        }
    } else {
        if (mScreenPreviewState.active() || mPendingScreenOpen) closeScreenPreview();
        else cancelScreenProbe();
        mScreenPreviewState.resetTriedOpenTick();
    }
}

void GameRuntimeReplayBackend::syncPreviewAfterSeek() {
    syncLevelSimPause(shouldFreezeLevel());
    enforceReplayWorldTime();
    if (!mScreenGeneration || mScreenPreviewState.activeMatchesLanding(mCurrentTick)) return;
    auto const* wanted = mScreenPreviewState.recordedScreenOpenAt(mCurrentTick);
    if (mScreenPreviewState.active() || !wanted) closeScreenPreview();
    if (wanted) openScreenPreview(*wanted);
}

void GameRuntimeReplayBackend::afterReplayTickAdvanced(bool bulkCatchUp) {
    if (!bulkCatchUp) syncLevelSimPause(shouldFreezeLevel());
    if (!mScreenGeneration || bulkCatchUp || mBulkSeekMode || mInSnapshot) return;
    consumeScreenProbe();
    if (!mScreenPreviewState.active()) {
        if (!canOpenScreenPreview() || mPendingScreenProbe || mPendingScreenOpen) return;
        auto const* wanted = mScreenPreviewState.recordedScreenOpenAt(mCurrentTick);
        if (wanted && wanted->openTick != mScreenPreviewState.triedOpenTick()) openScreenPreview(*wanted);
        return;
    }
    if (!mFollowingRecorder || mDimensionCoordinator.isPending()) {
        closeScreenPreview();
    } else if (mScreenPreviewState.incrementPreviewTicks() >= ReplayScreenPreviewState::kNativeCloseCheckMinTicks
               && mRuntime.topScreenName() == "hud_screen") {
        cancelScreenProbe();
        (void)mRuntime.setContainerKeepOpen(false);
        mScreenPreviewState.clearActive();
    }
}

void GameRuntimeReplayBackend::trackScreenPacket(uint16_t packetId, std::string_view payload) {
    consumeScreenOpen();
    bool const seeking = mBulkSeekMode || mInSnapshot;
    if (isScreenPreviewCloser(packetId)) {
        std::optional<int> closeId;
        if (packetId == protocol::PacketIds::ContainerClose) {
            auto const close = ports::packetCodec().parseContainerCloseHeader(payload);
            if (close && close->containerId != -1) closeId = close->containerId;
        }
        if (mScreenPreviewState.recordClose(packetId, closeId, mCurrentTick, seeking)) closeScreenPreview();
        auto const closes = [&](ActiveScreenPreview const& preview) {
            return packetId != protocol::PacketIds::ContainerClose
                || (isContainerScreenOpener(preview.packetId) && (!closeId || *closeId == preview.id));
        };
        if ((mPendingScreenProbe && closes(mPendingScreenProbe->preview))
            || (mPendingScreenOpen && closes(mPendingScreenOpen->preview))) {
            cancelScreenProbe();
        }
        return;
    }

    auto const header = screenHeader(packetId, payload);
    if (!header) return;
    auto const tracked = mScreenPreviewState.recordOpen(packetId, header->containerId, mCurrentTick, payload, seeking);
    if (tracked.shouldDispatchTradeRefresh) {
        dispatchScreenPacket(packetId, std::string(payload));
        return;
    }
    if (tracked.shouldReplaceActive) closeScreenPreview();
    if (tracked.shouldOpenNow && tracked.screen) {
        if (tracked.updatedTradeInPlace && (mPendingScreenProbe || mPendingScreenOpen)) cancelScreenProbe();
        openScreenPreview(*tracked.screen);
    }
}

bool GameRuntimeReplayBackend::canOpenScreenPreview() const {
    return mScreenGeneration && mFollowingRecorder && mSeekTargetTick < 0 && !mBulkSeekMode && !mInSnapshot
        && !mExportInitializing && !isWaitingForScreenClose() && !mScreenPreviewState.active()
        && !mDimensionCoordinator.isPending() && hasJoinedReplayWorld() && mRuntime.isInWorld();
}

void GameRuntimeReplayBackend::openScreenPreview(RecordedScreen const& screen) {
    if (!canOpenScreenPreview()) return;
    if (mPendingScreenProbe && mPendingScreenProbe->preview.shows(screen)) return;
    if (mPendingScreenOpen && mPendingScreenOpen->preview.shows(screen)) return;
    cancelScreenProbe();
    auto const header = screenHeader(screen.packetId, screen.payload);
    if (!header) return;
    ActiveScreenPreview const
               preview{screen.packetId, screen.id, header->containerType, screen.openTick, header->entityUniqueId};
    bool const entity = preview.entityRaw != -1 && preview.entityRaw != 0;
    bool const block  = screen.packetId == protocol::PacketIds::ContainerOpen && requiresBlockEntity(preview.type);
    auto const check  = [runtime = &mRuntime, entity, block, h = *header] {
        if (entity) return runtime->hasEntity(h.entityUniqueId);
        return !block || runtime->hasBlockEntity(h.blockX, h.blockY, h.blockZ);
    };
    if ((!entity && !block) || mRuntime.isOnGameThread()) {
        if (check()) queueScreenOpen(preview, screen.payload);
        return;
    }

    // Only publish the world query result from the game thread. The replay thread owns all preview state.
    auto probe        = std::make_shared<PendingScreenProbe>();
    probe->generation = mScreenGeneration->load();
    probe->preview    = preview;
    probe->payload    = screen.payload;
    auto completion =
        std::make_shared<ports::GameThreadOnceGuard>([probe] { probe->done.store(true, std::memory_order_release); });
    mPendingScreenProbe = probe;
    mRuntime.enqueueGameThread([session = std::weak_ptr{mScreenGeneration}, probe, check, completion] {
        auto const current = session.lock();
        if (current && current->load() == probe->generation) probe->found = check();
        completion->finish();
    });
}

void GameRuntimeReplayBackend::consumeScreenProbe() {
    consumeScreenOpen();
    if (!mPendingScreenProbe || !mPendingScreenProbe->done.load(std::memory_order_acquire)) return;
    auto probe = std::move(mPendingScreenProbe);
    if (probe->found && canOpenScreenPreview() && probe->generation == mScreenGeneration->load()) {
        queueScreenOpen(probe->preview, std::move(probe->payload));
    }
}

void GameRuntimeReplayBackend::queueScreenOpen(ActiveScreenPreview preview, std::string payload) {
    using State         = PendingScreenOpen::State;
    auto pending        = std::make_shared<PendingScreenOpen>();
    pending->generation = mScreenGeneration->load();
    pending->preview    = preview;
    mPendingScreenOpen  = pending;
    // A dropped task must release the pending slot just like an explicit injection failure.
    auto completion = std::make_shared<ports::GameThreadOnceGuard>([pending] {
        auto expected = State::Pending;
        pending->state.compare_exchange_strong(expected, State::Rejected);
    });
    mRuntime.enqueueGameThread([runtime = &mRuntime,
                                session = std::weak_ptr{mScreenGeneration},
                                pending,
                                completion = std::move(completion),
                                payload    = std::move(payload)] {
        auto const current = session.lock();
        if (current && current->load() == pending->generation
            && runtime->injectPacketOnGameThread(pending->preview.packetId, payload)) {
            auto expected = State::Pending;
            if (!pending->state.compare_exchange_strong(expected, State::Completed) && expected == State::Cancelled) {
                // Cancellation raced native injection. Undo it here, ahead of the next queued opener.
                auto [id, close] = screenClosePacket(pending->preview);
                (void)runtime->injectPacketOnGameThread(id, close);
            }
        }
        completion->finish();
    });
    consumeScreenOpen(); // Inline game-thread dispatch may already have completed.
}

void GameRuntimeReplayBackend::consumeScreenOpen() {
    if (!mPendingScreenOpen) return;
    using State = PendingScreenOpen::State;
    if (!canOpenScreenPreview() || mPendingScreenOpen->generation != mScreenGeneration->load()) {
        cancelScreenProbe();
        return;
    }
    auto const state = mPendingScreenOpen->state.load();
    if (state == State::Pending) return;
    auto const preview = mPendingScreenOpen->preview;
    if (state == State::Completed && isContainerScreenOpener(preview.packetId)
        && !mRuntime.setContainerKeepOpen(true)) {
        // The opener was already injected. Cancel while the completed slot still owns its matching close.
        cancelScreenProbe();
        (void)mRuntime.setContainerKeepOpen(false);
        return;
    }
    mPendingScreenOpen.reset();
    if (state != State::Completed) return;
    mScreenPreviewState.setActive(preview);
}

void GameRuntimeReplayBackend::dispatchScreenPacket(uint16_t packetId, std::string payload, bool closing) {
    if (!mScreenGeneration || !hasJoinedReplayWorld() || !mRuntime.isInWorld()) return;
    // A replacement invalidates a queued opener, but its predecessor's close must still run in this world.
    mRuntime.enqueueGameThread([runtime    = &mRuntime,
                                session    = std::weak_ptr{mScreenGeneration},
                                generation = mScreenGeneration->load(),
                                closing,
                                packetId,
                                payload = std::move(payload)] {
        auto const current = session.lock();
        if (!current || (!closing && current->load() != generation)) return;
        (void)runtime->injectPacketOnGameThread(packetId, payload);
    });
}

bool GameRuntimeReplayBackend::closeScreenPreview() {
    cancelScreenProbe();
    (void)mRuntime.setContainerKeepOpen(false);
    if (auto const& active = mScreenPreviewState.active()) {
        auto [id, payload] = screenClosePacket(*active);
        dispatchScreenPacket(id, std::move(payload), true);
        mScreenPreviewState.clearActive();
    }
    auto const top = mRuntime.topScreenName();
    if (!isReplayPoppableScreen(top)) return false;
    (void)mRuntime.popTopScreenIfExpected(top);
    return true;
}

void GameRuntimeReplayBackend::applyEntityVisibility(
    state::editing::model::SceneVisibility const& visibility,
    uint64_t                                      subjectGeneration
) {
    if (auto const update = mEntityVisibility.computeUpdate(
            visibility,
            static_cast<std::size_t>(subjectGeneration),
            [this](std::string_view key) { return mStreamer.resolveSubjectRawId(key); }
        )) {
        if (mNativePorts.entityView) mNativePorts.entityView->setEntityVisibility(*update);
        else mRuntime.setEntityVisibility(*update);
        if (mNativePorts.observerCamera) mNativePorts.observerCamera->setHideParticles(update->hideParticles);
    }
}

void GameRuntimeReplayBackend::clearEntityVisibility() {
    mEntityVisibility.invalidate();
    if (mNativePorts.entityView) mNativePorts.entityView->clearEntityVisibility();
    else mRuntime.clearEntityVisibility();
    if (mNativePorts.observerCamera) mNativePorts.observerCamera->setHideParticles(false);
}

void GameRuntimeReplayBackend::invalidateEntityVisibility() noexcept { mEntityVisibility.invalidate(); }

DimensionEnsureOutcome GameRuntimeReplayBackend::ensureDimension(
    int32_t                               dimensionId,
    std::optional<ports::LivePose>        pose,
    std::chrono::steady_clock::time_point now
) {
    auto const outcome = mDimensionCoordinator.ensure(dimensionId, pose, false, now, [this] {
        if (!mRuntime.capabilities().dimensionChange) return false;
        resetNativeFollowPresentation();
        advanceEnvironmentGeneration();
        if (mRuntime.capabilities().screenPreview) (void)closeScreenPreview();
        discardQueuedDispatches();
        mStreamer.resetDimensionScopedState(mRuntime.subChunkRequestCount());
        mEntityVisibility.invalidate();
        publishReplayIsolation(true);
        return true;
    });
    if (outcome == DimensionEnsureOutcome::Ready) {
        // The runtime may have completed the switch before ensure() observed the request.
        if (dimensionId >= 0 && mAcceptedDimensionId >= 0 && dimensionId != mAcceptedDimensionId) {
            resetNativeFollowPresentation();
            if (mRuntime.capabilities().screenPreview) (void)closeScreenPreview();
            mStreamer.clearAcceptedNativeEntities();
            mEntityVisibility.invalidate();
            setAudioListenerSample({});
        }
        if (dimensionId >= 0 && dimensionId != mAcceptedDimensionId) advanceEnvironmentGeneration();
        mAcceptedDimensionId = dimensionId;
    } else if (outcome == DimensionEnsureOutcome::Failed) {
        mDimensionTransitionFailed = true;
        publishReplayIsolation(false);
    }
    return outcome;
}

void GameRuntimeReplayBackend::pollDimensionTransition(std::chrono::steady_clock::time_point now) {
    auto const outcome = mDimensionCoordinator.poll(now);
    if (outcome == DimensionPollOutcome::Completed) {
        advanceEnvironmentGeneration();
        mAcceptedDimensionId = mDimensionCoordinator.lastCompletedDimensionId();
        discardQueuedDispatches();
        mStreamer.resetDimensionScopedState(mRuntime.subChunkRequestCount());
        mStreamer.clearAcceptedNativeEntities();
        setAudioListenerSample({});
        mEntityVisibility.invalidate();
    } else if (outcome == DimensionPollOutcome::Failed) {
        mDimensionTransitionFailed = true;
    } else {
        return;
    }
    publishReplayIsolation(false);
}

void GameRuntimeReplayBackend::publishReplayIsolation(std::optional<bool> dimensionPendingOverride) {
    if (mNativePorts.worldLaunch) {
        bool const active  = mStreamer.hasActiveStream();
        bool const joined  = active && hasJoinedReplayWorld();
        bool const pending = dimensionPendingOverride.value_or(mDimensionCoordinator.isPending());
        mRuntime.setReplayIsolation(active, joined, joined && !pending);
        return;
    }
    auto const phase = mLifecycle.phase();
    if (phase == ReplayWorldPhase::InReplayWorld) {
        mRuntime.setReplayIsolation(true, true, !dimensionPendingOverride.value_or(mDimensionCoordinator.isPending()));
    } else if (phase == ReplayWorldPhase::LeavingExistingWorld || phase == ReplayWorldPhase::LaunchingWorld) {
        mRuntime.setReplayIsolation(true, false, false);
    } else {
        mRuntime.setReplayIsolation(false, false, false);
    }
}

ports::WorldEnvironmentSample
GameRuntimeReplayBackend::buildEnvironmentSample(std::optional<float> partialTickOverride) const {
    bool const                    inWorld = mRuntime.isInWorld();
    ports::WorldEnvironmentSample sample;
    if (inWorld) {
        auto const localDimensionId = mRuntime.dimensionRuntime().readDimensionTransitionSnapshot().localDimensionId;
        if (localDimensionId >= 0) {
            sample.dimensionId = localDimensionId;
        } else if (mAcceptedDimensionId >= 0 && !mDimensionCoordinator.isPending()) {
            sample.dimensionId = mAcceptedDimensionId;
        }
    }
    sample.sessionActive         = true;
    sample.hasPlayer             = inWorld;
    sample.paused                = mIsPaused;
    sample.seekTargetTick        = mSeekTargetTick;
    sample.worldGeneration       = mEnvironment.worldGeneration();
    sample.worldSessionId        = mRuntime.worldSessionId();
    sample.expectedLevelId       = mLifecycle.activeLevelId();
    sample.expectedWorldName     = mExpectedWorldName;
    sample.supportsLevelTimeRead = false;
    sample.supportsWeatherWrite  = inWorld && sample.dimensionId.has_value();
    sample.supportsFogWrite      = false;
    sample.supportsDaylightStop  = inWorld;
    sample.hasWeather            = sample.supportsWeatherWrite;
    if (partialTickOverride) {
        sample.partialTickOverridePresent = true;
        sample.partialTickOverride        = *partialTickOverride;
    }
    return sample;
}

void GameRuntimeReplayBackend::GameRuntimeWorldEnvironment::applyLevelTimeAsync(
    int                           ticks,
    ApplyCallback                 onComplete,
    ports::WorldWriteGuard const& guard
) {
    mRuntime.applyWorldTimeAsync(ticks, std::move(onComplete), guard);
}

void GameRuntimeReplayBackend::GameRuntimeWorldEnvironment::writeWeatherAsync(
    float                         rain,
    float                         lightning,
    bool                          writeFog,
    float                         fog,
    ApplyCallback                 onComplete,
    ports::WorldWriteGuard const& guard
) {
    mRuntime.pinWeatherAsync(rain, lightning, fog, writeFog, std::move(onComplete), guard);
}

void GameRuntimeReplayBackend::GameRuntimeWorldEnvironment::setDaylightCycleStoppedAsync(
    bool                          stopped,
    ApplyCallback                 onComplete,
    ports::WorldWriteGuard const& guard
) {
    mRuntime.setDaylightCycleStoppedAsync(stopped, std::move(onComplete), guard);
}

void GameRuntimeReplayBackend::GameRuntimeWorldEnvironment::publishTimeState(
    int   recordedTicks,
    bool  daylightRunning,
    float partialTick
) {
    mRuntime.publishWorldTimeState(recordedTicks, daylightRunning, partialTick);
}

void GameRuntimeReplayBackend::GameRuntimeWorldEnvironment::publishTimeOverride(std::optional<double> ticks) {
    mRuntime.publishWorldTimeOverride(ticks);
}

void GameRuntimeReplayBackend::GameRuntimeWorldEnvironment::publishWeatherOverride(ReplayWeatherMode mode) {
    mRuntime.publishWeatherOverride(mode);
}

void GameRuntimeReplayBackend::resetDimensionTracking() noexcept {
    mDimensionCoordinator.reset();
    mAcceptedDimensionId       = -1;
    mDimensionTransitionFailed = false;
}

std::optional<ports::CapturedCameraPose> GameRuntimeReplayBackend::captureClientCamera() const {
    if (mNativePorts.observerCamera) return mNativePorts.observerCamera->captureClientCamera();
    ports::LivePose const pose = mRuntime.readLivePose();
    if (!pose.valid) {
        return std::nullopt;
    }

    return ports::CapturedCameraPose{
        .x     = static_cast<double>(pose.x),
        .y     = static_cast<double>(pose.y),
        .z     = static_cast<double>(pose.z),
        .yaw   = pose.yaw,
        .pitch = pose.pitch,
        .roll  = 0.0f,
        .fov   = (std::isfinite(pose.fov) && pose.fov > 1.0f) ? pose.fov : 70.0f,
    };
}

} // namespace playback::core::replay
