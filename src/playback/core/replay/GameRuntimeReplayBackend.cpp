#include "playback/core/replay/GameRuntimeReplayBackend.h"

#include "playback/CompatApi.h"
#include "playback/core/format/ByteBuffer.h"
#include "playback/core/protocol/BedrockWireCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/replay/ReplayMemorySoundCache.h"
#include "playback/core/replay/ReplayPacketPolicy.h"
#include "playback/core/replay/ReplayStartGameEnvironment.h"
#include "playback/integration/ModDataRegistry.h"
#include "playback/ports/PacketCodec.h"
#include "playback/ports/PlatformHost.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace playback::core::replay {

namespace {

// ChangeDimension payload starts with a zigzag varint dimension id (protocol packet 61).
// A short or truncated payload is not a dimension change; the runtime still receives the bytes as-is.
[[nodiscard]] std::optional<int32_t> readChangeDimensionId(std::string_view payload) {
    format::ByteBuffer buf(payload);
    auto const         dimension = buf.getVarInt();
    if (!dimension) {
        return std::nullopt;
    }
    return dimension.value();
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

} // namespace

struct GameRuntimeReplayBackend::PendingScreenProbe {
    uint64_t            generation{};
    ActiveScreenPreview preview;
    std::string         payload;
    bool                found{false};
    std::atomic<bool>   done{false};
};

GameRuntimeReplayBackend::GameRuntimeReplayBackend(ports::IGameRuntime& runtime) : mRuntime(runtime) {
    setTargetGameVersion(ports::platformHost().currentGameVersion());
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
    mEntityVisibility.invalidate();
    mRuntime.clearEntityVisibility();
    mRuntime.setExportTimelineActive(false);
    mRuntime.unmountReplayResourcePacks();
    mRuntime.setWorldEnvActive(false);
}

void GameRuntimeReplayBackend::setWorldPlatformId(int32_t platformId) noexcept {
    mWorldPlatformId.store(platformId, std::memory_order_release);
    mHasWorldPlatformId.store(true, std::memory_order_release);
}

void GameRuntimeReplayBackend::setTargetGameVersion(std::string version) {
    mIncludeClientBiomeUpdate = protocol::isGameVersionAtLeast(version, 60);
}

ports::IGameRuntime& GameRuntimeReplayBackend::runtime() noexcept { return mRuntime; }

ports::IGameRuntime const& GameRuntimeReplayBackend::runtime() const noexcept { return mRuntime; }

ReplayWorldLifecycle& GameRuntimeReplayBackend::lifecycle() noexcept { return mLifecycle; }

ReplayWorldLifecycle const& GameRuntimeReplayBackend::lifecycle() const noexcept { return mLifecycle; }

ReplayPacketStreamer& GameRuntimeReplayBackend::streamer() noexcept { return mStreamer; }

ReplayPacketStreamer const& GameRuntimeReplayBackend::streamer() const noexcept { return mStreamer; }

ReplayDimensionTransitionTracker& GameRuntimeReplayBackend::dimensionTracker() noexcept { return mDimensionTracker; }

ReplayDimensionTransitionTracker const& GameRuntimeReplayBackend::dimensionTracker() const noexcept {
    return mDimensionTracker;
}

void GameRuntimeReplayBackend::setDimensionPollTime(std::optional<std::chrono::steady_clock::time_point> now) noexcept {
    mDimensionPollTime = now;
}

ports::ReplayBackendCapabilities GameRuntimeReplayBackend::capabilities() const noexcept {
    auto const caps = mRuntime.capabilities();
    return ports::ReplayBackendCapabilities{
        .supportsLiveWorld        = true,
        .supportsSeekFreeze       = caps.seekFreeze,
        .supportsDimensionChange  = true,
        .supportsPersistentChunks = caps.packetReplay && caps.persistentBlocks && caps.persistentItems,
        .supportsResourcePacks    = caps.resourcePacks,
        .supportsMemoryAudio      = caps.memoryAudio,
        .supportsModData          = true,
        .supportsScreenPreview    = caps.screenPreview,
        .supportsBlockRaycast     = caps.blockRaycast,
    };
}

void GameRuntimeReplayBackend::onArchiveOpened(ports::ReplayArchiveContext const& context) {
    clearPendingPersistentOps();
    mCrossVersionMode      = context.compatibilityReport.mode != format::ReplayCompatibilityMode::SameProtocol;
    mUsingPersistentChunks = context.usingPersistentChunks;
    mStorageVersion        = static_cast<uint8_t>(std::clamp(context.meta.storageVersion, 0, 255));
    mPersistentDrops       = std::make_shared<PersistentDrops>();
}

void GameRuntimeReplayBackend::mergeCompatibilityStats(format::ReplayCompatibilityReport& report) const {
    report.droppedFrames += mPersistentDrops->mDroppedFrames.load(std::memory_order_relaxed);
    report.droppedBlocks += mPersistentDrops->mDroppedBlocks.load(std::memory_order_relaxed);
    report.droppedItems  += mPersistentDrops->mDroppedItems.load(std::memory_order_relaxed);
}

bool GameRuntimeReplayBackend::enterReplayWorld(ReplayWorldSpec const& spec, std::string* error) {
    resetPauseState();
    clearPendingPersistentOps();
    resetScreenPreview();
    mSeekDrainActive = false;
    auto const caps = mRuntime.capabilities();
    if (!caps.worldLaunch && !mRuntime.isInWorld()) {
        if (error != nullptr) {
            *error = "replay world launcher not ready and not in world";
        }
        return false;
    }

    ReplayWorldSpec effectiveSpec = spec;
    if (mHasWorldPlatformId.load(std::memory_order_acquire)) {
        effectiveSpec.platformId = mWorldPlatformId.load(std::memory_order_acquire);
    }

    mStreamer.beginExternalStream();
    auto const outcome = mLifecycle.beginReplayWorld(mRuntime, effectiveSpec);
    if (!outcome.ok) {
        mStreamer.endExternalStream();
        if (error != nullptr) {
            *error = outcome.error;
        }
        return false;
    }
    if (caps.screenPreview) mScreenGeneration = std::make_shared<std::atomic<uint64_t>>(0);
    mBulkSeekMode = false;
    mCurrentTick  = 0;
    resetDimensionTracking();
    mScoreboardTracker.clear();
    mInSnapshot = false;
    mEnvironment.reset();
    mStartGameDaylightStopSent = false;
    mEntityVisibility.invalidate();
    mRuntime.clearEntityVisibility();
    mRuntime.setWorldEnvActive(true);
    if (!effectiveSpec.replayFile.empty()) {
        (void)mRuntime.mountReplayResourcePacks(effectiveSpec.replayFile);
    }
    integration::ModDataRegistry::instance().beginReplaySession();
    mModSessionActive = true;

    if (error != nullptr) {
        error->clear();
    }
    return true;
}

void GameRuntimeReplayBackend::leaveReplayWorld() {
    resetPauseState();
    clearPendingPersistentOps();
    if (mRuntime.capabilities().screenPreview
        && (mScreenPreviewState.active() || isReplayPoppableScreen(mRuntime.topScreenName()))) {
        (void)closeScreenPreview();
    }
    resetScreenPreview();
    mSeekDrainActive = false;
    mStreamer.endExternalStream();
    mRuntime.clearMemorySoundCache();
    if (mModSessionActive) {
        mModSessionActive = false;
        integration::ModDataRegistry::instance().endReplaySession();
    }
    mBulkSeekMode = false;
    mCurrentTick  = 0;
    resetDimensionTracking();
    mScoreboardTracker.clear();
    mInSnapshot = false;
    mEnvironment.reset();
    mStartGameDaylightStopSent = false;
    mEntityVisibility.invalidate();
    mRuntime.clearEntityVisibility();
    mRuntime.setExportTimelineActive(false);
    mRuntime.unmountReplayResourcePacks();
    mRuntime.setSolidSky(false, 0);
    mRuntime.setWorldEnvActive(false);
    mRuntime.clearCameraOverride();
    mLifecycle.beginStop(mRuntime);
}

void GameRuntimeReplayBackend::tickWorldLifecycle(float dtSeconds) {
    auto const outcome = mLifecycle.tick(mRuntime, dtSeconds);
    if (outcome.launchFailed || outcome.justFinishedCleanup) {
        resetPauseState();
        clearPendingPersistentOps();
        resetScreenPreview();
        mSeekDrainActive = false;
        mStreamer.endExternalStream();
        if (mModSessionActive) {
            mModSessionActive = false;
            integration::ModDataRegistry::instance().endReplaySession();
        }
        mBulkSeekMode = false;
        mCurrentTick  = 0;
        resetDimensionTracking();
        mScoreboardTracker.clear();
        mInSnapshot = false;
        mEnvironment.reset();
        mStartGameDaylightStopSent = false;
        mEntityVisibility.invalidate();
        mRuntime.clearEntityVisibility();
        mRuntime.setExportTimelineActive(false);
        mRuntime.unmountReplayResourcePacks();
        mRuntime.setSolidSky(false, 0);
        mRuntime.setWorldEnvActive(false);
        mRuntime.clearCameraOverride();
    }

    if (!mLifecycle.hasJoinedReplayWorld() || !mStreamer.hasActiveStream()) {
        return;
    }

    // PC polls from the client control plane once a replay world is joined (ReplaySession::updateControlPlane).
    pollDimensionTransition(mDimensionPollTime.value_or(std::chrono::steady_clock::now()));
    consumeScreenProbe();

    if (outcome.justEnteredReplayWorld) {
        (void)mRuntime.takePendingSubChunkRequests();
    }

    uint64_t const                 subChunkReqCount = mRuntime.subChunkRequestCount();
    std::vector<std::string> const subChunkRequests = mRuntime.takePendingSubChunkRequests();
    mStreamer.tickSubChunkWaves(dtSeconds, subChunkReqCount, subChunkRequests);
    mStreamer.dispatchInjectBatch(mRuntime, true);
    flushPendingPersistentOps();
    if (!mBulkSeekMode && !mInSnapshot && isReplaySettled()) mSeekDrainActive = false;
}

ports::ReplayWorldState GameRuntimeReplayBackend::worldState() const {
    bool const joined        = mLifecycle.hasJoinedReplayWorld();
    bool const transitioning = mLifecycle.isTransitioning();
    bool const inWorld       = mRuntime.isInWorld();

    return ports::ReplayWorldState{
        .active                     = mLifecycle.phase() != ReplayWorldPhase::Idle,
        .joined                     = joined,
        .ready                      = joined && inWorld,
        .transitioning              = transitioning,
        .dimensionTransitionPending = mDimensionTracker.isPending(),
        .statusBanner               = mLifecycle.statusBanner(),
    };
}

void GameRuntimeReplayBackend::sweepOrphanWorldsIfIdle() { mLifecycle.sweepOrphanWorldsIfIdle(mRuntime); }

void GameRuntimeReplayBackend::beginSnapshot(int32_t chunkIndex, core::format::PlaybackSnapshotContext const& ctx) {
    (void)chunkIndex;
    clearPendingPersistentOps();
    mSeekDrainActive = true;
    cancelScreenProbe();
    // PC chooses the dimension from snapshotContext.dimensionId before applying the snapshot
    // (ReplaySession::applySnapshot -> ensureReplayDimension). A matching id is not a change.
    noteRecordedDimension(ctx.dimensionId, mDimensionPollTime.value_or(std::chrono::steady_clock::now()));
    mInSnapshot = true;
    mRuntime.clearReplayParticles();
    if (mModSessionActive) {
        integration::ModDataRegistry::instance().resetReplayChannels();
    }
    mEnvironment.state().restoreInitialDaylightCycle();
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
    flushPendingPersistentOps();
    if (!mBulkSeekMode && isReplaySettled()) mSeekDrainActive = false;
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
        if (mEnvironment.state().startGameDaylightLocked() && !mStartGameDaylightStopSent) {
            mWorldEnvironment.setDaylightCycleStopped(true);
            mStartGameDaylightStopSent = true;
        }
        mEnvironment.enforce(androidEnvironmentSample(mRuntime.isInWorld()));
    }
    mStreamer.pushExternalPacket(packetId, payload, /*isConfiguration=*/true, /*isLocalPlayer=*/false, mBulkSeekMode);
}

void GameRuntimeReplayBackend::applyGamePacket(uint16_t packetId, std::string_view payload) {
    if (mUsingPersistentChunks && capabilities().supportsPersistentChunks
        && shouldDropCrossVersionBlockEdit(packetId, mCrossVersionMode, mStorageVersion)) {
        return;
    }
    if (mRuntime.capabilities().screenPreview) {
        if (isScreenPreviewPacket(packetId)) {
            trackScreenPacket(packetId, payload);
            return;
        }
        if (packetId == protocol::PacketIds::RemoveActor) {
            if (auto const id = ports::packetCodec().parseRemoveActorUniqueId(payload)) {
                if (mScreenPreviewState.shouldCloseForRemovedActor(*id)) closeScreenPreview();
                if (mPendingScreenProbe && mPendingScreenProbe->preview.entityRaw == *id) cancelScreenProbe();
            }
        }
    }
    // Android has no chunk-injection flag, so only the snapshot window swallows Always-Day rules.
    // Observed before the packet is pushed, matching the previous inline order.
    ObserveResult const observed = mEnvironment.observe(
        packetId,
        payload,
        /*processingSnapshot=*/mInSnapshot,
        /*chunkInjectionPending=*/false,
        /*timelineChunksStreaming=*/false
    );
    if (observed.consumed) {
        return;
    }
    std::string_view const forwarded = observed.rewritten ? std::string_view{*observed.rewritten} : payload;
    mScoreboardTracker.observePacket(packetId, forwarded);
    if (packetId == protocol::PacketIds::ChangeDimension) {
        // The streamer already refuses to inject this packet. Mark the recorded target and wait;
        // the runtime follows the injected packet and must not be teleported from here.
        if (auto const target = readChangeDimensionId(forwarded)) {
            noteRecordedDimension(*target, mDimensionPollTime.value_or(std::chrono::steady_clock::now()));
        }
    }
    std::optional<std::string> adapted;
    if (mCrossVersionMode && packetId == protocol::PacketIds::FullChunkData) {
        adapted = protocol::adaptLevelChunkClientBiomeUpdate(forwarded, mIncludeClientBiomeUpdate);
    }
    mStreamer.pushExternalPacket(
        packetId,
        adapted ? std::string_view{*adapted} : forwarded,
        /*isConfiguration=*/false,
        /*isLocalPlayer=*/false,
        mBulkSeekMode
    );
}

void GameRuntimeReplayBackend::applyPersistentChunk(std::string_view payload) {
    if (!mCrossVersionMode || !capabilities().supportsPersistentChunks) return;
    auto const col = format::decodePersistentChunkColumn(payload);
    if (!col) {
        mPersistentDrops->mDroppedFrames.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    auto const packets = ports::packetCodec().encodePersistentChunkPackets(*col);
    if (packets.levelChunkPayload.empty()) {
        mPersistentDrops->mDroppedFrames.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    mStreamer.pushExternalPacket(
        protocol::PacketIds::FullChunkData,
        packets.levelChunkPayload,
        /*isConfiguration=*/false,
        /*isLocalPlayer=*/false,
        mBulkSeekMode
    );
    if (!packets.subChunkPayload.empty()) {
        mStreamer.pushExternalPacket(
            protocol::PacketIds::SubChunkPacket,
            packets.subChunkPayload,
            /*isConfiguration=*/false,
            /*isLocalPlayer=*/false,
            mBulkSeekMode
        );
    }
}

void GameRuntimeReplayBackend::applyPersistentBlockUpdates(format::PersistentBlockUpdates const& batch) {
    if (!mCrossVersionMode || batch.entries.empty()) return;
    if (!mRuntime.capabilities().persistentBlocks) {
        auto const count = static_cast<uint32_t>(batch.entries.size());
        mPersistentDrops->mDroppedBlocks.fetch_add(count, std::memory_order_relaxed);
        return;
    }
    mPendingPersistentOps.emplace_back(batch);
    if (mBulkSeekMode || mInSnapshot) mSeekDrainActive = true;
}

void GameRuntimeReplayBackend::applyPersistentBlockUpdate(format::PersistentBlockUpdateEntry const& entry) {
    if (!mCrossVersionMode) return;
    auto const fallback  = mAcceptedDimensionId >= 0 ? mAcceptedDimensionId : 0;
    auto const dimension = mDimensionTracker.pendingDimensionId().value_or(fallback);
    applyPersistentBlockUpdates({.dimensionId = dimension, .entries = {entry}});
}

void GameRuntimeReplayBackend::applyPersistentItemUpdate(format::PersistentItemUpdateEntry const& entry) {
    if (!mCrossVersionMode) return;
    if (!mRuntime.capabilities().persistentItems) {
        mPersistentDrops->mDroppedItems.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    mPendingPersistentOps.emplace_back(entry);
    if (mBulkSeekMode || mInSnapshot) mSeekDrainActive = true;
}

void GameRuntimeReplayBackend::clearPendingPersistentOps() {
    mPersistentGeneration->fetch_add(1, std::memory_order_acq_rel);
    mPendingPersistentOps.clear();
}

void GameRuntimeReplayBackend::flushPendingPersistentOps() {
    if (mPendingPersistentOps.empty() || !mLifecycle.hasJoinedReplayWorld() || !mRuntime.isInWorld()
        || !mStreamer.isSettled()) {
        return;
    }

    std::vector<PendingPersistentOp> ops(
        std::make_move_iterator(mPendingPersistentOps.begin()),
        std::make_move_iterator(mPendingPersistentOps.end())
    );
    mPendingPersistentOps.clear();
    mPersistentInFlight->fetch_add(1, std::memory_order_acq_rel);
    mRuntime.enqueueGameThread([runtime    = &mRuntime,
                                session    = std::weak_ptr{mPersistentGeneration},
                                generation = mPersistentGeneration->load(),
                                inFlight   = mPersistentInFlight,
                                drops      = mPersistentDrops,
                                ops        = std::move(ops)] {
        struct InFlightGuard {
            std::atomic<int>& counter;
            ~InFlightGuard() { counter.fetch_sub(1, std::memory_order_acq_rel); }
        } guard{*inFlight};

        for (auto const& op : ops) {
            auto const current = session.lock();
            if (!current || current->load() != generation) return;
            if (auto const* blocks = std::get_if<format::PersistentBlockUpdates>(&op)) {
                auto const dropped = runtime->applyPersistentBlockUpdatesOnGameThread(*blocks);
                drops->mDroppedBlocks.fetch_add(dropped, std::memory_order_relaxed);
            } else {
                auto const& item = std::get<format::PersistentItemUpdateEntry>(op);
                if (!runtime->applyPersistentItemUpdateOnGameThread(item)) {
                    drops->mDroppedItems.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
    });
}

void GameRuntimeReplayBackend::beginDimensionChange(int32_t dimensionId) {
    noteRecordedDimension(dimensionId, mDimensionPollTime.value_or(std::chrono::steady_clock::now()));
}

void GameRuntimeReplayBackend::applyLocalPlayerPayload(std::string_view payload) {
    if (payload.empty()) {
        return;
    }
    mStreamer.pushExternalPacket(
        protocol::PacketIds::AddPlayer,
        payload,
        /*isConfiguration=*/false,
        /*isLocalPlayer=*/true,
        mBulkSeekMode
    );
}

void GameRuntimeReplayBackend::applyEntityMoves(std::span<core::format::EntityMoveSample const> moves) {
    mStreamer.pushExternalEntityMoves(moves, mCurrentTick, mBulkSeekMode);
}

void GameRuntimeReplayBackend::onMemorySound(ports::ReplayMemorySoundEvent const& event) {
    if (mBulkSeekMode || !event.blob || event.blob->empty() || !mRuntime.capabilities().memoryAudio) {
        return;
    }

    float distance = -1.0f;
    if (!event.is3D) {
        auto const camera = mRuntime.readLivePose();
        if (camera.valid) {
            for (auto const& entity : mRuntime.queryWorldEntities()) {
                if (entity.recorder) {
                    distance = std::hypot(camera.x - entity.x, camera.y - entity.y, camera.z - entity.z);
                    break;
                }
            }
        }
    }

    float const effectiveVolume =
        computeMemorySoundVolume(event.volume, false, event.is3D, event.minDistance, event.maxDistance, distance);
    if (effectiveVolume < 0.005f) {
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
            .volume               = effectiveVolume,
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
        mEnvironment.enforce(androidEnvironmentSample(mRuntime.isInWorld()));
    }
}

void GameRuntimeReplayBackend::setTimeOfDayOverride(std::optional<double> ticks) {
    mEnvironment.setTimeOfDayOverride(ticks);
    mEnvironment.enforce(androidEnvironmentSample(mRuntime.isInWorld()));
}

void GameRuntimeReplayBackend::setWeatherOverride(ReplayWeatherMode mode) {
    mEnvironment.setWeatherOverride(mode);
    mEnvironment.enforce(androidEnvironmentSample(mRuntime.isInWorld()));
}

void GameRuntimeReplayBackend::setSolidSky(bool enabled, uint32_t color) { mRuntime.setSolidSky(enabled, color); }

void GameRuntimeReplayBackend::resetPauseState() {
    mIsPaused             = false;
    mSeekTargetTick       = -1;
    mExportTimelineActive = false;
    syncLevelSimPause(false);
}

bool GameRuntimeReplayBackend::shouldFreezeLevel() const noexcept {
    return mIsPaused && !mExportTimelineActive && mSeekTargetTick < 0 && !mBulkSeekMode && !mInSnapshot
        && mLifecycle.hasJoinedReplayWorld();
}

void GameRuntimeReplayBackend::syncLevelSimPause(bool freeze) {
    if (mLevelSimFrozen == freeze) return;
    mRuntime.setLevelSimPaused(freeze);
    mLevelSimFrozen = freeze;
}

void GameRuntimeReplayBackend::endClientTick(bool freezeLevel) { syncLevelSimPause(freezeLevel); }

void GameRuntimeReplayBackend::enforceReplayWorldTime(std::optional<float> partialTickOverride) {
    mEnvironment.enforce(androidEnvironmentSample(mRuntime.isInWorld(), partialTickOverride));
}

void GameRuntimeReplayBackend::onPausedChanged(bool paused) {
    mIsPaused = paused;
    syncLevelSimPause(shouldFreezeLevel());
    enforceReplayWorldTime();
}

void GameRuntimeReplayBackend::onSeekRequested(int targetTick, bool /*exportSeek*/, bool /*forceSnapshot*/) {
    mSeekTargetTick = targetTick;
    syncLevelSimPause(false);
}

void GameRuntimeReplayBackend::onSeekRedirectedInPlace(int newTargetTick, bool /*duringChunkInjection*/) {
    mSeekTargetTick = newTargetTick;
}

void GameRuntimeReplayBackend::onSeekFinished(int landedTick, bool resumeAfterSeek) {
    mCurrentTick    = landedTick;
    mSeekTargetTick = -1;
    mIsPaused       = !resumeAfterSeek;
    syncLevelSimPause(shouldFreezeLevel());
    enforceReplayWorldTime();
}

void GameRuntimeReplayBackend::setBulkSeekMode(bool active) {
    mBulkSeekMode = active;
    if (active) {
        syncLevelSimPause(false);
        mSeekDrainActive = true;
        if (mPendingScreenProbe) cancelScreenProbe();
    } else {
        mSeekTargetTick = -1;
        syncLevelSimPause(shouldFreezeLevel());
        if (!mInSnapshot && isReplaySettled()) mSeekDrainActive = false;
    }
}

void GameRuntimeReplayBackend::clearPendingDispatches() {
    clearPendingPersistentOps();
    mStreamer.clearPendingQueues();
    mSeekDrainActive = false;
    if (mPendingScreenProbe) cancelScreenProbe();
}

bool GameRuntimeReplayBackend::isSeekDrainPending() const noexcept {
    return mRuntime.capabilities().seekFreeze && mSeekDrainActive.load(std::memory_order_acquire);
}

void GameRuntimeReplayBackend::setObserverPose(keyframe::CameraRenderState const& pose) {
    mRuntime.applyCameraOverride(pose.x, pose.y, pose.z, pose.yaw, pose.pitch, pose.fov);
}

state::editing::model::Vec3 GameRuntimeReplayBackend::clipCameraRay(
    state::editing::model::Vec3 const& anchor,
    state::editing::model::Vec3 const& target
) const {
    if (!mRuntime.capabilities().blockRaycast || !mLifecycle.hasJoinedReplayWorld() || !mRuntime.isInWorld()
        || mDimensionTracker.isPending())
        return target;
    float const distance = std::hypot(target.x - anchor.x, target.y - anchor.y, target.z - anchor.z);
    if (!std::isfinite(distance) || distance <= 1e-4f) return target;
    auto const hit = mRuntime.clipCameraRay({anchor.x, anchor.y, anchor.z}, {target.x, target.y, target.z});
    if (!hit) return target;
    return {hit->x, hit->y, hit->z};
}

bool GameRuntimeReplayBackend::isReplaySettled() const {
    return mStreamer.isSettled() && mPendingPersistentOps.empty()
        && mPersistentInFlight->load(std::memory_order_acquire) == 0;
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
    mWaitingForScreenClose = false;
    mFollowingRecorder     = false;
    mExportInitializing    = false;
    if (mRuntime.capabilities().screenPreview) mRuntime.setContainerKeepOpen(false);
}

void GameRuntimeReplayBackend::cancelScreenProbe() {
    if (mScreenGeneration) mScreenGeneration->fetch_add(1, std::memory_order_acq_rel);
    mPendingScreenProbe.reset();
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

void GameRuntimeReplayBackend::setFollowingRecorder(bool following) {
    if (mFollowingRecorder == following) return;
    mFollowingRecorder = following;
    if (!following) {
        if (mScreenPreviewState.active()) closeScreenPreview();
        else cancelScreenProbe();
        mScreenPreviewState.resetTriedOpenTick();
    }
}

void GameRuntimeReplayBackend::syncPreviewAfterSeek() {
    mSeekTargetTick = -1;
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
        if (!canOpenScreenPreview() || mPendingScreenProbe) return;
        auto const* wanted = mScreenPreviewState.recordedScreenOpenAt(mCurrentTick);
        if (wanted && wanted->openTick != mScreenPreviewState.triedOpenTick()) openScreenPreview(*wanted);
        return;
    }
    if (!mFollowingRecorder || mDimensionTracker.isPending()) {
        closeScreenPreview();
    } else if (mScreenPreviewState.incrementPreviewTicks() >= ReplayScreenPreviewState::kNativeCloseCheckMinTicks
               && mRuntime.topScreenName() == "hud_screen") {
        cancelScreenProbe();
        mRuntime.setContainerKeepOpen(false);
        mScreenPreviewState.clearActive();
    }
}

void GameRuntimeReplayBackend::trackScreenPacket(uint16_t packetId, std::string_view payload) {
    bool const seeking = mBulkSeekMode || mInSnapshot;
    if (isScreenPreviewCloser(packetId)) {
        std::optional<int> closeId;
        if (packetId == protocol::PacketIds::ContainerClose) {
            auto const close = ports::packetCodec().parseContainerCloseHeader(payload);
            if (close && close->containerId != -1) closeId = close->containerId;
        }
        if (mScreenPreviewState.recordClose(packetId, closeId, mCurrentTick, seeking)) closeScreenPreview();
        if (mPendingScreenProbe && (!closeId || *closeId == mPendingScreenProbe->preview.id)) cancelScreenProbe();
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
        if (mPendingScreenProbe) cancelScreenProbe();
        openScreenPreview(*tracked.screen);
    }
}

bool GameRuntimeReplayBackend::canOpenScreenPreview() const {
    return mScreenGeneration && mFollowingRecorder && !mBulkSeekMode && !mInSnapshot && !mExportInitializing
        && !isWaitingForScreenClose() && !mScreenPreviewState.active() && !mDimensionTracker.isPending()
        && mLifecycle.hasJoinedReplayWorld() && mRuntime.isInWorld();
}

void GameRuntimeReplayBackend::openScreenPreview(RecordedScreen const& screen) {
    if (!canOpenScreenPreview()) return;
    if (mPendingScreenProbe && mPendingScreenProbe->preview.shows(screen)) return;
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
        if (check()) activateScreenPreview(preview, screen.payload);
        return;
    }

    // Only publish the world query result from the game thread. The replay thread owns all preview state.
    auto probe          = std::make_shared<PendingScreenProbe>();
    probe->generation   = mScreenGeneration->load();
    probe->preview      = preview;
    probe->payload      = screen.payload;
    mPendingScreenProbe = probe;
    mRuntime.enqueueGameThread([session = std::weak_ptr{mScreenGeneration}, probe, check] {
        auto const current = session.lock();
        if (!current || current->load() != probe->generation) return;
        probe->found = check();
        probe->done.store(true, std::memory_order_release);
    });
}

void GameRuntimeReplayBackend::consumeScreenProbe() {
    if (!mPendingScreenProbe || !mPendingScreenProbe->done.load(std::memory_order_acquire)) return;
    auto probe = std::move(mPendingScreenProbe);
    if (probe->found && canOpenScreenPreview() && probe->generation == mScreenGeneration->load()) {
        activateScreenPreview(probe->preview, std::move(probe->payload));
    }
}

void GameRuntimeReplayBackend::activateScreenPreview(ActiveScreenPreview preview, std::string payload) {
    mScreenPreviewState.setActive(preview);
    if (isContainerScreenOpener(preview.packetId)) mRuntime.setContainerKeepOpen(true);
    dispatchScreenPacket(preview.packetId, std::move(payload));
}

void GameRuntimeReplayBackend::dispatchScreenPacket(uint16_t packetId, std::string payload, bool closing) {
    if (!mScreenGeneration || !mLifecycle.hasJoinedReplayWorld() || !mRuntime.isInWorld()) return;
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
    if (auto const& active = mScreenPreviewState.active()) {
        mRuntime.setContainerKeepOpen(false);
        if (isContainerScreenOpener(active->packetId)) {
            auto payload = ports::packetCodec().encodeContainerClose(
                static_cast<int8_t>(active->id),
                static_cast<int8_t>(active->type),
                /*serverInitiatedClose=*/true
            );
            dispatchScreenPacket(protocol::PacketIds::ContainerClose, std::move(payload), true);
        } else {
            dispatchScreenPacket(protocol::PacketIds::ClientboundCloseScreen, {}, true);
        }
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
        mRuntime.setEntityVisibility(*update);
    }
}

void GameRuntimeReplayBackend::clearEntityVisibility() {
    mEntityVisibility.invalidate();
    mRuntime.clearEntityVisibility();
}

void GameRuntimeReplayBackend::invalidateEntityVisibility() noexcept { mEntityVisibility.invalidate(); }

void GameRuntimeReplayBackend::noteRecordedDimension(int32_t dimensionId, std::chrono::steady_clock::time_point now) {
    if (dimensionId < 0) {
        // -1 is "unknown", not a destination. It must not start or complete a transition.
        return;
    }
    if (!mRuntime.supportsDimensionReads()) {
        // Cannot observe the local dimension, so a transition would pend until timeout on every snapshot
        // (readLocalDimensionId stays -1). Trust the recording: accept the id and do not engage the tracker.
        mAcceptedDimensionId = dimensionId;
        return;
    }
    if (auto const pending = mDimensionTracker.pendingDimensionId()) {
        if (*pending == dimensionId) {
            // PC returns without dispatching when the in-flight target is already this dimension.
            return;
        }
        // A different target while one is in flight cancels it, then the next begin skips a generation.
        ports::logInfo(
            "Superseding pending replay dimension transition to {} with new target {}",
            *pending,
            dimensionId
        );
        mDimensionTracker.supersede();
    }
    if (mAcceptedDimensionId == dimensionId && !mDimensionTracker.isPending()) {
        return;
    }

    // A pending query belongs to the old dimension, and an open screen can block the loading screen.
    if (mScreenPreviewState.active()) closeScreenPreview();
    else if (mPendingScreenProbe) cancelScreenProbe();

    // Record and wait. PC would teleport the server player here; this backend injects nothing new.
    // The recorded ChangeDimension packet, which the streamer does not inject, is the runtime's cue.
    auto const generation = mDimensionTracker.beginTransition(dimensionId, {}, now);
    if (auto const request = mDimensionTracker.request()) {
        request->status.store(DimensionTransitionStatus::Succeeded, std::memory_order_release);
    }
    ports::logDebug(
        "Replay dimension transition generation {} started at tick {} toward dimension {}",
        generation,
        mCurrentTick,
        dimensionId
    );
}

void GameRuntimeReplayBackend::pollDimensionTransition(std::chrono::steady_clock::time_point now) {
    if (!mDimensionTracker.isPending()) {
        return;
    }
    auto const request = mDimensionTracker.request();
    auto const pending = mDimensionTracker.pendingDimensionId();
    if (!request || !pending) {
        mDimensionTransitionFailed = true;
        mDimensionTracker.cancelActive();
        ports::logError("Replay dimension transition lost its request");
        return;
    }

    auto const status = request->status.load(std::memory_order_acquire);
    if (status == DimensionTransitionStatus::Failed || status == DimensionTransitionStatus::Cancelled) {
        mDimensionTransitionFailed = true;
        mDimensionTracker.cancelActive();
        ports::logError("Replay dimension transition failed");
        return;
    }

    auto const    elapsed        = now - mDimensionTracker.startedAt();
    int32_t const localDimension = mRuntime.readLocalDimensionId();
    // -1 means the runtime does not know the dimension yet, so it cannot match the target.
    bool const dimensionMatches = localDimension >= 0 && localDimension == *pending;
    bool const screenVisible    = mRuntime.isDimensionTransitionScreenVisible();

    if (elapsed >= kDimensionTransitionTimeout) {
        // PC throws and stops the session (ReplaySessionWorld.cpp processPendingDimensionTransition), so a
        // timed-out transition never restarts. This backend has no session stop: drop pending so export can
        // proceed, and accept the target so the next same-dimension snapshot does not pend again.
        ports::logError(
            "Replay dimension transition generation {} to {} timed out after {} ms; localDimension={}, "
            "dimensionMatches={}, screenVisible={}",
            request->generation,
            *pending,
            mDimensionTracker.elapsedMs(now),
            localDimension,
            dimensionMatches,
            screenVisible
        );
        mDimensionTransitionFailed = true;
        mAcceptedDimensionId       = *pending;
        // cancelActive drops the request, so a later poll finds nothing pending and does not log again.
        // Accepting the target above is what stops the next same-dimension snapshot from re-pending.
        mDimensionTracker.cancelActive();
        return;
    }

    // PC also requires the server request to have reached Succeeded and the local player to exist.
    // Succeeded is recorded at begin (no server teleport). A missing player is approximated by id -1.
    // The loading/progress screen is the port stand-in for that client-side wait: while it is visible
    // the counter stays at zero, matching a transition that has not yet been acknowledged as settled.
    if (status != DimensionTransitionStatus::Succeeded || !dimensionMatches || screenVisible) {
        if (dimensionMatches && screenVisible && mDimensionTracker.settledUpdates() == 0) {
            ports::logDebug(
                "Replay dimension transition generation {} reached dimension {} behind the loading screen",
                request->generation,
                *pending
            );
        }
        mDimensionTracker.setSettledUpdates(0);
        return;
    }

    int const settledUpdates = mDimensionTracker.settledUpdates() + 1;
    mDimensionTracker.setSettledUpdates(settledUpdates);
    if (settledUpdates >= kDimensionTransitionSettleUpdates) {
        auto const completedGeneration = request->generation;
        ports::logDebug(
            "Replay dimension transition generation {} completed at tick {} in dimension {} after {} ms",
            completedGeneration,
            mCurrentTick,
            localDimension,
            mDimensionTracker.elapsedMs(now)
        );
        mAcceptedDimensionId = *pending;
        mDimensionTracker.noteCompleted(completedGeneration);
    }
}

EnvironmentSample GameRuntimeReplayBackend::androidEnvironmentSample(
    bool                 inWorld,
    std::optional<float> partialTickOverride
) const noexcept {
    EnvironmentSample sample;
    sample.sessionActive  = true;
    sample.hasPlayer      = inWorld;
    sample.hasWeather     = inWorld;
    sample.paused         = mIsPaused;
    sample.seekTargetTick = mSeekTargetTick;
    if (partialTickOverride) {
        sample.partialTickOverridePresent = true;
        sample.partialTickOverride        = *partialTickOverride;
    }
    return sample;
}

void GameRuntimeReplayBackend::GameRuntimeWorldEnvironment::applyLevelTime(int ticks) {
    mRuntime.applyWorldTime(ticks);
}

void GameRuntimeReplayBackend::GameRuntimeWorldEnvironment::writeWeather(
    float rain,
    float lightning,
    bool  writeFog,
    float fog
) {
    // The applier already substitutes rain for fog when writeFog is false. Do not map it again.
    (void)writeFog;
    mRuntime.pinWeather(rain, lightning, fog);
}

void GameRuntimeReplayBackend::GameRuntimeWorldEnvironment::setDaylightCycleStopped(bool stopped) {
    mRuntime.setDaylightCycleStopped(stopped);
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
    mDimensionTracker.reset();
    mAcceptedDimensionId       = -1;
    mDimensionTransitionFailed = false;
}

std::optional<ports::CapturedCameraPose> GameRuntimeReplayBackend::captureClientCamera() const {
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
