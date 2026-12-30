#include "playback/core/replay/WorldDriver.h"

#include "playback/audio/PreviewAudio.h"
#include "playback/core/protocol/BedrockWireCodec.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/model/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/protocol/WorldConfiguration.h"
#include "playback/core/replay/BlockOverridePolicy.h"
#include "playback/core/replay/CameraSubjectPolicy.h"
#include "playback/core/replay/ReplayEnvironmentObserver.h"
#include "playback/core/replay/ReplayMemorySoundCache.h"
#include "playback/core/replay/ReplayPacketPolicy.h"
#include "playback/core/replay/ReplayTypes.h"
#include "playback/core/replay/SimulationModePolicy.h"
#include "playback/game/System.h"
#include "playback/game/caps/ActorAccessCap.h"
#include "playback/game/caps/CameraPresentationCap.h"
#include "playback/game/caps/PacketBridgeCap.h"
#include "playback/game/caps/PersistentWorldCap.h"
#include "playback/game/caps/RenderAudioCap.h"
#include "playback/game/caps/SessionCap.h"
#include "playback/game/caps/TerrainAccessCap.h"
#include "playback/game/caps/WorldTypes.h"
#include "playback/integration/CompatClock.h"
#include "playback/integration/ModDataRegistry.h"
#include "playback/utils/Log.h"
#include "playback/visuals/ReplayHudVisibility.h"
#include <stdexcept>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <limits>
#include <map>
#include <tuple>
#include <utility>

namespace playback::core::replay {
namespace {
constexpr float kPlayerEyeHeight = 1.62f;

LivePoseSample eyePoseToFeetPose(LivePoseSample pose, protocol::DimensionHeightBounds const& bounds) {
    pose.y = std::clamp(
        pose.y - kPlayerEyeHeight, static_cast<float>(bounds.minY), static_cast<float>(bounds.maxY - 1)
    );
    return pose;
}

void addDrops(uint32_t& total, std::size_t count) {
    total += static_cast<uint32_t>(std::min<std::size_t>(std::numeric_limits<uint32_t>::max() - total, count));
}

[[nodiscard]] std::optional<bool> parseClientBiomeUpdateSupport(std::string_view version) noexcept {
    if (version.empty()) return std::nullopt;
    auto parsePart = [](std::string_view& sv, int& out) noexcept {
        if (sv.empty()) return false;
        auto const dot      = sv.find('.');
        auto const token    = dot == std::string_view::npos ? sv : sv.substr(0, dot);
        if (token.empty()) return false;
        bool const wildcard  = token.size() >= 2 && (token.back() == 'x' || token.back() == 'X');
        auto const num       = wildcard ? token.substr(0, token.size() - 1) : token;
        auto const [ptr, ec] = std::from_chars(num.data(), num.data() + num.size(), out);
        if (ec != std::errc{} || ptr != num.data() + num.size() || out < 0) return false;
        sv = dot == std::string_view::npos ? std::string_view{} : sv.substr(dot + 1);
        return true;
    };
    auto rest  = version;
    int  major = 0;
    int  minor = 0;
    int  patch = 0;
    if (!parsePart(rest, major) || !parsePart(rest, minor)) return std::nullopt;
    if (major < 26 && !parsePart(rest, patch)) return std::nullopt;
    return protocol::isGameVersionAtLeast(version, 60);
}

[[nodiscard]] bool readVarInt32(std::string_view& bytes, int32_t& out) noexcept {
    auto const raw = protocol::readVarUInt(bytes);
    if (!raw || *raw > std::numeric_limits<uint32_t>::max()) return false;
    out = static_cast<int32_t>(*raw >> 1) ^ -static_cast<int32_t>(*raw & 1u);
    return true;
}

[[nodiscard]] bool readVarUint32(std::string_view& bytes, uint32_t& out) noexcept {
    auto const raw = protocol::readVarUInt(bytes);
    if (!raw || *raw > std::numeric_limits<uint32_t>::max()) return false;
    out = static_cast<uint32_t>(*raw);
    return true;
}

[[nodiscard]] bool isBlockEditPacketId(uint16_t packetId) noexcept {
    namespace ids = protocol::PacketIds;
    return packetId == ids::UpdateBlock || packetId == ids::UpdateBlockSynced
        || packetId == ids::UpdateSubChunkBlocks || packetId == ids::BlockActorData
        || packetId == ids::TileEvent;
}

// Reuses protocol::parseBlockUpdateColumn / protocol::readVarUInt.
// Returns false if coordinates cannot be reliably decoded.
[[nodiscard]] bool invalidateColumnsFromBlockPacket(
    ChunkInjectionQueue& chunks, int32_t dim, uint16_t packetId, std::string_view payload
) {
    namespace ids = protocol::PacketIds;
    switch (packetId) {
    case ids::UpdateBlock:
    case ids::UpdateBlockSynced:
    case ids::BlockActorData: {
        auto const column = protocol::parseBlockUpdateColumn(packetId, payload);
        if (!column) return false;
        chunks.invalidateColumn(dim, column->first, column->second);
        return true;
    }
    case ids::TileEvent: {
        auto const column = protocol::parseBlockUpdateColumn(ids::UpdateBlock, payload);
        if (!column) return false;
        auto const [cx, cz] = *column;
        chunks.invalidateColumn(dim, cx, cz);
        if (cx > std::numeric_limits<int32_t>::min()) chunks.invalidateColumn(dim, cx - 1, cz);
        if (cx < std::numeric_limits<int32_t>::max()) chunks.invalidateColumn(dim, cx + 1, cz);
        if (cz > std::numeric_limits<int32_t>::min()) chunks.invalidateColumn(dim, cx, cz - 1);
        if (cz < std::numeric_limits<int32_t>::max()) chunks.invalidateColumn(dim, cx, cz + 1);
        return true;
    }
    case ids::UpdateSubChunkBlocks: {
        constexpr uint32_t kMaxSubChunkBlockEntries = 4096u;
        int32_t            ox{}, oy{}, oz{};
        if (!readVarInt32(payload, ox) || !readVarInt32(payload, oy) || !readVarInt32(payload, oz)) return false;
        chunks.invalidateColumn(dim, ox >> 4, oz >> 4);
        for (uint32_t layer = 0; layer < 2; ++layer) {
            uint32_t count{};
            if (!readVarUint32(payload, count) || count > kMaxSubChunkBlockEntries
                || count > payload.size() / 7u) {
                return false;
            }
            for (uint32_t i = 0; i < count; ++i) {
                int32_t  x{}, z{};
                uint32_t y{}, runtimeId{}, flags{};
                if (!readVarInt32(payload, x) || !readVarUint32(payload, y) || !readVarInt32(payload, z)
                    || !readVarUint32(payload, runtimeId) || !readVarUint32(payload, flags)
                    || !protocol::readVarUInt(payload) || !protocol::readVarUInt(payload)) {
                    return false;
                }
                chunks.invalidateColumn(dim, x >> 4, z >> 4);
            }
        }
        return payload.empty();
    }
    default:
        return true;
    }
}

} // namespace

WorldDriver::WorldDriver(game::Context& context) : WorldDriver(game::host(context)) {}

WorldDriver::WorldDriver(game::IPlatformHost& host)
: mHost(host), mSync(mHost), mStreamer(mHost) {
    mHost.actors().setEntityPoseSampler(EntityPoseSampler{mEntityPoseStore});
}

WorldDriver::~WorldDriver() {
    mHost.actors().setEntityPoseSampler({});
    releaseSession();
    if (mSync.phase() == WorldSync::Phase::Launching || hasJoinedReplayWorld()) mSync.leaveReplayWorld();
}

void WorldDriver::report(game::Status const& status) const {
    if (auto const* error = game::errorOf(status)) {
        log::warn(mHost.context(), error->primitive + ": " + error->reason);
    }
}

ReplayCapabilities WorldDriver::capabilities() const noexcept {
    auto const bits = mHost.clientSession().capabilityBits();
    return {
        .supportsLiveWorld        = bits.has(game::CapBit::WorldLaunch),
        .supportsSeekFreeze       = bits.has(game::CapBit::SeekFreeze),
        .supportsDimensionChange  = bits.has(game::CapBit::DimensionChange),
        .supportsPersistentChunks = bits.has(game::CapBit::PersistentChunks) && bits.has(game::CapBit::PacketReplay)
                                 && bits.has(game::CapBit::PacketCodec) && bits.has(game::CapBit::PersistentBlocks)
                                 && bits.has(game::CapBit::PersistentItems),
        .supportsResourcePacks = bits.has(game::CapBit::ResourcePacks),
        .supportsMemoryAudio   = bits.has(game::CapBit::MemoryAudio),
        // The channel registry is local to the replay core and needs no game binding.
        .supportsModData          = true,
        .supportsScreenPreview    = bits.has(game::CapBit::ScreenPreview),
        .supportsBlockRaycast     = bits.has(game::CapBit::BlockRaycast),
        .supportsAsyncWorldReload = bits.has(game::CapBit::WorldLaunch),
        .supportsCameraRoll       = bits.has(game::CapBit::CameraRoll),
        .supportsHideParticles    = bits.has(game::CapBit::HideParticles),
        .supportsSolidSky         = bits.has(game::CapBit::SolidSky),
    };
}

ReplayWorldState WorldDriver::worldState() const {
    auto state = mSync.worldState();
    if (mLiveSession) {
        auto const session = mHost.clientSession().sessionState();
        state.active = state.joined = session.inWorld;
        state.ready                 = session.inWorld && session.worldReady;
    }
    state.failed                = state.failed || mSessionFailed;
    state.ready                 = state.ready && !state.failed;
    state.readerBoundaryPending = chunkInjectionHoldsReplay();
    return state;
}

bool WorldDriver::hasJoinedReplayWorld() const noexcept { return mSync.hasJoinedReplayWorld(); }

game::WorldGuard WorldDriver::activeGuard() const {
    return mLiveSession ? mHost.clientSession().sessionState().guard : mSync.activeGuard();
}

void WorldDriver::resetWorldLifecycle() {
    mEntityPoseStore->clear();
    releaseSession();
    mRecordedWorldDefaultGameType = 0;
    mHost.worldPackets().setReplayDefaultGameType(mRecordedWorldDefaultGameType);
    mSync.reset();
    mSessionFailed = false;
}

bool WorldDriver::dimensionTransitionFailed() const noexcept { return mSync.dimensionTransitionFailed(); }

bool WorldDriver::onArchiveOpened(ReplayArchiveContext const& archive, std::string* error) {
    if (error) error->clear();
    exitLiveSession();
    if (mStreamer.hasActiveStream()) clearPendingDispatches();
    if (!mSync.onArchiveOpened(archive, error)) return false;
    mStreamer.configureArchive(archive);
    clearPendingPersistentOps();
    mCrossVersionMode      = archive.compatibilityReport.mode != format::ReplayCompatibilityMode::SameProtocol;
    mUsingPersistentChunks = archive.usingPersistentChunks;
    mTotalTicks            = archive.meta.totalTicks;
    mDroppedPackets = mDroppedFrames = mDroppedBlocks = mDroppedItems = 0;
    mEnvironment.reset();
    mRecordedWorldDefaultGameType = 0;
    mHost.worldPackets().setReplayDefaultGameType(mRecordedWorldDefaultGameType);
    for (auto const& packet : archive.initialConfigPackets) {
        if (packet.packetId != protocol::PacketIds::StartGame) continue;
        observeStartGameType(packet.payload);
        applyStartGameEnvironment(mEnvironment, packet.payload);
    }
    return true;
}

void WorldDriver::enterLiveSession() {
    resetWorldLifecycle();
    mLiveSession = true;
}

void WorldDriver::exitLiveSession() {
    if (mLiveSession) releaseSession();
}

bool WorldDriver::enterReplayWorld(ReplayWorldSpec const& spec, std::string* error) {
    exitLiveSession();
    if (!mSync.enterReplayWorld(spec, error)) {
        if (!mModSessionActive) mStreamer.endExternalStream();
        return false;
    }
    mSessionFailed = false;
    if (!mStreamer.hasActiveStream()) mStreamer.beginExternalStream();
    if (mModSessionActive) integration::ModDataRegistry::instance().endReplaySession();
    integration::ModDataRegistry::instance().beginReplaySession();
    mModSessionActive = true;
    return true;
}

void WorldDriver::releaseSession() {
    if (!mLiveSession && !mStreamer.hasActiveStream() && !mModSessionActive) return;
    clearPendingDispatches();
    mIsPaused             = false;
    mExportInitializing   = false;
    mExportTimelineActive = false;
    mSync.setSimulationMode({});
    if ((!mPresentation.camera.pose && !observerPending())
        || !clearCameraOverride(game::ClearCameraMode::RestoreAndCancel)) {
        // Session release is terminal even if the native guard has already expired.
        mObserver->invalidate();
        mPendingServerTarget.reset();
        if (mServerMove->load()) mServerMove = std::make_shared<std::atomic_bool>(false);
    }
    mObserverGuard = {};

    if (mScreenPreviewState.active()) closeScreenPreview();
    resetScreenPreview();
    invalidateEntityVisibility();
    resetAppliedBlockOverrides();
    resetEnvironment();
    mRecordedWorldDefaultGameType = 0;
    mHost.worldPackets().setReplayDefaultGameType(mRecordedWorldDefaultGameType);

    mStreamer.endExternalStream();
    mScoreboardTracker.clear();
    setAudioListenerSample({});
    report(mHost.audio().setMasterGain(std::nullopt));
    if (std::exchange(mModSessionActive, false)) {
        integration::ModDataRegistry::instance().endReplaySession();
        integration::clearCompatReplayClock();
        integration::clearCompatSessionSnapshot();
    }
    mLiveSession = false;
    mCurrentTick = mTotalTicks = 0;
    mPlaybackSpeed             = 1.0f;
    mExportCameraSubject.reset();
    mExportCameraMode = model::CameraKeyframeMode::Interpolated;
}

void WorldDriver::leaveReplayWorld() {
    releaseSession();
    mSync.leaveReplayWorld();
}

void WorldDriver::requestStop() {
    setSimulationPaused(false);
    setSimulationTimeScale(1.0f);
    if (mLiveSession) exitLiveSession();
    else leaveReplayWorld();
    mSessionFailed = false;
}

void WorldDriver::onSessionFailure(std::string_view reason) {
    mSessionFailed = true;
    releaseSession();
    mSync.onSessionFailure(reason);
}

void WorldDriver::tickWorldLifecycle(float dtSeconds) {
    auto const outcome = mSync.tickWorldLifecycle(dtSeconds);
    if (outcome.launchFailed || outcome.justFinishedCleanup || mSync.phase() == WorldSync::Phase::CleaningUp) {
        releaseSession();
        return;
    }
    if (!mStreamer.hasActiveStream() || !hasJoinedReplayWorld()) return;
    if (outcome.dimension == WorldSync::DimensionPollOutcome::Completed) {
        mStreamer.clearAcceptedNativeEntities();
        invalidateEntityVisibility();
    }
}

bool WorldDriver::beginClientTick() {
    auto const state = worldState();
    if (!state.ready || state.dimensionTransitionPending) return false;
    auto guard = activeGuard();
    if (mTerrainGuard != game::WorldGuard{} && guard != mTerrainGuard) cancelTerrain();
    if (mObserverGuard == guard && !mObserver->hasPending() && mPresentation.camera.pose) {
        auto sample = mHost.terrain().sampleWorld(guard);
        if (auto world = std::get_if<game::WorldSample>(&sample); world && world->observerFeet)
            (void)mObserver->verifyNoSnapback(*world->observerFeet);
    }
    syncObserver();
    mStreamer.tickSubChunkWaves(0.05f);
    enforceReplayWorldTime();
    return true;
}

void WorldDriver::endClientTick(bool freezeLevel) {
    syncLevelSimPause(freezeLevel);
    if (capabilities().supportsScreenPreview || mScreenPreviewState.closing() || isWaitingForScreenClose()
        || mScreenPreviewState.closeWaitTicks() > 0) tickScreenPreview();
}

void WorldDriver::onWorldReady() { publishCompatSnapshot(); }

void WorldDriver::resetDimensionState() {
    mEntityPoseStore->clear();
    resetNativeFollowPresentation();
    if (capabilities().supportsScreenPreview) closeScreenPreview();
    discardQueuedDispatches();
    mStreamer.resetDimensionScopedState(0);
    invalidateEntityVisibility();
    resetAppliedBlockOverrides();
    setAudioListenerSample({});
}

WorldSync::DimensionEnsureOutcome
WorldDriver::ensureDimension(int32_t dimensionId, std::optional<LivePoseSample> pose) {
    return mSync.ensureDimension(dimensionId, pose, WorldSync::Clock::now(), false, [this] {
        // The source guard still owns the observer here. Abort dispatch on a failed clear.
        if (!clearCameraOverride(game::ClearCameraMode::RestoreAndCancel)) return false;
        if (!mPresentation.visibility.hiddenRuntimeIds.empty()) {
            auto next = mPresentation;
            next.visibility.hiddenRuntimeIds.clear();
            if (!commit(std::move(next))) return false;
        }
        resetDimensionState();
        return true;
    });
}

void WorldDriver::beginDimensionChange(int32_t dimensionId) { ensureDimension(dimensionId, std::nullopt); }

SnapshotPrepareResult WorldDriver::prepareSnapshot(int32_t, format::PlaybackSnapshotContext const& ctx) {
    // PlaybackSnapshotContext::y is eye height; ChangeDimension expects feet height.
    LivePoseSample const pose{ctx.x, ctx.y, ctx.z, ctx.yaw, ctx.pitch, 70.0f, true};
    auto const bounds = protocol::WorldConfigurationStore{}.resolveHeightBounds(
        ctx.dimensionId, std::pair{ctx.dimensionMinHeight, ctx.dimensionMaxHeight}
    );
    auto const outcome = ensureDimension(ctx.dimensionId, eyePoseToFeetPose(pose, bounds));
    if (outcome == WorldSync::DimensionEnsureOutcome::Ready) return SnapshotPrepareResult::Ready;
    if (outcome == WorldSync::DimensionEnsureOutcome::Pending) return SnapshotPrepareResult::Deferred;
    return SnapshotPrepareResult::Failed;
}

bool WorldDriver::nativeChunksAvailable() const noexcept {
    return mStreamer.hasActiveStream() && mHost.clientSession().capabilityBits().has(game::CapBit::ChunkInjection);
}

void WorldDriver::cancelTerrain() {
    ++mTerrainGeneration;
    auto pins     = std::exchange(mPins, {});
    mTerrainGuard = {};
    mStreamer.bindNativeTerrain(nullptr, {});
    mChunks.cancel();
    mSnapshotTerrain.clear();
    for (auto const& [key, lease] : pins) report(mHost.terrain().releaseColumn(lease));
}

void WorldDriver::cancelTerrainForSnapshot() {
    ++mTerrainGeneration;
    auto pins = std::exchange(mPins, {});
    mStreamer.bindNativeTerrain(nullptr, {});
    mChunks.cancelPendingForSnapshot();
    mSnapshotTerrain.clear();
    for (auto const& [key, lease] : pins) report(mHost.terrain().releaseColumn(lease));
}

bool WorldDriver::enqueueTerrain(std::vector<ChunkPacket> packets) {
    auto guard = activeGuard();
    if (guard == game::WorldGuard{} || (mTerrainGuard != game::WorldGuard{} && mTerrainGuard != guard)) return false;
    mTerrainGuard = guard;
    // The queue indexes validated native packets on admission (at endSnapshot for staged terrain).
    mStreamer.bindNativeTerrain(&mChunks, guard);
    if (mInSnapshot) {
        for (auto& packet : packets) mSnapshotTerrain.push_back(std::move(packet));
        return true;
    }
    return mChunks.enqueue(guard.dimensionId, std::move(packets), false);
}

ChunkDispatchHooks WorldDriver::chunkHooks(game::WorldGuard guard) {
    auto current = [this, guard, generation = mTerrainGeneration] {
        return generation == mTerrainGeneration && guard == activeGuard();
    };
    ChunkDispatchHooks hooks;
    hooks.isColumnReady = [this, guard, current](int32_t dim, int32_t x, int32_t z) {
        if (dim != guard.dimensionId || !current()) throw std::runtime_error("Stale terrain guard");
        game::ColumnKey key{x, z};
        auto            ready = mHost.terrain().isColumnReadyForInjection(guard, key);
        if (auto e = game::errorOf(ready)) {
            if (e->code == game::ErrorCode::Busy) return false;
            log::error(mHost.context(), e->reason);
            throw std::runtime_error(e->reason);
        }
        if (!current() || !std::get<0>(ready)) return false;
        if (mPins.contains(key)) return true;
        auto lease = mHost.terrain().retainColumn(guard, key);
        if (auto e = game::errorOf(lease)) {
            if (e->code == game::ErrorCode::Busy) return false;
            log::error(mHost.context(), e->reason);
            throw std::runtime_error(e->reason);
        }
        auto const pin = std::get<0>(lease);
        if (!current() || pin.guard != guard || pin.key != key) {
            report(mHost.terrain().releaseColumn(pin));
            throw std::runtime_error("Stale terrain lease");
        }
        try {
            if (!mPins.emplace(key, pin).second) report(mHost.terrain().releaseColumn(pin));
        } catch (...) {
            report(mHost.terrain().releaseColumn(pin));
            throw;
        }
        return true;
    };
    hooks.dispatchPacket = [this, guard, current](uint16_t id, std::string_view bytes) {
        if (!current() || id != protocol::PacketIds::FullChunkData) return false;
        auto status = mHost.terrain().applyLevelChunk(guard, bytes);
        if (!game::isOk(status)) report(status);
        return game::isOk(status);
    };
    hooks.applySubChunk = [this, guard, current](std::string_view bytes) {
        if (!current()) return SubChunkApplyResult::Failed;
        auto status = mHost.terrain().applySubChunk(guard, bytes);
        if (game::isOk(status)) return SubChunkApplyResult::Applied;
        if (auto e = game::errorOf(status); e && e->code == game::ErrorCode::Busy) return SubChunkApplyResult::Busy;
        report(status);
        return SubChunkApplyResult::Failed;
    };
    hooks.notifySubChunkLoaded = [this, guard, current](int32_t dim, int32_t x, int32_t z, int8_t y) {
        if (!current() || dim != guard.dimensionId) return false;
        auto status = mHost.terrain().notifySubChunkLoaded(guard, {x, z}, y);
        if (!game::isOk(status)) report(status);
        return game::isOk(status);
    };
    hooks.markChunkDirty = [this, guard, current](int32_t dim, int32_t x, int32_t z) {
        game::ColumnKey key{x, z};
        if (!current() || dim != guard.dimensionId) return false;
        auto dirtyStatus = mHost.terrain().markChunkDirty(guard, key);
        if (!game::isOk(dirtyStatus)) {
            report(dirtyStatus);
            return false;
        }
        if (!current()) return false;
        auto pin = mPins.extract(key);
        if (pin.empty()) return false;
        auto status = mHost.terrain().releaseColumn(pin.mapped());
        if (!game::isOk(status)) report(status);
        return game::isOk(status);
    };
    return hooks;
}

ChunkDrainStatus WorldDriver::drainPendingInjection(std::optional<WorldSync::TimePoint> deadline, bool isExportSeek) {
    if (mSessionFailed || dimensionTransitionFailed()) return ChunkDrainStatus::Failed;
    if (mSync.isDimensionTransitionPending()) return ChunkDrainStatus::HoldsReplay;
    if (!hasJoinedReplayWorld() || !mStreamer.hasActiveStream()) return ChunkDrainStatus::Idle;
    bool const hadWork = mStreamer.hasPendingWork() || !mPendingPersistentOps.empty();
    mStreamer.tickSubChunkWaves(0.0f);
    mStreamer.pumpOnGameThread(activeGuard(), true, deadline);
    auto status = ChunkDrainStatus::Idle;
    if (!mChunks.isSettled()) {
        auto guard = activeGuard();
        if (guard != mTerrainGuard) {
            cancelTerrain();
            return ChunkDrainStatus::Failed;
        }
        auto                   now = mHost.system().steadyNowNs();
        std::optional<int64_t> ns;
        if (deadline)
            ns =
                now + std::chrono::duration_cast<std::chrono::nanoseconds>(*deadline - WorldSync::Clock::now()).count();
        status = mChunks.drain(ns, isExportSeek, now, chunkHooks(guard));
        if (status == ChunkDrainStatus::Failed) {
            mSessionFailed = true;
            cancelTerrain();
            return status;
        }
        if (status == ChunkDrainStatus::HoldsReplay) return status;
    }
    flushPendingPersistentOps();
    finishSeekDrainIfSettled();
    if (chunkInjectionHoldsReplay()) return ChunkDrainStatus::HoldsReplay;
    if (status != ChunkDrainStatus::Idle) return status;
    if (!isReplaySettled()) return ChunkDrainStatus::StreamingContinue;
    return hadWork ? ChunkDrainStatus::Completed : ChunkDrainStatus::Idle;
}

bool WorldDriver::chunkInjectionHoldsReplay() const noexcept {
    return mStreamer.drainState().phase1Pending || mChunks.holdsReplay();
}

bool WorldDriver::isReplaySettled() const {
    return !shouldInterruptCurrentTick() && mStreamer.isSettled() && mPendingPersistentOps.empty()
        && mChunks.isSettled() && !observerPending();
}

bool WorldDriver::flushSeekLandingChunks() {
    if (mChunks.isSettled()) return true;
    auto guard      = activeGuard();
    auto generation = mTerrainGeneration;
    if (guard == mTerrainGuard && mChunks.flushLanding(guard.dimensionId, chunkHooks(guard))) return true;
    if (generation == mTerrainGeneration) {
        cancelTerrain();
        mSessionFailed = true;
    }
    return false;
}

bool WorldDriver::shouldInterruptCurrentTick() const noexcept {
    return mSessionFailed || dimensionTransitionFailed() || mSync.isDimensionTransitionPending();
}

void WorldDriver::discardQueuedDispatches() {
    cancelTerrain();
    mInSnapshot = false;

    clearPendingPersistentOps();
    mStreamer.discardQueuedDispatches();
}

void WorldDriver::clearPendingDispatches() {
    discardQueuedDispatches();
    resetSeekState();
    mSeekDrainActive = false;
}

void WorldDriver::resetSeekState() {
    mSeekTargetTick = -1;
    mSeekIsExport = mSeekParticlesStale = false;
    mBulkSeekMode                       = false;
    resetAppliedBlockOverrides();
    mChunks.setSeekBulkCatchUp(false);
}

void WorldDriver::finishSeekDrainIfSettled() {
    if (isSeekDrainPending() && mSeekTargetTick < 0 && !mBulkSeekMode && !mInSnapshot && isReplaySettled()) {
        mSeekDrainActive = false;
        syncLevelSimPause(shouldFreezeLevel());
    }
}

bool WorldDriver::isSeekDrainPending() const noexcept { return mSeekDrainActive.load(); }

void WorldDriver::cancelSeekDrain() noexcept {
    try {
        cancelTerrain();
        resetSeekState();
        finishSeekDrainIfSettled();
        syncLevelSimPause(shouldFreezeLevel());
    } catch (...) {
        mSessionFailed = true;
    }
}

void WorldDriver::setBulkSeekMode(bool active) {
    mChunks.setSeekBulkCatchUp(active);
    mBulkSeekMode = active;
    if (active) mSeekDrainActive = true;
    else finishSeekDrainIfSettled();
    syncLevelSimPause(shouldFreezeLevel());
}

MutationGateStatus WorldDriver::prepareMutationForSnapshot() { return prepareMutationForSeek(0, false); }

MutationGateStatus WorldDriver::prepareMutationForSeek(int targetTick, bool inPlace) {
    if (mSessionFailed || dimensionTransitionFailed()) return MutationGateStatus::Failed;
    if (mSync.isDimensionTransitionPending()) return MutationGateStatus::Wait;
    // ExportSession owns the capture receipt barrier before admitting a cut.

    auto const top  = mHost.clientSession().sessionState();
    bool const keep = inPlace && targetTick >= mCurrentTick && mScreenPreviewState.activeMatchesLanding(targetTick);
    bool const closing = !keep && (mScreenPreviewState.active() || mScreenPreviewState.closing())
                      && closeScreenPreview(top);
    bool const blocked = mScreenPreviewState.blocksMutation(top);
    if (closing || (blocked && mScreenPreviewState.closeWaitTicks() < ReplayScreenPreviewState::kMaxCloseWaitTicks)) {
        mWaitingForScreenClose = true;
        return MutationGateStatus::Wait;
    }
    if (!blocked) mScreenPreviewState.resetCloseWaitTicks();
    mWaitingForScreenClose = false;
    return MutationGateStatus::Ready;
}

bool WorldDriver::canRedirectSeekInPlace(int newTargetTick, bool duringChunkInjection, bool inPlacePlan) const {
    return mSeekTargetTick >= 0 && newTargetTick >= mCurrentTick && !mSeekIsExport && !mExportTimelineActive
        && !mScreenPreviewState.closing()
        && (!mScreenPreviewState.active() || (inPlacePlan && mScreenPreviewState.activeMatchesLanding(newTargetTick)))
        && !mInSnapshot && !shouldInterruptCurrentTick() && (!duringChunkInjection || !chunkInjectionHoldsReplay());
}

void WorldDriver::onSeekRedirectedInPlace(int newTargetTick) { mSeekTargetTick = newTargetTick; }

void WorldDriver::beforeSeekCatchUpTick(int currentTick, int targetTick, bool exportSeek, bool bulkCatchUp) {
    mSeekDrainActive = true;
    mCurrentTick     = currentTick;
    mSeekTargetTick  = targetTick;
    mSeekIsExport    = exportSeek;
    if (bulkCatchUp || !isInSeekParticleWindow(currentTick, targetTick, exportSeek)) {
        mSeekParticlesStale = true;
    } else if (std::exchange(mSeekParticlesStale, false)) {
        report(mHost.camera().clearParticles(activeGuard()));
    }
}

void WorldDriver::beforePreviewTickAdvance(int nextTick) {
    integration::setCompatReplayClock(nextTick, false);
}

void WorldDriver::onTickAdvanced(int32_t currentTick, bool bulkSeek) {
    mCurrentTick = currentTick;
    mEntityPoseStore->commitTick(mCurrentTick);
    mStreamer.setExternalAppliedTick(currentTick);
    flushPendingPersistentOps();
    mEnvironment.advanceRecordedTime();
    if (!bulkSeek) enforceReplayWorldTime();
}

void WorldDriver::afterReplayTickAdvanced(bool bulkCatchUp) {
    mEntityPoseStore->commitTick(mCurrentTick);
    report(mHost.actors().finishReplayActorTick(activeGuard(), bulkCatchUp));
    if (bulkCatchUp) return;
    syncLevelSimPause(shouldFreezeLevel());
}

void WorldDriver::holdItemUseBetweenTicks() {
    if (mHost.clientSession().capabilityBits().has(game::CapBit::ObserverSkinHud))
        report(mHost.actors().holdItemUseBetweenTicks(activeGuard()));
}

bool WorldDriver::shouldFreezeLevel() const noexcept {
    return mIsPaused && !mExportTimelineActive && mSeekTargetTick < 0 && !mBulkSeekMode && !mInSnapshot
        && !mSeekDrainActive && hasJoinedReplayWorld();
}

void WorldDriver::syncLevelSimPause(bool freeze) {
    auto       mode            = mSync.simulationMode();
    bool const dimTransition   = mSync.isDimensionTransitionPending();
    auto const session         = mHost.clientSession().sessionState();
    bool const allowLiveServer = playback::core::replay::isNonSpectatorInteractiveSession(session, mode);
    bool const effectiveFreeze = freeze && !allowLiveServer;
    bool const suppress        = mode.joined && !dimTransition && !allowLiveServer;
    if (mode.levelPaused == effectiveFreeze && mode.dimensionTransitionPending == dimTransition
        && mode.suppressServerSubTick == suppress) {
        return;
    }
    mode.levelPaused           = effectiveFreeze;
    mode.suppressServerSubTick = suppress;
    mSync.setSimulationMode(mode);
}

void WorldDriver::setSimulationPaused(bool paused) {
    auto mode   = mSync.simulationMode();
    mode.paused = paused;
    mSync.setSimulationMode(mode);
}
void WorldDriver::setSimulationTimeScale(float scale) {
    auto mode      = mSync.simulationMode();
    mode.timeScale = scale;
    mSync.setSimulationMode(mode);
}


void WorldDriver::onPausedChanged(bool paused) {
    mIsPaused = paused;
    syncLevelSimPause(shouldFreezeLevel());
    enforceReplayWorldTime();
}

void WorldDriver::onPlaybackSpeedChanged(float speed) {
    mPlaybackSpeed = speed;
    publishCompatSnapshot();
}

void WorldDriver::onSeekRequested(int targetTick, bool exportSeek, bool forceSnapshot) {
    mSeekDrainActive = true;
    mSeekTargetTick  = targetTick;
    mSeekIsExport    = exportSeek;
    if (forceSnapshot) mSeekParticlesStale = true;
    syncLevelSimPause(false);
}

void WorldDriver::onSeekFinished(int landedTick, bool resumeAfterSeek) {
    if (mSeekParticlesStale || mSeekIsExport) report(mHost.camera().clearParticles(activeGuard()));
    resetSeekState();
    mSeekDrainActive = mInSnapshot || !isReplaySettled();
    mCurrentTick     = landedTick;
    mEntityPoseStore->commitTick(mCurrentTick);
    mIsPaused        = !resumeAfterSeek;
    integration::setCompatReplayClock(landedTick, true);
    syncLevelSimPause(shouldFreezeLevel());
    enforceReplayWorldTime();
}

void WorldDriver::onExportTimeline(bool active) {
    mExportInitializing = mExportTimelineActive = active;
    auto mode           = mSync.simulationMode();
    mode.exportTimeline = active;
    mSync.setSimulationMode(mode);
    syncLevelSimPause(shouldFreezeLevel());
    if (active && capabilities().supportsScreenPreview) closeScreenPreview();
}

void WorldDriver::onExportInitFinished() {
    mExportInitializing = false;
    syncPreviewAfterSeek();
}

void WorldDriver::beginSnapshot(int32_t, format::PlaybackSnapshotContext const& ctx) {
    mEntityPoseStore->clear();
    clearPendingPersistentOps();
    mSeekDrainActive            = true;
    mInSnapshot                 = true;
    mSnapshotLocalPlayerApplied = false;
    auto const guard            = activeGuard();
    if (guard != game::WorldGuard{} && mTerrainGuard == guard) cancelTerrainForSnapshot();
    else cancelTerrain();
    mTerrainGuard = guard;
    resetNativeFollowPresentation();
    invalidateEntityVisibility();
    resetAppliedBlockOverrides();
    report(mHost.camera().clearParticles(activeGuard()));
    if (mModSessionActive) integration::ModDataRegistry::instance().resetReplayChannels();
    mEnvironment.restoreInitialDaylightCycle();
    mStreamer.beginExternalSnapshot(0, ctx);
    for (auto const& payload : mScoreboardTracker.takeRemovalPayloads()) {
        mStreamer.injectGamePacket(protocol::PacketIds::RemoveObjective, payload);
    }
}

void WorldDriver::endSnapshot(int32_t) {
    auto const guard      = activeGuard();
    auto const isResident = [this, guard](int32_t dim, int32_t x, int32_t z) {
        if (dim != guard.dimensionId || guard == game::WorldGuard{}) return false;
        auto const state = mHost.terrain().readColumnState(guard, {x, z});
        if (game::errorOf(state)) return false;
        return std::get<game::ColumnState>(state).ready();
    };
    if (mTerrainGuard != guard
        || !mChunks.enqueue(mTerrainGuard.dimensionId, std::move(mSnapshotTerrain), true, isResident)) {
        mSessionFailed = true;
        discardQueuedDispatches();
        return;
    }


    mInSnapshot = false;
    mStreamer.endExternalSnapshot();
    flushPendingPersistentOps();
    finishSeekDrainIfSettled();
}

void WorldDriver::injectConfigurationPackets(std::span<format::SerializedPacket const> packets) {
    for (auto const& packet : packets) applyConfigurationPacket(packet.packetId, packet.payload);
}

void WorldDriver::injectSnapshotPackets(
    format::PlaybackSnapshotContext const&    ctx,
    std::span<format::SerializedPacket const> packets,
    std::span<format::SerializedPacket const> configuration
) {
    beginSnapshot(0, ctx);
    injectConfigurationPackets(configuration);
    for (auto const& packet : packets) injectGamePacket(packet.packetId, packet.payload);
    endSnapshot(0);
}

void WorldDriver::observeStartGameType(std::string_view payload) {
    protocol::StartGameEnvironmentValues env{};
    if (protocol::parseStartGameEnvironment(payload, env)
        && protocol::isExplicitPlayerGameType(env.worldDefaultGameType)) {
        mRecordedWorldDefaultGameType = env.worldDefaultGameType;
    } else {
        auto const start = protocol::parseStartGameIdentity(payload);
        if (!start || !protocol::isExplicitPlayerGameType(start->gameType)) return;
        mRecordedWorldDefaultGameType = start->gameType;
    }
    mHost.worldPackets().setReplayDefaultGameType(mRecordedWorldDefaultGameType);
}

void WorldDriver::applyConfigurationPacket(uint16_t packetId, std::string_view payload) {
    if (packetId == protocol::PacketIds::StartGame) {
        observeStartGameType(payload);
        applyStartGameEnvironment(mEnvironment, payload);
        enforceReplayWorldTime();
    }
    mStreamer.enqueueTrackedPacket(packetId, payload, true);
}

void WorldDriver::applyLocalPlayerPayload(std::string_view payload) {
    injectGamePacket(protocol::PacketIds::AddPlayer, payload, true);
}

void WorldDriver::injectGamePacket(uint16_t packetId, std::string_view payload, bool isLocalPlayer) {
    namespace ids = protocol::PacketIds;
    if (isLocalPlayer) {
        if (packetId != ids::AddPlayer || (mInSnapshot && mSnapshotLocalPlayerApplied)
            || !protocol::parseAddPlayerHeader(payload)) {
            addDrops(mDroppedPackets, 1);
            return;
        }
        if (mInSnapshot) mSnapshotLocalPlayerApplied = true;
    }
    if (isScreenPreviewPacket(packetId)) {
        if (capabilities().supportsScreenPreview) trackScreenPacket(packetId, payload);
        return;
    }
    if (packetId == ReplayScreenPreviewState::kInventoryContentId
        || packetId == ReplayScreenPreviewState::kInventorySlotId) {
        mScreenPreviewState.recordContainerContents(packetId, payload, mCurrentTick);
    }
    if (packetId == ids::RemoveActor && mScreenPreviewState.active()) {
        auto const actor = protocol::parseRemoveActorUniqueId(payload);
        if (actor && mScreenPreviewState.shouldCloseForRemovedActor(*actor)) closeScreenPreview();
    }
    if (packetId == ids::ChangeDimension) {
        if (auto const target = protocol::parseChangeDimension(payload)) {
            auto pose = readLivePose();
            if (target->hasPosition) {
                pose.x           = target->x;
                pose.y           = target->y;
                pose.z           = target->z;
                pose.hasPosition = true;
            }
            ensureDimension(target->dimensionId, pose);
        } else addDrops(mDroppedPackets, 1);
        return;
    }
    if (PacketStreamer::isChunkPacketId(packetId) && shouldInterruptCurrentTick()) return;
    if (PacketStreamer::isChunkPacketId(packetId) && nativeChunksAvailable()) {

        std::optional<std::string> adapted;
        if (packetId == ids::FullChunkData) {
            auto const targetVersion = mHost.system().gameVersion();
            if (mCrossVersionMode) {
                adapted = protocol::adaptLevelChunkClientBiomeUpdate(
                    payload,
                    protocol::isGameVersionAtLeast(targetVersion, 60)
                );
            } else if (auto const targetHasBiomeUpdate = parseClientBiomeUpdateSupport(targetVersion)) {
                adapted = protocol::adaptLevelChunkClientBiomeUpdate(payload, *targetHasBiomeUpdate);
            }
        }
        std::vector<ChunkPacket> batch;
        batch.push_back({packetId, adapted ? std::move(*adapted) : std::string(payload)});
        if (!enqueueTerrain(std::move(batch))) {
            cancelTerrain();
            mSessionFailed = true;
        }
        return;
    }
    std::string rewrittenMode;
    if (packetId == ids::StartGame) observeStartGameType(payload);
    if (packetId == ids::UpdatePlayerGameType) {
        int64_t    target{};
        uint64_t   tick{};
        auto const mode = protocol::extractUpdatePlayerGameType(payload, &target, &tick);
        if (mode && (*mode == 5 || *mode == -1)) {
            rewrittenMode = protocol::encodeUpdatePlayerGameType(
                protocol::resolvePlayerGameType(*mode, mRecordedWorldDefaultGameType), target, tick
            );
            payload = rewrittenMode;
        }
    }
    if (!mInSnapshot && isBlockEditPacketId(packetId)) {
        auto dim = mSync.currentDimensionId();
        if (!dim && mTerrainGuard != game::WorldGuard{}) dim = mTerrainGuard.dimensionId;
        if (dim && *dim >= 0 && !invalidateColumnsFromBlockPacket(mChunks, *dim, packetId, payload)) {
            mChunks.invalidateDimension(*dim);
        }
    }
    bool const checkInjection = !mInSnapshot && (packetId == ids::GameRulesChanged || packetId == ids::LevelEvent);
    auto const observed =
        mEnvironmentObserver
            .observe(packetId, payload, mInSnapshot, checkInjection && chunkInjectionHoldsReplay(), false);
    if (observed.consumed) return;
    if (observed.rewritten) payload = *observed.rewritten;
    mScoreboardTracker.observePacket(packetId, payload);
    bool const allowParticles = mBulkSeekMode && isInSeekParticleWindow(mCurrentTick, mSeekTargetTick, mSeekIsExport);
    mStreamer.injectGamePacket(packetId, payload, isLocalPlayer, mBulkSeekMode, allowParticles);
}

void WorldDriver::supplyTerrainChunks(std::span<format::SerializedPacket const> packets) {
    for (auto const& packet : packets) {
        if (PacketStreamer::isChunkPacketId(packet.packetId)) injectGamePacket(packet.packetId, packet.payload);
    }
}

bool WorldDriver::supplyTerrainChunks(format::PersistentChunkColumn const& column) {
    if (!mUsingPersistentChunks || !mCrossVersionMode || !capabilities().supportsPersistentChunks) return false;
    auto const dimension = mSync.currentDimensionId();
    if (shouldInterruptCurrentTick() || !dimension || (column.dimensionId >= 0 && *dimension != column.dimensionId)) {
        addDrops(mDroppedFrames, 1);
        return false;
    }
    auto resolved        = column;
    resolved.dimensionId = *dimension;
    if (!nativeChunksAvailable()) return mStreamer.supplyTerrainChunks(resolved);
    auto encoded = protocol::encodePersistentChunkPackets(resolved);
    if (encoded.levelChunkPayload.empty()) return false;
    if (auto adapted = protocol::adaptLevelChunkClientBiomeUpdate(
            encoded.levelChunkPayload,
            protocol::isGameVersionAtLeast(mHost.system().gameVersion(), 60)
        ))
        encoded.levelChunkPayload = std::move(*adapted);
    std::vector<ChunkPacket> packets;
    packets.push_back({protocol::PacketIds::FullChunkData, std::move(encoded.levelChunkPayload)});
    if (!resolved.subChunks.empty() && !encoded.subChunkPayload.empty())
        packets.push_back({protocol::PacketIds::SubChunkPacket, std::move(encoded.subChunkPayload)});
    return enqueueTerrain(std::move(packets));
}

bool WorldDriver::applyPersistentChunk(std::string_view payload) {
    auto const column = format::decodePersistentChunkColumn(payload);
    if (column) return supplyTerrainChunks(*column);
    addDrops(mDroppedFrames, 1);
    return false;
}

void WorldDriver::setBlockOverrides(model::BlockOverrideSet overrides) {
    overrides.normalize();
    bool const hasOverrides = !overrides.isDefault();
    {
        std::lock_guard lock(mBlockOverridesMutex);
        if (mBlockOverrides != overrides) {
            mBlockOverrides = overrides;
            ++mBlockOverridesRevision;
        }
        mHasBlockOverrides.store(hasOverrides, std::memory_order_release);
    }
    mStreamer.setBlockOverrides(std::move(overrides));
}

bool WorldDriver::hasBlockOverrides() const noexcept { return mHasBlockOverrides.load(std::memory_order_acquire); }

// Leave only retryable entries in the batch. Count each terminal failure once.
bool WorldDriver::applyBlockBatch(
    game::WorldGuard guard, std::vector<format::PersistentBlockUpdateEntry>& updates, uint32_t retries, uint32_t limit
) {
    ScopedInternalBlockWriteGuard internalWriteGuard;
    if (guard.dimensionId >= 0) {
        for (auto const& entry : updates) {
            mChunks.invalidateColumn(guard.dimensionId, entry.x >> 4, entry.z >> 4);
        }
    }
    bool successful = true;
    auto result = mHost.persistentWorld().applyPersistentBlockUpdates(guard, updates);
    if (auto const* error = game::errorOf(result)) {
        if (error->code != game::ErrorCode::Unavailable && error->code != game::ErrorCode::Busy) {
            report(*error);
            addDrops(mDroppedBlocks, updates.size());
            updates.clear();
            return false;
        }
    } else {
        auto& outcome = std::get<game::PersistentBlockApplyOutcome>(result);
        successful = !outcome.failed && outcome.applied + outcome.deferred.size() == updates.size();
        if (outcome.failed) {
            addDrops(mDroppedBlocks, outcome.failed);
            log::warn(mHost.context(), "Failed to apply {} persistent block update(s)", outcome.failed);
        }
        updates = std::move(outcome.deferred);
    }
    if (!updates.empty() && retries >= limit) {
        log::warn(
            mHost.context(),
            "Dropping {} deferred block update(s) in dimension {} after {} retries",
            updates.size(),
            guard.dimensionId,
            retries
        );
        addDrops(mDroppedBlocks, updates.size());
        updates.clear();
        return false;
    }
    return successful;
}

void WorldDriver::reapplyBlockOverrides(bool force) {
    if (!hasJoinedReplayWorld() || shouldInterruptCurrentTick()) return;
    if (!mHost.clientSession().capabilityBits().has(game::CapBit::PersistentBlocks)) return;

    auto const guard = activeGuard();
    std::vector<model::BlockOverrideEntry> entriesSnapshot;
    uint64_t                               revision = 0;
    {
        std::lock_guard lock(mBlockOverridesMutex);
        revision = mBlockOverridesRevision;
        if (!force && mAppliedBlockOverridesGuard == guard && mAppliedBlockOverridesRevision == revision) return;
        if (force || mBlockOverridesRetryGuard != guard || mBlockOverridesRetryRevision != revision) {
            resetAppliedBlockOverrides();
            entriesSnapshot = mBlockOverrides.entries;
        } else if (mBlockOverridesExhausted) {
            return;
        } else if (mBlockOverridesRetryCooldown > 0) {
            --mBlockOverridesRetryCooldown;
            return;
        }
    }

    auto updates = std::exchange(mDeferredOverrides, {});
    updates.reserve(entriesSnapshot.size());
    for (auto const& entry : entriesSnapshot) {
        if (entry.dim != guard.dimensionId) continue;
        auto nbt = encodeCanonicalBlockNbt(entry.canonical);
        if (nbt.empty()) {
            mBlockOverridesFailed = true;
            addDrops(mDroppedBlocks, 1);
            continue;
        }
        updates.push_back(
            format::PersistentBlockUpdateEntry{
                .x        = entry.x,
                .y        = entry.y,
                .z        = entry.z,
                .layer    = entry.layer,
                .blockNbt = std::move(nbt),
            }
        );
    }

    constexpr uint32_t kBlockOverridesRetryInterval = 30u;
    constexpr uint32_t kMaxOverrideRetries          = 4u;
    auto const         submittedCount               = updates.size();
    if (!updates.empty() && !applyBlockBatch(guard, updates, mBlockOverridesRetries, kMaxOverrideRetries))
        mBlockOverridesFailed = true;
    mBlockOverridesRetryRevision = revision;
    mBlockOverridesRetryGuard    = guard;
    if (updates.empty()) {
        if (mBlockOverridesFailed) {
            mBlockOverridesExhausted = true;
            log::warn(mHost.context(), "Persistent block override revision {} exhausted in dimension {} after {} retries",
                      revision, guard.dimensionId, mBlockOverridesRetries);
            return;
        }
        if (submittedCount > 0) {
            log::info(mHost.context(), "Applied {} persistent block override(s)", submittedCount);
        }
        resetAppliedBlockOverrides();
        mAppliedBlockOverridesGuard    = guard;
        mAppliedBlockOverridesRevision = revision;
        return;
    }
    mDeferredOverrides = std::move(updates);
    ++mBlockOverridesRetries;
    mBlockOverridesRetryCooldown = kBlockOverridesRetryInterval;
}

std::vector<format::PersistentBlockUpdateEntry> WorldDriver::filterPersistentBlockUpdates(
    int32_t                                             dimensionId,
    std::span<format::PersistentBlockUpdateEntry const> entries
) const {
    if (!mHasBlockOverrides.load(std::memory_order_acquire)) {
        return {entries.begin(), entries.end()};
    }
    std::lock_guard lock(mBlockOverridesMutex);
    std::vector<format::PersistentBlockUpdateEntry> kept;
    kept.reserve(entries.size());
    for (auto const& entry : entries) {
        if (mBlockOverrides.find(dimensionId, entry.x, entry.y, entry.z, entry.layer) != nullptr) {
            continue;
        }
        kept.push_back(entry);
    }
    return kept;
}

void WorldDriver::applyPersistentBlockUpdates(format::PersistentBlockUpdates const& batch) {
    if (batch.entries.empty()) return;
    auto const guard = activeGuard();
    auto const dim   = batch.dimensionId >= 0 ? batch.dimensionId : guard.dimensionId;
    if (shouldInterruptCurrentTick() || !mSync.currentDimensionId()
        || (batch.dimensionId >= 0 && batch.dimensionId != guard.dimensionId)
        || !mHost.clientSession().capabilityBits().has(game::CapBit::PersistentBlocks)) {
        addDrops(mDroppedBlocks, batch.entries.size());
        return;
    }
    if (dim >= 0) {
        for (auto const& entry : batch.entries) {
            mChunks.invalidateColumn(dim, entry.x >> 4, entry.z >> 4);
        }
    }
    if (mHasBlockOverrides.load(std::memory_order_acquire)) {
        auto filtered = filterPersistentBlockUpdates(guard.dimensionId, batch.entries);
        if (filtered.empty()) return;
        mPendingPersistentOps.push_back({guard, std::move(filtered)});
        return;
    }
    mPendingPersistentOps.push_back({guard, batch.entries});
}

void WorldDriver::applyPersistentBlockUpdate(format::PersistentBlockUpdateEntry const& entry) {
    applyPersistentBlockUpdates({-1, {entry}});
}

void WorldDriver::applyPersistentItemUpdate(format::PersistentItemUpdateEntry const& entry) {
    if (!mCrossVersionMode) return;
    if (shouldInterruptCurrentTick() || !mSync.currentDimensionId()
        || !mHost.clientSession().capabilityBits().has(game::CapBit::PersistentItems)) {
        addDrops(mDroppedItems, 1);
        return;
    }
    mPendingPersistentOps.push_back({activeGuard(), entry});
}

void WorldDriver::clearPendingPersistentOps() { mPendingPersistentOps.clear(); }

void WorldDriver::flushPendingPersistentOps() {
    bool const hasOverrides = mHasBlockOverrides.load(std::memory_order_acquire);
    if ((mPendingPersistentOps.empty() && !hasOverrides) || !hasJoinedReplayWorld() || shouldInterruptCurrentTick()
        || !mStreamer.isSettled() || !mChunks.isSettled())
        return;
    // Preserve the admission guard and ordering even if a provider call changes the current session.
    // Bound retries by flushes because the replay clock can be frozen during seek/export.
    constexpr uint32_t kMaxBlockRetries = 120u;
    auto ops = std::exchange(mPendingPersistentOps, {});
    // A later batch supersedes a retry even when both first ran in this flush.
    using Blocks = std::vector<format::PersistentBlockUpdateEntry>;
    auto key = [](game::WorldGuard g, auto const& b) {
        return std::tuple{g.generation, g.sessionId, g.dimensionId, b.x, b.y, b.z, b.layer};
    };
    using Key = decltype(key(game::WorldGuard{}, format::PersistentBlockUpdateEntry{}));
    std::map<Key, Blocks const*> latest;
    // Build the index only on a retry. A provider can enqueue a fresh batch before its older retry returns.
    auto indexBatches = [&] {
        if (ops.size() < 2 || !latest.empty()) return;
        for (bool retry : {true, false}) {
            for (auto const& op : ops) {
                if ((op.retries != 0) != retry) continue;
                if (auto const* blocks = std::get_if<Blocks>(&op.data)) {
                    for (auto const& b : *blocks) latest[key(op.guard, b)] = blocks;
                }
            }
        }
    };
    if (std::ranges::any_of(ops, [](auto const& op) { return op.retries != 0; })) indexBatches();
    for (auto& op : ops) {
        if (auto* blocks = std::get_if<Blocks>(&op.data)) {
            auto superseded = [&](auto const& b) {
                auto it = latest.find(key(op.guard, b));
                return it != latest.end() && it->second != blocks;
            };
            if (op.retries) std::erase_if(*blocks, superseded);
            if (blocks->empty()) continue;
            if (mHasBlockOverrides.load(std::memory_order_acquire)) {
                *blocks = filterPersistentBlockUpdates(op.guard.dimensionId, *blocks);
                if (blocks->empty()) continue;
            }
            applyBlockBatch(op.guard, *blocks, op.retries, kMaxBlockRetries);
            if (!op.retries && !blocks->empty()) {
                indexBatches();
                std::erase_if(*blocks, superseded);
            }
            if (!blocks->empty() && op.guard == activeGuard()) {
                ++op.retries;
                mPendingPersistentOps.push_back(std::move(op));
            }
        } else {
            auto const& item   = std::get<format::PersistentItemUpdateEntry>(op.data);
            auto const  status = mHost.persistentWorld().applyPersistentItemUpdate(op.guard, item);
            if (!game::isOk(status)) addDrops(mDroppedItems, 1);
            report(status);
        }
    }
    if (mHasBlockOverrides.load(std::memory_order_acquire)) {
        reapplyBlockOverrides(false);
    }
}

void WorldDriver::queueRecordedCamera(EntityRenderPosition offset, float fov, std::optional<EntityRenderPose> view) {
    mEntityPoseStore->queueCameraOffset(offset, fov, view);
}

void WorldDriver::commitEntityPoses(int64_t tick) { mEntityPoseStore->commitTick(tick); }

void WorldDriver::onEntityRemoved(int64_t actorUniqueId) { mEntityPoseStore->removeActor(actorUniqueId); }

void WorldDriver::applyEntityMoves(std::span<format::EntityMoveSample const> moves) {
    if (moves.empty() || shouldInterruptCurrentTick()) return;
    for (auto const& s : moves) mEntityPoseStore->recordSample(s);
    if (!mHost.clientSession().capabilityBits().has(game::CapBit::EntityInterpolation) || mStreamer.hasPendingWork()) {
        mStreamer.pushExternalEntityMoves(moves, mCurrentTick, mBulkSeekMode);
        return;
    }
    auto const guard = activeGuard();
    while (!moves.empty()) {
        auto const& s      = moves.front();
        auto        status = mHost.actors().applyEntityMoveSample(guard, s);


        if (!game::isOk(status)) {
            // Keep the rest of this batch behind the first move that needed wire delivery.
            mStreamer.pushExternalEntityMoves(moves, mCurrentTick, mBulkSeekMode);
            break;
        }
        moves = moves.subspan(1);
    }
}

void WorldDriver::setAudioListenerSample(AudioListenerSample const& sample) {
    {
        std::lock_guard lock(mAudioListenerMutex);
        mAudioListenerSample = sample;
    }
    auto const result = mHost.audio().setListener(
        {sample.x, sample.y, sample.z, sample.valid, sample.followingRecorder}
    );
    if (game::isOk(result)) return;

    // Startup capabilities already report listener unavailability. Always report cleanup failures.
    auto const* err = game::errorOf(result);
    if (sample.valid && err && err->code == game::ErrorCode::Unavailable) return;
    report(result);
}

bool WorldDriver::shouldDispatchMemorySounds() const noexcept {
    return capabilities().supportsMemoryAudio
        && shouldDispatchReplayMemorySounds({
            .seekPending          = mBulkSeekMode || mSeekTargetTick >= 0,
            .processingSnapshot   = mInSnapshot,
            .paused               = mIsPaused,
            .continuousExport     = mExportTimelineActive && !mExportInitializing,
            .dropNewPreviewSounds = audio::preview::shouldDropNewSounds(),
        });
}

void WorldDriver::dispatchMemorySound(ReplayMemorySoundEvent const& event) {
    if (!event.blob || event.blob->empty() || !shouldDispatchMemorySounds()) return;
    AudioListenerSample listener;
    {
        std::lock_guard lock(mAudioListenerMutex);
        listener = mAudioListenerSample;
    }
    bool const spatial = event.is3D && mHost.clientSession().capabilityBits().has(game::CapBit::NativeSpatialAudio);
    bool const valid =
        listener.valid && std::isfinite(listener.x) && std::isfinite(listener.y) && std::isfinite(listener.z);
    bool const firstPerson = !event.is3D && mFollowingRecorderFirstPerson && (!valid || listener.followingRecorder);
    float      distance    = -1.0f;
    if (!spatial && !firstPerson) {
        if (!valid) {
            auto const pose = readLivePose();
            listener        = {pose.x, pose.y, pose.z, pose.positionValid()};
        }
        if (listener.valid) {
            for (auto const& actor : queryWorldEntities()) {
                if (!actor.recorder) continue;
                distance = std::hypot(listener.x - actor.x, listener.y - actor.y, listener.z - actor.z);
                break;
            }
        }
    }
    float volume = event.volume;
    if (event.is3D && !spatial && !event.useLegacyMaxDistance && std::isfinite(distance) && distance >= 0.0f) {
        float const nearDist = std::isfinite(event.minDistance) ? std::max(0.0f, event.minDistance) : 0.0f;
        float const farDist  = std::isfinite(event.maxDistance) && event.maxDistance > nearDist
                                 ? event.maxDistance
                                 : std::max(32.0f, nearDist + 1.0f);
        if (distance >= farDist) return;
        if (distance > nearDist) {
            float const gain  = (farDist - distance) / (farDist - nearDist);
            volume           *= gain * gain;
        }
        distance = -1.0f;
    }
    auto const effective =
        resolveMemorySoundEffectiveVolume(volume, firstPerson, spatial, event.minDistance, event.maxDistance, distance);
    if (!effective) return;
    report(
        mHost.audio().playMemorySound(
            {event.soundName,
             event.contentHash,
             event.is3D,
             event.minDistance,
             event.maxDistance,
             *effective,
             event.pitch,
             event.useLegacyMaxDistance,
             event.isTTS,
             *event.blob}
        )
    );
}

void WorldDriver::dispatchModRecord(ReplayModRecordEvent const& event) {
    if (!mModSessionActive) return;
    uint32_t flags = event.isBaseline ? PLAYBACK_RECORD_BASELINE : PLAYBACK_RECORD_NONE;
    if (event.catchUp || mBulkSeekMode) flags |= PLAYBACK_RECORD_CATCH_UP;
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

std::vector<WorldEntitySnapshot> WorldDriver::queryWorldEntities() const {
    auto const session = mHost.clientSession().sessionState();
    if (!session.inWorld) return {};
    bool const replay             = hasJoinedReplayWorld();
    bool const localIdentityKnown = session.localActorId != 0 || session.localRuntimeId != 0;
    auto const guard              = replay ? activeGuard() : session.guard;
    auto const result             = mHost.actors().enumerateActors(guard);
    if (!game::isOk(result)) return {};
    auto const&                      actors = std::get<0>(result);
    auto const                       pose   = readLivePose();
    auto const                       roster = replay ? mStreamer.roster() : ReplayEntityRoster{};
    std::vector<WorldEntitySnapshot> entities;
    entities.reserve(actors.size());
    for (auto const& key : actors) {
        auto sample = mHost.actors().readActorState(guard, key, game::ActorDetail::Pose);
        if (!game::isOk(sample) || !std::get<0>(sample)) continue;
        auto const& actor = *std::get<0>(sample);
        if (actor.dimensionId != guard.dimensionId) continue;
        bool const local = (session.localActorId != 0 && actor.uniqueId == session.localActorId)
                        || (session.localRuntimeId != 0 && actor.runtimeId == session.localRuntimeId);
        if (replay && local) continue;
        bool const recorder = replay ? actor.uniqueId == protocol::kRecordedPlayerUniqueId
                                    || actor.runtimeId == protocol::kRecordedPlayerRuntimeId
                                       : local;
        bool const player   = actor.isPlayer || (replay && roster.isKnownPlayer(actor.uniqueId));
        if (replay && player && !recorder && !localIdentityKnown) continue;
        auto const&         pos = actor.position;
        WorldEntitySnapshot entity;
        if (!recorder) entity.choice = makeEntityChoice(actor.uniqueId);
        entity.label = actor.displayName.empty() ? actor.typeId : actor.displayName;
        entity.filter = static_cast<uint8_t>(player ? EntityFilterCategory::Players : EntityFilterCategory::Other);
        entity.x = pos.x;
        entity.y = pos.y;
        entity.z = pos.z;
        if (pose.positionValid()) entity.distance = std::hypot(pose.x - pos.x, pose.y - pos.y, pose.z - pos.z);
        entity.recorder = recorder;
        entity.player   = player;
        entity.mob      = !player;
        entities.push_back(std::move(entity));
    }
    return entities;
}

uint64_t WorldDriver::entityBindingRevision() const { return mStreamer.entityBindingRevision(); }

void WorldDriver::mergeCompatibilityStats(format::ReplayCompatibilityReport& report) const {
    mStreamer.mergeCompatibilityStats(report);
    addDrops(report.droppedPackets, mDroppedPackets);
    addDrops(report.droppedFrames, mDroppedFrames);
    addDrops(report.droppedBlocks, mDroppedBlocks);
    addDrops(report.droppedItems, mDroppedItems);
}

// Game-thread only: reads non-atomic counters, containers, and screen preview state.
// Not noexcept because isReplaySettled() is not noexcept.
WorldDriverTelemetry WorldDriver::telemetry() const {
    auto const session = mHost.clientSession().sessionState();
    std::optional<bool> terrainLoadsPending;
    if (hasJoinedReplayWorld()) {
        auto const guard = activeGuard();
        if (guard != game::WorldGuard{}) terrainLoadsPending = mHost.terrain().hasPendingChunkLoads(guard);
    }
    return WorldDriverTelemetry{
        .currentTick                 = mCurrentTick,
        .totalTicks                  = mTotalTicks,
        .playbackSpeed               = mPlaybackSpeed,
        .paused                      = mIsPaused,
        .bulkSeekMode                = mBulkSeekMode,
        .inSnapshot                  = mInSnapshot,
        .seekDrainActive             = mSeekDrainActive.load(),
        .seekTargetTick              = mSeekTargetTick,
        .sessionFailed               = mSessionFailed,
        .waitingForScreenClose       = mWaitingForScreenClose.load(std::memory_order_acquire),
        .replaySettled               = isReplaySettled(),
        .chunkInjectionHoldsReplay   = chunkInjectionHoldsReplay(),
        .droppedPackets              = mDroppedPackets,
        .droppedFrames               = mDroppedFrames,
        .droppedBlocks               = mDroppedBlocks,
        .droppedItems                = mDroppedItems,
        .pendingPersistentOps        = mPendingPersistentOps.size(),
        .deferredOverrides           = mDeferredOverrides.size(),
        .blockOverrideRetries        = mBlockOverridesRetries,
        .blockOverrideFailed         = mBlockOverridesFailed,
        .blockOverrideExhausted      = mBlockOverridesExhausted,
        .pendingChunkPackets         = mChunks.pendingPacketCount(),
        .pendingChunkColumns         = mChunks.pendingColumnCount(),
        .dirtyChunkColumns           = mChunks.dirtyColumnCount(),
        .terrainLoadsPending         = terrainLoadsPending,
        .terrainRenderProgress       = mHost.terrain().terrainRenderProgress(),
        .topScreen                   = session.screenName,
        .screenOpen                  = session.screenOpen,
        .scheduledPopCount           = session.scheduledPopCount,
        .replayPreview               = session.replayPreview,
        .hasActiveScreenPreview      = mScreenPreviewState.active().has_value(),
        .screenPreviewTicks          = mScreenPreviewState.previewTicks(),
        .screenPreviewTriedOpenTick  = mScreenPreviewState.triedOpenTick(),
        .screenPreviewCloseWaitTicks = mScreenPreviewState.closeWaitTicks(),
        .recordedScreenCount         = mScreenPreviewState.recordedScreens().size(),
    };
}

void WorldDriver::publishCompatSnapshot() const {
    integration::CompatSessionSnapshot snapshot{};
    if (mStreamer.hasActiveStream()) {
        snapshot.replayActive            = true;
        snapshot.previewing              = !mExportTimelineActive;
        snapshot.paused                  = mIsPaused && !mExportTimelineActive;
        snapshot.catchingUp              = mSeekTargetTick >= 0 || mBulkSeekMode;
        snapshot.firstPersonFollow       = mFollowingRecorderFirstPerson;
        snapshot.thirdPersonFollow       = mFollowingRecorder && !mFollowingRecorderFirstPerson;
        snapshot.wholeHudHidden          = mPresentation.visibility.hideHud || visuals::isWholeHudHiddenNow();
        snapshot.currentTick             = mCurrentTick;
        snapshot.totalTicks              = mTotalTicks;
        snapshot.playbackSpeed           = mPlaybackSpeed;
        snapshot.replayTimeSeconds       = mCurrentTick / 20.0;
        snapshot.recordedPlayerRuntimeId = protocol::kRecordedPlayerRuntimeId;
        std::optional<int64_t> subject;
        if (mExportTimelineActive && mPresentation.camera.mode == game::CameraMode::ExportDriven) {
            auto const& observer = mPresentation.observer;
            snapshot.firstPersonFollow = observer.followActive && !mPresentation.camera.thirdPerson;
            snapshot.thirdPersonFollow = observer.followActive && mPresentation.camera.thirdPerson;
            if (observer.followActive) subject = observer.subjectActorId;
        } else if (mExportTimelineActive) {
            snapshot.firstPersonFollow = mExportCameraMode == model::CameraKeyframeMode::FirstPerson;
            snapshot.thirdPersonFollow = mExportCameraMode == model::CameraKeyframeMode::ThirdPerson;
            if (snapshot.firstPersonFollow || snapshot.thirdPersonFollow) {
                subject = mExportCameraSubject && !mExportCameraSubject->empty()
                            ? mStreamer.resolveSubjectRawId(*mExportCameraSubject)
                            : std::optional{protocol::kRecordedPlayerUniqueId};
            }
        } else if (mPresentation.observer.followActive && mPresentation.observer.subjectActorId) {
            subject                    = mPresentation.observer.subjectActorId;
            snapshot.firstPersonFollow = !mPresentation.camera.thirdPerson;
            snapshot.thirdPersonFollow = mPresentation.camera.thirdPerson;
        } else if (mFollowingRecorder) {
            subject = protocol::kRecordedPlayerUniqueId;
        }
        if (subject) {
            auto const binding              = resolveSubjectBinding(subject);
            snapshot.followedActorRuntimeId = binding.runtimeId;
            snapshot.firstPersonModHudVisible = snapshot.firstPersonFollow && isPlayerSubject(binding.kind)
                                             && !snapshot.wholeHudHidden
                                             && visuals::isHudElementShown(visuals::HudElement::Hotbar);
        }
    }
    integration::publishCompatSessionSnapshot(snapshot);
}

} // namespace playback::core::replay
