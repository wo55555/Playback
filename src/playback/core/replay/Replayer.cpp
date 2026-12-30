#include "playback/core/replay/Replayer.h"

#include "playback/audio/ExternalAudioPreview.h"
#include "playback/audio/PreviewAudio.h"
#include "playback/configuration/PreferencesStore.h"
#include "playback/core/format/ByteBuffer.h"
#include "playback/core/format/PlaybackArchiveReader.h"
#include "playback/io/ReplayPackArchive.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/model/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/replay/CameraSubjectPolicy.h"
#include "playback/core/replay/LegacyReplayLoader.h"
#include "playback/core/replay/ReplayDimensionState.h"
#include "playback/core/replay/ReplayReloadState.h"
#include "playback/core/model/ReplayWorldSpec.h"
#include "playback/core/replay/SimulationModePolicy.h"
#include "playback/utils/PathUtf8.h"
#include "playback/keyframe/CameraFollowMath.h"
#include "playback/keyframe/CameraTimelineEvaluator.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/keyframe/FreezeTimelineEvaluator.h"
#include "playback/keyframe/ThirdPersonPullBack.h"
#include "playback/utils/Log.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <iterator>
#include <utility>

namespace playback::core::replay {

namespace {

void invalidatePreviewLocked(
    ObserverRenderSnapshot&                     render,
    std::optional<keyframe::CameraRenderState>& pendingPark
) noexcept {
    keyframe::bumpPreviewPoseGeneration();
    keyframe::setPreviewCameraApplied(false);
    render.evaluatedCamera.reset();
    render.parkPending = false;
    pendingPark.reset();
}

struct SpawnAndCameraSeed {
    int32_t spawnX{0};
    int32_t spawnY{72};
    int32_t spawnZ{0};
    float   camX{0.0f};
    float   camY{73.62f};
    float   camZ{0.0f};
    float   camYaw{0.0f};
    float   camPitch{0.0f};
    float   camFov{70.0f};
};

[[nodiscard]] bool skipWireUuid(format::ByteBuffer& buf) {
    auto const data = buf.view();
    if (buf.mReadPointer > data.size() || data.size() - buf.mReadPointer < 16u) {
        return false;
    }
    buf.mReadPointer += 16u;
    return true;
}

// PackIdVersion is uuid + version triple + pack-type byte. Only the size matters here.
[[nodiscard]] bool skipPackIdVersion(format::ByteBuffer& buf) {
    if (!skipWireUuid(buf)) {
        return false;
    }
    for (int i = 0; i < 3; ++i) {
        if (!buf.getUnsignedInt()) {
            return false;
        }
    }
    return static_cast<bool>(buf.getByte());
}

// Manual ResourcePacksInfo body after the optional serialization-mode prefix.
[[nodiscard]] bool resourcePacksInfoDeclaresPacks(format::ByteBuffer& buf) {
    if (!buf.getBool() || !buf.getBool() || !buf.getBool() || !buf.getBool()) {
        return false;
    }
    if (!skipPackIdVersion(buf)) {
        return false;
    }
    auto const count = buf.getUnsignedVarInt();
    return static_cast<bool>(count) && count.value() > 0u;
}

// True when the latest recorded ResourcePacksInfo or ResourcePackStack names at least one pack.
// Cereal-only payloads are not decoded here; an unreadable body is treated as having no packs.
[[nodiscard]] bool recordedPacketDeclaresServerPacks(uint16_t packetId, std::string_view payload) {
    format::ByteBuffer buf(payload);
    if (packetId == protocol::PacketIds::ResourcePacksInfo) {
        auto const mode = buf.getByte();
        if (!mode) {
            return false;
        }
        // SerializationMode::CerealOnly has no manual pack list.
        if (mode.value() == 5u) {
            return false;
        }
        if (mode.value() != 0u && !buf.getBool()) {
            return false;
        }
        return resourcePacksInfoDeclaresPacks(buf);
    }

    if (packetId == protocol::PacketIds::ResourcePackStack) {
        auto const count = buf.getUnsignedVarInt();
        return static_cast<bool>(count) && count.value() > 0u;
    }
    return false;
}

[[nodiscard]] bool snapshotDeclaresServerResourcePacks(std::vector<format::ReplayPacketEvent> const& packets) {
    std::string_view latestInfo;
    std::string_view latestStack;
    bool             sawInfo  = false;
    bool             sawStack = false;
    for (auto const& packet : packets) {
        if (!packet.isConfiguration) {
            continue;
        }
        if (packet.packetId == protocol::PacketIds::ResourcePacksInfo) {
            latestInfo = packet.payload;
            sawInfo    = true;
        } else if (packet.packetId == protocol::PacketIds::ResourcePackStack) {
            latestStack = packet.payload;
            sawStack    = true;
        }
    }
    return (sawInfo && recordedPacketDeclaresServerPacks(protocol::PacketIds::ResourcePacksInfo, latestInfo))
        || (sawStack && recordedPacketDeclaresServerPacks(protocol::PacketIds::ResourcePackStack, latestStack));
}

[[nodiscard]] std::optional<ReplayArchiveContext> readArchiveContext(
    game::Context&               gameContext,
    ReplayArchiveDispatch&       dispatch,
    std::filesystem::path const& filePath,
    ReplayWorldSpec*             spec = nullptr
) {
    // CerealOnly snapshots may omit the manual list. Always validate a present index,
    // even if the snapshot already declares packs.
    auto const indexResult      = playback::core::io::packs::readEmbeddedPackIndex(filePath);
    bool       hasEmbeddedPacks = false;
    switch (indexResult.status) {
    case playback::core::io::packs::EmbeddedPackIndexStatus::Ok:
        hasEmbeddedPacks = true;
        break;
    case playback::core::io::packs::EmbeddedPackIndexStatus::NotFound:
    case playback::core::io::packs::EmbeddedPackIndexStatus::Empty:
        break;
    case playback::core::io::packs::EmbeddedPackIndexStatus::Malformed:
        log::warn(
            gameContext,
            std::format("Replayer: malformed resource_packs/index.json in {}", util::pathToUtf8(filePath))
        );
        return std::nullopt;
    case playback::core::io::packs::EmbeddedPackIndexStatus::TooLarge:
    case playback::core::io::packs::EmbeddedPackIndexStatus::ReadError:
        log::warn(
            gameContext,
            std::format(
                "Replayer: cannot read resource_packs/index.json in {}: {}",
                util::pathToUtf8(filePath),
                indexResult.status == playback::core::io::packs::EmbeddedPackIndexStatus::TooLarge ? "index too large"
                                                                                                   : indexResult.error
            )
        );
        return std::nullopt;
    }

    ReplayArchiveContext context{};
    context.filePath              = filePath;
    context.meta                  = dispatch.meta();
    context.usingPersistentChunks = dispatch.usingPersistentChunks();
    context.snapshotContexts      = dispatch.snapshotContexts();

    std::vector<format::ReplayPacketEvent> packets;
    std::string snapshotError;
    if (!dispatch.loadInitialSnapshotPackets(packets, &snapshotError)) {
        log::error(gameContext, "Replayer: cannot read initial snapshot in {}: {}", util::pathToUtf8(filePath), snapshotError);
        return std::nullopt;
    }
    for (auto const& packet : packets) {
        if (spec && packet.packetId == protocol::PacketIds::StartGame) {
            protocol::StartGameEnvironmentValues env{};
            if (protocol::parseStartGameEnvironment(packet.payload, env)) {
                spec->randomSeed = env.randomSeed;
            }
        }
        if (packet.isConfiguration) context.initialConfigPackets.push_back({packet.packetId, packet.payload});
    }
    context.hasServerResourcePacks = hasEmbeddedPacks || snapshotDeclaresServerResourcePacks(packets);
    // Preserve the declaration so WorldSync can try local packs or report Skipped on launch and reload.
    if (context.hasServerResourcePacks
        && indexResult.status == playback::core::io::packs::EmbeddedPackIndexStatus::NotFound) {
        log::warn(
            gameContext,
            "Replayer: {} declares server packs without resource_packs/index.json; falling back to local resources",
            util::pathToUtf8(filePath)
        );
    }
    context.compatibilityReport    = dispatch.compatibilityReport();
    return context;
}

// Block coordinates round toward negative infinity.
// The player then stands at the block centre, so a recorded 0.5 stays in block 0 instead of rounding to 1.
[[nodiscard]] int32_t recordedPositionToSpawnBlock(float value) noexcept {
    if (!std::isfinite(value)) {
        return 0;
    }
    return static_cast<int32_t>(std::floor(value));
}

[[nodiscard]] SpawnAndCameraSeed computeSafeSpawnAndInitialCamera(
    std::optional<keyframe::CameraRenderState> const& pose,
    int32_t                                           dimensionMinHeight = 0,
    int32_t                                           dimensionMaxHeight = 0
) noexcept {
    if (!pose.has_value()) {
        return SpawnAndCameraSeed{};
    }

    auto const& p            = *pose;
    bool const  finiteCoords = std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z);
    bool const  nonZero = finiteCoords && (std::abs(p.x) > 1e-3f || std::abs(p.y) > 1e-3f || std::abs(p.z) > 1e-3f);
    float const baseX   = nonZero ? p.x : 0.0f;
    float const baseZ   = nonZero ? p.z : 0.0f;
    // The snapshot's own range wins. Without one, keep the historical [-58, 300] fallback.
    bool const  hasHeightRange = isValidRecordedHeightRange(dimensionMinHeight, dimensionMaxHeight);
    float const minY           = hasHeightRange ? static_cast<float>(dimensionMinHeight) : -58.0f;
    float const maxY           = hasHeightRange ? static_cast<float>(dimensionMaxHeight) : 300.0f;
    float const baseY          = nonZero ? std::clamp(p.y, minY, maxY) : 80.0f;

    SpawnAndCameraSeed seed{};
    seed.spawnX   = recordedPositionToSpawnBlock(baseX);
    seed.spawnY   = recordedPositionToSpawnBlock(baseY);
    seed.spawnZ   = recordedPositionToSpawnBlock(baseZ);
    seed.camX     = baseX;
    seed.camY     = baseY;
    seed.camZ     = baseZ;
    seed.camYaw   = std::isfinite(p.yaw) ? p.yaw : 0.0f;
    seed.camPitch = std::isfinite(p.pitch) ? std::clamp(p.pitch, -89.9f, 89.9f) : 0.0f;
    seed.camFov   = (std::isfinite(p.fov) && p.fov > 1.0f && p.fov < 179.0f) ? p.fov : 70.0f;
    return seed;
}

[[nodiscard]] float lerpAngleDeg(float a, float b, float t) noexcept {
    float const diff = std::remainder(b - a, 360.0f);
    return keyframe::wrapFollowDegrees(a + diff * t);
}

[[nodiscard]] keyframe::CameraRenderState
interpolateLegacySamples(std::vector<LegacyReplaySample> const& samples, double tick) noexcept {
    if (samples.empty()) {
        return keyframe::CameraRenderState{0.0f, 72.0f, 0.0f, 0.0f, 0.0f, 0.0f, 70.0f};
    }
    if (tick <= static_cast<double>(samples.front().tick) || samples.size() == 1) {
        auto const& s = samples.front();
        return keyframe::CameraRenderState{s.x, s.y, s.z, s.yaw, s.pitch, 0.0f, s.fov};
    }
    if (tick >= static_cast<double>(samples.back().tick)) {
        auto const& s = samples.back();
        return keyframe::CameraRenderState{s.x, s.y, s.z, s.yaw, s.pitch, 0.0f, s.fov};
    }

    auto const it =
        std::ranges::lower_bound(samples, tick, std::ranges::less{}, [](LegacyReplaySample const& s) noexcept {
            return static_cast<double>(s.tick);
        });
    if (it == samples.begin()) {
        auto const& s = *it;
        return keyframe::CameraRenderState{s.x, s.y, s.z, s.yaw, s.pitch, 0.0f, s.fov};
    }
    if (it == samples.end()) {
        auto const& s = samples.back();
        return keyframe::CameraRenderState{s.x, s.y, s.z, s.yaw, s.pitch, 0.0f, s.fov};
    }

    auto const&  a    = *std::prev(it);
    auto const&  b    = *it;
    double const span = static_cast<double>(b.tick - a.tick);
    float const  t    = span > 1e-6 ? static_cast<float>((tick - static_cast<double>(a.tick)) / span) : 0.0f;

    return keyframe::CameraRenderState{
        a.x + (b.x - a.x) * t,
        a.y + (b.y - a.y) * t,
        a.z + (b.z - a.z) * t,
        lerpAngleDeg(a.yaw, b.yaw, t),
        a.pitch + (b.pitch - a.pitch) * t,
        0.0f,
        a.fov + (b.fov - a.fov) * t,
    };
}

[[nodiscard]] LivePose capturedView(WorldDriver const& driver) {
    if (auto const cap = driver.captureClientCamera()) {
        return LivePose{
            .x     = static_cast<float>(cap->x),
            .y     = static_cast<float>(cap->y),
            .z     = static_cast<float>(cap->z),
            .yaw   = cap->yaw,
            .pitch = cap->pitch,
            .fov   = cap->fov,
            .valid = true,
        };
    }
    return LivePose{};
}

using CameraMode = core::model::CameraKeyframeMode;

void publishCameraFeedback(WorldDriver& driver, CameraMode mode, bool followingRecorder, AudioListenerSample listener) {
    listener.followingRecorder = followingRecorder;
    auto const policy          = playback::core::replay::evaluateCameraModeSubjectPolicy(mode);
    driver.setFollowingRecorder(followingRecorder, followingRecorder && policy.hideSubject);
    driver.setAudioListenerSample(listener);
}

} // namespace

Replayer::Replayer(game::Context& context) : Replayer(game::host(context)) {}

Replayer::Replayer(game::IPlatformHost& host) : mHost(host), mDriver(mHost), mLegacyLoader(loadLegacyReplay) {}

ReplaySessionCapabilities Replayer::capabilities() const noexcept { return mDriver.capabilities(); }

bool Replayer::observerSyncPending() const noexcept { return mDriver.observerPending(); }

game::Presentation Replayer::presentation() const { return mDriver.presentation(); }

game::Status Replayer::present(game::WorldGuard guard, game::Presentation const& value) {
    auto status = mDriver.present(guard, value);
    if (game::isOk(status) && value.camera.pose) mUserCameraTakeoverPending.store(false);
    return status;
}

game::Status Replayer::setOfflineGate(bool gated, std::optional<std::uint64_t> grantTick) {
    if (!gated && grantTick) {
        return game::makeError(
            game::ErrorCode::InvalidArgument,
            {},
            "setOfflineGate",
            "An offline grant requires gating"
        );
    }
    auto& sync           = mDriver.sync();
    auto  mode           = sync.simulationMode();
    mode.gateClientTicks = gated;
    mode.grantTick       = grantTick;
    sync.setSimulationMode(mode);
    auto const applied = sync.simulationMode();
    if (applied.gateClientTicks != gated || applied.grantTick != grantTick) {
        return game::makeError(game::ErrorCode::Failed, {}, "setSimulationMode", "Offline gate was not applied");
    }
    return game::okStatus();
}

void Replayer::onSessionChanged(game::SessionState const& session) {
    if (!session.inWorld && mLiveSessionAtomic.load(std::memory_order_acquire)) notifyLiveWorldExited();
    std::lock_guard lock(mRequestMutex);
    if (mRequestGuard != session.guard || mConnectionId != session.connectionId || !session.inWorld) {
        mRequests.clear();
        mAdmittedRequests = 0;
        mRequestBytes     = 0;
        mRequestGuard     = session.guard;
        mConnectionId     = session.connectionId;
    }
}

void Replayer::onPacket(game::PacketView const& packet) {
    if (packet.synthetic || packet.direction != game::PacketDirection::Outbound
        || packet.packetId != protocol::PacketIds::SubChunkRequestPacket || packet.payload.empty())
        return;
    std::lock_guard lock(mRequestMutex);
    if (!isActive() || mLiveSessionAtomic.load(std::memory_order_acquire) || mRequestOverflow
        || packet.guard != mRequestGuard || packet.connectionId != mConnectionId)
        return;
    constexpr std::size_t budget = 64u * 1024u * 1024u;
    if (packet.payload.size() > budget - mRequestBytes
        || sizeof(std::string) > budget - mRequestBytes - packet.payload.size()) {
        mRequestOverflow = true;
        return;
    }
    if (packet.replayRequestAccepted && packet.guard.sessionId
        && mDriver.streamer().tryQueueIndexedSubChunkRequest(packet.payload, packet.guard.dimensionId)) {
        ++mAdmittedRequests;
        *packet.replayRequestAccepted = true;
        return;
    }
    mRequests.emplace_back(packet.payload);
    mRequestBytes += sizeof(std::string) + packet.payload.size();
}

bool Replayer::drainRequests(game::WorldGuard guard) {
    std::vector<std::string> requests;
    std::size_t              admitted;
    bool                     overflow;
    {
        std::lock_guard lock(mRequestMutex);
        if (guard != mRequestGuard) return true;
        requests.swap(mRequests);
        admitted      = std::exchange(mAdmittedRequests, 0);
        mRequestBytes = 0;
        overflow      = std::exchange(mRequestOverflow, false);
    }
    if (overflow) {
        failReplaySession("Replay subchunk request queue exceeded 64 MiB");
        return false;
    }
    if (admitted || !requests.empty()) {
        mRequestCount += admitted + requests.size();
        mDriver.streamer().tickSubChunkWaves(0.f, mRequestCount, requests);
    }
    return true;
}

game::Status Replayer::shutdown() {
    std::lock_guard owner(mArchiveOwnerMutex);
    if (mShutdownComplete) return game::okStatus();
    if (!std::exchange(mShuttingDown, true)) {
        stopOwned();
        mDriver.sync().reset();
        mLastLifecycleTick = std::chrono::steady_clock::now();
    }
    auto const now     = std::chrono::steady_clock::now();
    auto const elapsed = std::chrono::duration<float>(now - std::exchange(mLastLifecycleTick, now)).count();
    mDriver.tickWorldLifecycle(std::clamp(elapsed, 0.f, 0.25f));
    if (mDriver.sync().phase() != WorldSync::Phase::Idle || observerSyncPending() || !audio::preview::reset()) {
        return game::makeError(game::ErrorCode::Busy, {}, "Replayer::shutdown", "Waiting for replay cleanup");
    }
    if (auto result = mHost.camera().setInputAuthority({}); !game::isOk(result)) return result;
    mShutdownComplete = true;
    return game::okStatus();
}

void Replayer::publishDispatch(bool newSession) {
    if (newSession) mLastLifecycleTick = std::chrono::steady_clock::now();
    auto  next   = std::make_shared<PublishedDispatchSnapshot>();
    auto& d      = *mDispatch;
    next->isOpen = d.isOpen();
    if (next->isOpen) {
        next->dispatchBindingRevision  = d.bindingRevision();
        next->currentChunkIndex        = d.currentChunkIndex();
        next->hasPendingChunkBoundary  = d.hasPendingChunkBoundary();
        next->hasDeferredSnapshot      = d.hasDeferredSnapshot();
        next->hasInterruptedTick       = d.hasInterruptedTick();
        next->readersExhausted         = d.readersExhausted();
        next->appliedTick              = d.appliedTick();
        next->totalTicks               = d.schedule().totalTicks();
        next->dimensionTransitionTicks = d.schedule().dimensionTransitionTicks();
        next->compatibilityReport      = d.compatibilityReport();
        next->initialCameraPose        = d.initialCameraPose();
        next->players                  = d.replayPlayers();
        next->entities                 = d.replayEntities();
        next->worldEntities            = d.snapshotWorldEntities();
        auto& poses                    = *next->poses;
        poses.mRoster                  = d.mRoster;
        poses.mHasLatestPose           = d.mHasLatestPose;
        poses.mLatestPose              = d.mLatestPose;
        poses.mEntityPoses             = d.mEntityPoses;
        poses.mPlayerUuidChoices       = d.mPlayerUuidChoices;
        std::swap(static_cast<EntityPoseHistory&>(poses.mPoseHistory), static_cast<EntityPoseHistory&>(d.mPoseHistory));
    }
    std::shared_ptr<PublishedDispatchSnapshot const> retired;
    {
        std::lock_guard lock(mMutex);
        if (newSession) invalidatePreviewLocked(mObserverRenderSnapshot, mPendingObserverPark);
        if (newSession || next->dispatchBindingRevision != mPublishedSnapshot->dispatchBindingRevision) {
            ++mBindingGeneration;
        }
        retired = std::exchange(mPublishedSnapshot, std::move(next));
    }
    // No reader can still be sampling the retired buffer. Restore the writer's history
    // without rounding sample times or losing camera offsets and sub-tick local view samples.
    if (d.isOpen()) {
        if (!d.mPoseHistory.resetPending) {
            static_cast<EntityPoseHistory&>(d.mPoseHistory) = std::move(retired->poses->mPoseHistory);
        }
        for (auto const& apply : d.mPoseHistory.changes) apply(d.mPoseHistory);
    }
    d.mPoseHistory.resetPending = false;
    d.mPoseHistory.changes.clear();
}

Replayer::~Replayer() {
    std::lock_guard owner(mArchiveOwnerMutex);
    if (mShutdownComplete) return;
    endExportTimelineOwned();
    mActive.store(false, std::memory_order_release);
    audio::external::stopPreview();
    (void)audio::preview::reset();
    mDispatch->close();
}


void Replayer::setLegacyReplayLoader(LegacyReplayLoaderFn fn) {
    std::lock_guard lock(mMutex);
    mLegacyLoader = std::move(fn);
}

void Replayer::sweepOrphanWorldsIfIdle() { mDriver.sync().sweepOrphanWorldsIfIdle(); }

bool Replayer::requireClientTick() const {
    auto const caps = mHost.clientSession().capabilities();
    if (caps.clientTick.available) return true;
    log::error(
        mHost.context(),
        std::format(
            "Replayer: version={} primitive=clientTick reason={}",
            mHost.system().gameVersion(),
            caps.clientTick.reason.empty() ? "clientTick capability unavailable" : caps.clientTick.reason
        )
    );
    return false;
}

void Replayer::enterLiveSession() {
    std::lock_guard owner(mArchiveOwnerMutex);
    if (mShuttingDown) return;
    if (!requireClientTick()) return;
    if (isReplayWorldTransitioning()) {
        return;
    }

    if (!mActive.load(std::memory_order_acquire)) {
        mLiveWorldExitPending.store(false, std::memory_order_release);
        mDriver.enterLiveSession();
    }
    LivePose const                   livePose     = capturedView(mDriver);
    std::vector<WorldEntitySnapshot> liveEntities = mDriver.queryWorldEntities();
    std::string const                gameVer      = mHost.system().gameVersion();
    int const                        protoVer     = mHost.system().protocolVersion();

    if (!mActive.load(std::memory_order_acquire)) {
        mDispatch->close();
        publishDispatch(true);
    }
    {
        std::lock_guard lock(mMutex);
        if (!mActive.load(std::memory_order_acquire)) {
            mReplayFilePath.clear();
            mRecordedGameVersion      = gameVer;
            mCompatibilityReport      = {};
            mCompatibilityReport.mode = format::ReplayCompatibilityMode::SameProtocol;

            LegacyReplayData liveData;
            liveData.displayName     = "Live Session";
            liveData.gameVersion     = gameVer;
            liveData.protocolVersion = protoVer;
            liveData.totalTicks      = 600;
            liveData.compatibility   = mCompatibilityReport;

            LegacyReplaySample s0;
            s0.tick  = 0.0f;
            s0.x     = livePose.valid ? livePose.x : 0.0f;
            s0.y     = livePose.valid ? livePose.y : 72.0f;
            s0.z     = livePose.valid ? livePose.z : 0.0f;
            s0.yaw   = livePose.valid ? livePose.yaw : 0.0f;
            s0.pitch = livePose.valid ? livePose.pitch : 0.0f;
            s0.fov   = (livePose.valid && livePose.fov > 1.0f) ? livePose.fov : 70.0f;
            liveData.samples.push_back(s0);

            auto sEnd = s0;
            sEnd.tick = 600.0f;
            liveData.samples.push_back(sEnd);

            liveData.players.push_back(
                ReplayPlayerInfo{
                    .uuid     = {},
                    .name     = "Recorder",
                    .recorder = true,
                    .present  = true,
                }
            );
            liveData.entities.push_back(
                ReplayEntityInfo{
                    .choice   = {},
                    .label    = "Recorder",
                    .filter   = 0,
                    .x        = s0.x,
                    .y        = s0.y - 1.62f,
                    .z        = s0.z,
                    .height   = 1.8f,
                    .distance = 0.0f,
                    .recorder = true,
                    .player   = true,
                    .mob      = false,
                }
            );

            mLegacyData    = std::move(liveData);
            mHasLegacyData = true;
            mLiveSession   = true;
            mLiveSessionAtomic.store(true, std::memory_order_release);
            mSnapshotPrimed = false;
            mSawWorldActive = false;
            mPendingSeekTick.reset();
            mClock.reset(600, true);
            mClientTickClock.reset();
            mClientTickClock.freezePartial(0.0f);
            mPreviewPlayheadTick     = 0;
            mLastNotifiedPaused      = mClock.isPaused();
            mNotifiedTimeScale       = 1.0f;
            mDegradedFollowRetry.reset();
            mFullscreenNativeControl = false;
            mCamera.reset();
            mUserCameraTakeoverPending.store(false);
            mCamera.seedFreeCamera(s0.x, s0.y, s0.z, s0.yaw, s0.pitch, s0.fov);
            mSeekPending.store(false, std::memory_order_release);
            mActive.store(true, std::memory_order_release);
        } else if (livePose.valid) {
            mCamera.syncFreeCameraFromLivePose(livePose);
        }

        mCachedLiveEntities = std::move(liveEntities);
        syncAtomicsLocked();
    }
}

void Replayer::exitLiveSession() { requestStop(); }

void Replayer::notifyLiveWorldExited() noexcept { mLiveWorldExitPending.store(true, std::memory_order_release); }

bool Replayer::start(std::filesystem::path const& filePath) {
    std::lock_guard owner(mArchiveOwnerMutex);
    return startOwned(filePath);
}

bool Replayer::startOwned(std::filesystem::path const& filePath) {
    if (mShuttingDown || exportPhase() != ReplayExportTimelinePhase::Inactive) return false;
    if (!requireClientTick()) return false;
    if (filePath.empty() || isReplayWorldTransitioning()) {
        return false;
    }

    LegacyReplayLoaderFn legacyLoader;
    {
        std::lock_guard lock(mMutex);
        legacyLoader = mLegacyLoader;
    }

    std::string const runtimeGameVer  = mHost.system().gameVersion();
    int const         runtimeProtoVer = mHost.system().protocolVersion();

    auto staged                    = std::make_unique<ReplayArchiveDispatch>();
    staged->mPoseHistory.recording = true;

    std::string                       archiveErr;
    bool                              archiveOpened = false;
    int                               totalTicks    = 0;
    ReplayWorldSpec                   spec{};
    float                             camX     = 0.0f;
    float                             camY     = 72.0f;
    float                             camZ     = 0.0f;
    float                             camYaw   = 0.0f;
    float                             camPitch = 0.0f;
    float                             camFov   = 70.0f;
    std::string                       recordedVer;
    format::ReplayCompatibilityReport compatReport{};
    LegacyReplayData                  legacyData;

    {
        archiveOpened = staged->open(filePath, runtimeGameVer, runtimeProtoVer, &archiveErr) && staged->isOpen();
        if (archiveOpened) {
            auto const&   meta      = staged->meta();
            auto const&   initCtx   = staged->initialContext();
            int32_t const minHeight = initCtx.dimensionMinHeight;
            int32_t const maxHeight = initCtx.dimensionMaxHeight;
            auto const    seed = computeSafeSpawnAndInitialCamera(staged->initialCameraPose(), minHeight, maxHeight);
            totalTicks         = std::max(1, staged->schedule().totalTicks());

            spec.levelName = meta.worldName.empty() ? (meta.name.empty() ? std::string("Playback Replay") : meta.name)
                                                    : meta.worldName;
            spec.spawnX    = seed.spawnX;
            spec.spawnY    = seed.spawnY;
            spec.spawnZ    = seed.spawnZ;
            spec.useVoidGenerator = true;
            spec.networkVersion   = runtimeProtoVer;

            camX     = seed.camX;
            camY     = seed.camY;
            camZ     = seed.camZ;
            camYaw   = seed.camYaw;
            camPitch = seed.camPitch;
            camFov   = seed.camFov;

            recordedVer  = meta.gameVersion.empty() ? runtimeGameVer : meta.gameVersion;
            compatReport = staged->compatibilityReport();
        }
    }

    bool hasServerPacks = false;
    if (archiveOpened) {
        auto const archiveCtx = readArchiveContext(mHost.context(), *staged, filePath, &spec);
        if (!archiveCtx || !mDriver.onArchiveOpened(*archiveCtx, &archiveErr)) return false;
        hasServerPacks = archiveCtx->hasServerResourcePacks;
    }

    if (!archiveOpened) {
        if (!legacyLoader || !isLegacyReplayArchive(filePath)) {
            log::warn(
                mHost.context(),
                std::format(
                    "Replayer: failed to open archive {}: {}",
                    util::pathToUtf8(filePath),
                    archiveErr.empty() ? "unknown error" : archiveErr
                )
            );
            return false;
        }

        std::string legacyErr;
        if (!legacyLoader(filePath, legacyData, legacyErr, runtimeGameVer, runtimeProtoVer)) {
            log::warn(
                mHost.context(),
                std::format(
                    "Replayer: failed to load replay {}: {}",
                    util::pathToUtf8(filePath),
                    legacyErr.empty() ? archiveErr : legacyErr
                )
            );
            return false;
        }

        totalTicks     = std::max(0, legacyData.totalTicks);
        spec.levelName = legacyData.displayName.empty() ? std::string("Playback Replay") : legacyData.displayName;
        spec.useVoidGenerator = false;
        spec.networkVersion   = runtimeProtoVer;

        if (!legacyData.samples.empty()) {
            auto const& s0 = legacyData.samples.front();
            spec.spawnX    = recordedPositionToSpawnBlock(s0.x);
            spec.spawnY    = std::clamp(recordedPositionToSpawnBlock(s0.y), 4, 240);
            spec.spawnZ    = recordedPositionToSpawnBlock(s0.z);
            camX           = s0.x;
            camY           = s0.y;
            camZ           = s0.z;
            camYaw         = s0.yaw;
            camPitch       = s0.pitch;
            camFov         = (std::isfinite(s0.fov) && s0.fov > 1.0f) ? s0.fov : 70.0f;
        } else {
            spec.spawnX = 0;
            spec.spawnY = 72;
            spec.spawnZ = 0;
        }

        recordedVer  = legacyData.gameVersion.empty() ? runtimeGameVer : legacyData.gameVersion;
        compatReport = legacyData.compatibility;
    }

    bool const disablePacks =
        hasServerPacks && configuration::PreferencesStore(mHost).loadReplayPreferences().disableServerResourcePacks;
    if (archiveOpened && hasServerPacks && !disablePacks) {
        spec.replayFile = filePath;
    }

    std::string worldErr;
    if (!mDriver.enterReplayWorld(spec, &worldErr)) {
        log::warn(
            mHost.context(),
            std::format(
                "Replayer: enterReplayWorld failed for {}: {}",
                util::pathToUtf8(filePath),
                worldErr.empty() ? "unknown error" : worldErr
            )
        );
        mDispatch->close();
        publishDispatch();
        std::lock_guard lock(mMutex);
        clearSessionStateLocked();
        return false;
    }

    mDispatch = std::move(staged);
    onSessionChanged(mHost.clientSession().sessionState());
    publishDispatch(true);
    {
        std::lock_guard lock(mMutex);
        mReplayFilePath = filePath;
        mLiveSession    = false;
        mLiveSessionAtomic.store(false, std::memory_order_release);
        mLiveWorldExitPending.store(false, std::memory_order_release);
        mRecordedGameVersion                   = std::move(recordedVer);
        mCompatibilityReport                   = compatReport;
        mReplayHasServerResourcePacks          = hasServerPacks;
        mLoadedWithServerResourcePacksDisabled = disablePacks;
        mCachedLiveEntities.clear();

        if (archiveOpened) {
            mHasLegacyData = false;
            mLegacyData    = {};
        } else {
            mHasLegacyData = true;
            mLegacyData    = std::move(legacyData);
        }

        mClock.reset(totalTicks, true);
        mClientTickClock.reset();
        mClientTickClock.freezePartial(0.0f);
        mWorldFailureHandled          = false;
        mPreviewPlayheadTick          = 0;
        mActiveSeekTarget             = -1;
        mLastNotifiedPaused           = mClock.isPaused();
        mNotifiedTimeScale            = 1.0f;
        mDegradedFollowRetry.reset();
        mClientTickSeekWindowEntered  = false;
        mClientTickBulkCatchUpActive  = false;
        mClientTickWorldReadyNotified = false;
        mPreviewPlayheadTickAtomic.store(0, std::memory_order_release);
        mFullscreenNativeControl = false;
        mSnapshotPrimed          = false;
        mPendingSeekTick.reset();
        mCamera.reset();
        mUserCameraTakeoverPending.store(false);
        mCamera.seedFreeCamera(camX, camY, camZ, camYaw, camPitch, camFov);
        mSeekPending.store(false, std::memory_order_release);
        mActive.store(true, std::memory_order_release);
        syncAtomicsLocked();
    }

    auto const ws = mDriver.worldState();
    {
        std::lock_guard lock(mMutex);
        mSawWorldActive = ws.active || ws.transitioning || ws.joined || ws.ready;
    }

    // World entry and initial snapshot admission are completed on a client tick.
    mDriver.setSimulationPaused(false);
    mDriver.setSimulationTimeScale(1.0f);
    return true;
}

void Replayer::requestStop() {
    std::lock_guard owner(mArchiveOwnerMutex);
    stopOwned();
}

void Replayer::stopOwned() {
    endExportTimelineOwned();
    mPreExportPresentation.reset(); // Guard expiry restores native state on detach.
    mDispatch->close();
    publishDispatch();
    {
        std::lock_guard lock(mMutex);
        clearSessionStateLocked();
    }

    {
        std::lock_guard lock(mRequestMutex);
        mRequests.clear();
        mAdmittedRequests             = 0;
        mRequestBytes = mRequestCount = 0;
        mRequestOverflow              = false;
    }
    audio::external::stopPreview();
    (void)audio::preview::reset();

    publishCameraFeedback(mDriver, CameraMode::Interpolated, false, {});
    clearCameraOverrideOwned({.teardownOrReset = true});
    mDriver.setThirdPerson(false);
    mDriver.setHudHidden(false);
    mDriver.requestStop();
}

bool Replayer::requestReloadCurrentReplay(int restoreTick) {
    std::lock_guard owner(mArchiveOwnerMutex);
    if (mShuttingDown || exportPhase() != ReplayExportTimelinePhase::Inactive) return false;
    std::filesystem::path targetPath;
    bool                  wasPacketReplay = false;
    LegacyReplayLoaderFn  legacyLoader;
    int                   currentTotalTicks = 0;
    {
        std::lock_guard lock(mMutex);
        if (!mActive.load(std::memory_order_acquire) || mReplayFilePath.empty()) {
            return false;
        }
        targetPath        = mReplayFilePath;
        wasPacketReplay   = mPublishedSnapshot->isOpen;
        legacyLoader      = mLegacyLoader;
        currentTotalTicks = mClock.totalTicks();
    }

    if (mDriver.capabilities().supportsAsyncWorldReload) {
        int const clampedTick = std::clamp(restoreTick, 0, std::max(0, currentTotalTicks));
        stopOwned();
        return mDriver.sync().schedulePendingReload(targetPath, clampedTick);
    }

    std::string const runtimeGameVer  = mHost.system().gameVersion();
    int const         runtimeProtoVer = mHost.system().protocolVersion();

    if (wasPacketReplay) {
        auto staged                    = std::make_unique<ReplayArchiveDispatch>();
        staged->mPoseHistory.recording = true;
        std::string openErr;
        if (!staged->open(targetPath, runtimeGameVer, runtimeProtoVer, &openErr) || !staged->isOpen()) {
            log::warn(
                mHost.context(),
                std::format("Replayer: archive reload failed for {}: {}", util::pathToUtf8(targetPath), openErr)
            );
            return false;
        }

        int const  totalTicks  = std::max(1, staged->schedule().totalTicks());
        int const  clampedTick = std::clamp(restoreTick, 0, std::max(0, totalTicks));
        auto const archiveCtx  = readArchiveContext(mHost.context(), *staged, targetPath);
        if (!archiveCtx) return false;
        bool const hasServerPacks = archiveCtx->hasServerResourcePacks;
        bool const disablePacks =
            configuration::PreferencesStore(mHost).loadReplayPreferences().disableServerResourcePacks;
        auto const packPath = hasServerPacks && !disablePacks ? targetPath : std::filesystem::path{};
        if (!mDriver.onArchiveOpened(*archiveCtx, &openErr)
            || !mDriver.sync().reloadReplayResourcePacks(packPath, &openErr)) {
            return false;
        }
        mDriver.clearPendingDispatches();
        mDispatch = std::move(staged);
        publishDispatch(true);
        std::unique_lock lock(mMutex);
        mReplayHasServerResourcePacks          = hasServerPacks;
        mLoadedWithServerResourcePacksDisabled = hasServerPacks && disablePacks;
        mActiveSeekTarget                      = -1;
        mClientTickSeekWindowEntered           = false;
        mClientTickBulkCatchUpActive           = false;
        mClientTickWorldReadyNotified          = false;
        mSnapshotPrimed                        = false;
        mExportForceSnapshot                   = false;
        queueArchiveSeekLocked(clampedTick, mClock.isPaused(), false);
        mClock.setTotalTicks(totalTicks);
        mClientTickClock.resetAccumulator();
        mRecordedGameVersion = mDispatch->meta().gameVersion.empty() ? runtimeGameVer : mDispatch->meta().gameVersion;
        mCompatibilityReport = mPublishedSnapshot->compatibilityReport;
        auto const seed      = computeSafeSpawnAndInitialCamera(mPublishedSnapshot->initialCameraPose);
        mCamera.seedFreeCamera(seed.camX, seed.camY, seed.camZ, seed.camYaw, seed.camPitch, seed.camFov);

        syncAtomicsLocked();
        lock.unlock();
        notifyPendingSeekOwned();
        return true;
    }

    if (!legacyLoader || !isLegacyReplayArchive(targetPath)) {
        return false;
    }

    LegacyReplayData reloaded;
    std::string      err;
    if (!legacyLoader(targetPath, reloaded, err, runtimeGameVer, runtimeProtoVer)) {
        log::warn(
            mHost.context(),
            std::format(
                "Replayer: reload failed for {}: {}",
                util::pathToUtf8(targetPath),
                err.empty() ? "unknown error" : err
            )
        );
        return false;
    }

    mLastLifecycleTick = std::chrono::steady_clock::now();
    std::lock_guard lock(mMutex);
    invalidatePreviewLocked(mObserverRenderSnapshot, mPendingObserverPark);
    mLegacyData          = std::move(reloaded);
    mHasLegacyData       = true;
    int const totalTicks = std::max(0, mLegacyData.totalTicks);
    int const clamped    = std::clamp(restoreTick, 0, std::max(0, totalTicks));
    mPendingSeekTick     = clamped;
    mSeekPending.store(true, std::memory_order_release);
    mClock.setTotalTicks(totalTicks);
    mClientTickClock.resetAccumulator();
    mRecordedGameVersion = mLegacyData.gameVersion.empty() ? runtimeGameVer : mLegacyData.gameVersion;
    mCompatibilityReport = mLegacyData.compatibility;

    syncAtomicsLocked();
    return true;
}

void Replayer::queueArchiveSeekLocked(int tick, bool pauseOnLanding, bool exportSeek) {
    invalidatePreviewLocked(mObserverRenderSnapshot, mPendingObserverPark);
    mPendingSeekTick       = tick;
    mPendingPauseOnLanding = pauseOnLanding;
    mPendingExportSeek     = exportSeek;
    ++mPendingSeekSeq;
    mSeekPending.store(true, std::memory_order_release);
}

void Replayer::notifyPendingSeekOwned() {
    std::unique_lock lock(mMutex);
    if (!mPendingSeekTick || !mPublishedSnapshot->isOpen || mPendingSeekSeq == mLastNotifiedSeekSeq) return;
    mLastNotifiedSeekSeq     = mPendingSeekSeq;
    int const  target        = *mPendingSeekTick;
    bool const exportSeek    = mPendingExportSeek;
    bool const forceSnapshot = mExportForceSnapshot;
    lock.unlock();
    mDriver.onSeekRequested(target, exportSeek, forceSnapshot);
}

void Replayer::queueExportSeekLocked(int tick, bool forceSnapshot) {
    mLifecycleResetRequested.store(true, std::memory_order_relaxed);
    int const maxTick = std::max(0, mClock.totalTicks());
    int const clamped = std::clamp(tick, 0, maxTick);
    // Sticky until the seek is consumed: a preview seek queued afterwards must not rebuild a snapshot.
    if (forceSnapshot && mPublishedSnapshot->isOpen) mExportForceSnapshot = true;
    queueArchiveSeekLocked(clamped, true, true);
    syncAtomicsLocked();
}

MutationGateStatus Replayer::gateSnapshotMutation(std::string_view failure) {
    auto const gate = mDriver.prepareMutationForSnapshot();
    if (gate == MutationGateStatus::Failed) failReplaySession(failure);
    return gate;
}

MutationGateStatus Replayer::gatePendingChunkBoundarySnapshot() {
    {
        std::lock_guard lock(mMutex);
        if (mPendingSeekTick.has_value() || !mDispatch || !mDispatch->hasPendingChunkBoundary()
            || !mDispatch->nextChunkForcesSnapshot()) {
            return MutationGateStatus::Ready;
        }
    }
    return gateSnapshotMutation("Driver failed to prepare mutation for chunk boundary snapshot");
}

uint64_t Replayer::seekFinishCount() const noexcept { return mSeekFinishCount.load(std::memory_order_acquire); }

ObserverRenderSnapshot Replayer::observerRenderSnapshot() const {
    std::lock_guard lock(mMutex);
    return mObserverRenderSnapshot;
}

bool Replayer::checkWorldLifecycleOwned(ReplayWorldState const& ws) {
    if (ws.dimensionTransitionPending) mLastLifecycleTick = std::chrono::steady_clock::now();
    bool const activeBeforeCheck = mActive.load(std::memory_order_acquire);
    bool const liveSession       = mLiveSessionAtomic.load(std::memory_order_acquire);

    if (mLiveWorldExitPending.exchange(false, std::memory_order_acq_rel) && activeBeforeCheck && liveSession) {
        stopOwned();
        return false;
    }
    if (activeBeforeCheck && !liveSession) {
        bool worldDroppedToIdle = false;
        bool firstFailure       = false;
        bool cancelExportSeek   = false;
        {
            std::lock_guard lock(mMutex);
            if (ws.failed) {
                mObserverRenderSnapshot       = {};
                mObserverRenderPoseGeneration = 0;
                bool const alreadyHandled = mWorldFailureHandled;
                if (mExport.phase() != ReplayExportTimelinePhase::Inactive) {
                    cancelExportSeek = !alreadyHandled;
                    mExportFailed    = true;
                    mPendingSeekTick.reset();
                    mActiveSeekTarget = -1;
                    mSeekPending.store(false, std::memory_order_release);
                    syncAtomicsLocked();
                } else {
                    clearSessionStateLocked();
                    mWorldFailureHandled = alreadyHandled;
                    worldDroppedToIdle   = true;
                }
                firstFailure = !std::exchange(mWorldFailureHandled, true);
            } else if (ws.active || ws.transitioning || ws.joined || ws.ready) {
                mSawWorldActive = true;
            } else if (mSawWorldActive) {
                cancelExportSeek = mExport.phase() != ReplayExportTimelinePhase::Inactive;
                clearSessionStateLocked();
                worldDroppedToIdle = true;
            }
        }
        if (cancelExportSeek) {
            mDriver.cancelSeekDrain();
            restorePresentationOwned();
        }
        if (worldDroppedToIdle) {
            mPreExportPresentation.reset();
            mDispatch->close();
            publishDispatch();
            audio::external::stopPreview();
            (void)audio::preview::reset();
            clearCameraOverrideOwned({.teardownOrReset = true});
            mDriver.setThirdPerson(false);
            mDriver.setSimulationPaused(false);
            mDriver.setSimulationTimeScale(1.0f);
            mDriver.setHudHidden(false);
        }
        if (firstFailure) mDriver.onSessionFailure("Replay world failed");
        if (ws.failed || worldDroppedToIdle) {
            publishCameraFeedback(mDriver, CameraMode::Interpolated, false, {});
            return false;
        }
    }
    return true;
}

void Replayer::onClientUpdate(game::ClientUpdateSample const&) {
    std::lock_guard owner(mArchiveOwnerMutex);
    if (mShuttingDown) return;
    // Launch, dimension polling and teardown must run even when there is no client tick.
    auto const now     = std::chrono::steady_clock::now();
    auto const elapsed = std::chrono::duration<float>(now - std::exchange(mLastLifecycleTick, now)).count();
    // A seek starts a new settlement window. Discard excess stall time rather than carrying it forward.
    bool const reset = mLifecycleResetRequested.exchange(false, std::memory_order_relaxed);
    mDriver.tickWorldLifecycle(reset ? 0.0f : std::clamp(elapsed, 0.0f, 0.25f));
    if (mActive.load(std::memory_order_acquire)) {
        bool  isPacketReplay = false;
        float speed          = 1.0f;
        {
            std::lock_guard lock(mMutex);
            isPacketReplay = mPublishedSnapshot->isOpen;
            speed          = mClock.playbackSpeed();
        }
        float const targetScale = isPacketReplay ? 1.0f : speed;
        if (mDriver.sync().simulationMode().timeScale != targetScale) {
            mDriver.setSimulationTimeScale(targetScale);
        }
        bool notify = false;
        if (mDriver.sync().simulationMode().timeScale == targetScale) {
            std::lock_guard lock(mMutex);
            if (mClock.playbackSpeed() == speed && mNotifiedTimeScale != speed) {
                mNotifiedTimeScale = speed;
                notify             = true;
            }
        }
        if (notify) {
            mDriver.onPlaybackSpeedChanged(speed);
        }
    }
    if (mDriver.sync().hasPendingReload()) {
        auto const session = mHost.clientSession().sessionState();
        PendingReloadInputs const menu{
            .showingBlockingScreen = session.loadingScreenVisible,
            .onStartMenu           = session.onStartMenu,
            .startMenuOnStack      = session.startMenuOnStack,
            .scheduledPopCount     = session.scheduledPopCount,
            .screenModelReady      = session.screenModelReady,
        };
        PendingReloadAction action{};
        if (auto reload = mDriver.sync().takePendingReload(menu, &action)) {
            if (startOwned(reload->filePath)) {
                std::lock_guard lock(mMutex);
                int const       restore = std::clamp(reload->restoreTick, 0, std::max(0, mClock.totalTicks()));
                queueArchiveSeekLocked(restore, true, false);
            } else {
                log::error(mHost.context(), "Failed to restart replay after world cleanup");
            }
        } else if (action == PendingReloadAction::PopToStartMenu && playback::core::replay::isReturnToStartPoppableScreen(session.screenName)) {
            std::string_view const expected[]{session.screenName};
            (void)mHost.clientSession().popTopScreenIfExpected(expected);
        }
    }
    (void)checkWorldLifecycleOwned(mDriver.worldState());
}

void Replayer::evaluateCameraPresentation() {
    std::lock_guard owner(mArchiveOwnerMutex);
    evaluateCameraPresentationOwned();
}

void Replayer::noteUserCameraTakeover() noexcept {
    std::lock_guard lock(mMutex);
    if (mClock.isPaused() && !mCamera.hasActiveOverride()) return;
    mUserCameraTakeoverPending.store(true);
}

game::ClearCameraMode Replayer::takeCameraClearModeLocked(CameraClearContext context) noexcept {
    context.userTakeoverActive = mUserCameraTakeoverPending.exchange(false) || context.userTakeoverActive;
    return mCamera.mergedClearMode(resolveCameraClearMode(context));
}

void Replayer::clearCameraOverrideOwned(CameraClearContext context) {
    game::ClearCameraMode mode;
    {
        std::lock_guard lock(mMutex);
        mode = takeCameraClearModeLocked(context);
    }
    bool const cleared = mDriver.clearCameraOverride(mode);
    std::lock_guard lock(mMutex);
    if (cleared) {
        mCamera.confirmOverrideCleared();
        mPendingObserverPark.reset();
    } else {
        mCamera.notifyOverrideClearFailed(mode);
    }
}

void Replayer::evaluateCameraPresentationOwned() {
    auto const world = mDriver.worldState();
    auto const session             = mHost.clientSession().sessionState();
    bool const sessionNonSpectator = playback::core::replay::isNonSpectatorInteractiveSession(
        session, mDriver.sync().simulationMode()
    );
    if (!mActive.load(std::memory_order_acquire) || !world.ready || world.dimensionTransitionPending) {
        bool const waiting = mDriver.isWaitingForScreenClose();
        bool       clear   = false;
        {
            std::lock_guard lock(mMutex);
            mObserverRenderSnapshot                       = {};
            mObserverRenderPoseGeneration                 = 0;
            mObserverRenderSnapshot.waitingForScreenClose = waiting;
            clear = mCamera
                        .evaluateFrame(
                            false,
                            false,
                            std::nullopt,
                            std::nullopt,
                            {},
                            {},
                            {},
                            {},
                            std::nullopt,
                            {.nonSpectator = sessionNonSpectator}
                        )
                        .clearOverride;
        }
        if (clear) {
            clearCameraOverrideOwned({.teardownOrReset = true});
            mDriver.setThirdPerson(false);
        }
        return;
    }
    auto const             livePose     = capturedView(mDriver);
    bool                   exportActive = false;
    bool                   nonSpectator = false;
    bool                   paused       = false;
    ObserverRenderSnapshot render;
    render.bindingRevision       = entityBindingRevision();
    render.waitingForScreenClose = mDriver.isWaitingForScreenClose();
    ReplayCameraController::FrameCameraOutput camOut{};
    CameraMode                                effectiveMode = CameraMode::Interpolated;
    AudioListenerSample                       listener{livePose.x, livePose.y, livePose.z, livePose.valid};
    {
        std::unique_lock lock(mMutex);
        auto const       partial       = previewPartialTick();
        auto const       camSampleTime = ReplayPlaybackClock::cameraSample(mPreviewPlayheadTick, partial);
        auto const       entityTime    = ReplayPlaybackClock::entitySample(mClock.appliedTick(), partial);
        auto             resolveFollow = [&](std::string const& choice) {
            // Only the owned dispatch knows whether the empty recorder choice is bound.
            if (mPublishedSnapshot->isOpen) render.effectiveSubjectId = mDispatch->resolveSubjectRawId(choice);
            if (!render.effectiveSubjectId && !choice.empty()) {
                // Keep archive ownership, but release session state before taking the streamer's roster lock.
                lock.unlock();
                render.effectiveSubjectId = mDriver.streamer().resolveSubjectRawId(choice);
                lock.lock();
            }
            render.followingRecorder = choice.empty() || render.effectiveSubjectId == protocol::kRecordedPlayerUniqueId;
            if (entityTime) render.eyeAnchor = sampleEntityAnchorLocked(*entityTime, choice);
        };
        uint64_t snapshotPoseGeneration = 0;
        exportActive = mExport.phase() != ReplayExportTimelinePhase::Inactive;
        nonSpectator = !exportActive && sessionNonSpectator;
        if (exportActive) {
            effectiveMode          = mExport.shotMode();
            render.evaluatedCamera = mExport.cameraViewpoint();
            if (effectiveMode != CameraMode::Interpolated) {
                resolveFollow(mExport.shotSubject().value_or(mCamera.effectiveSubjectChoice()));
            }
            if (auto const& pose = mExport.cameraViewpoint()) {
                listener = {pose->x, pose->y, pose->z, true};
            }
        } else {
            if (isSeekPending()) return;
            auto const generation = keyframe::previewPoseGeneration();
            snapshotPoseGeneration = generation;
            ReplayCameraController::PreSampledPreview preSampledPreview{};
            std::string                               previewSubject;
            auto                                      controlPose         = livePose;
            bool                                      observerSyncPending = false;
            bool                                      previewShot         = false;
            bool                                      manualFollow        = false;
            if (!nonSpectator) {
                if (mCamera.wantsPreviewTimelineSample() && camSampleTime.has_value()) {
                    lock.unlock();
                    if (auto const timeline = keyframe::currentCameraTimeline(keyframe::CameraTimelineSource::Preview)) {
                        if (auto const shot = timeline->shotAt(camSampleTime->floorTick())) {
                            effectiveMode  = shot.mode;
                            previewSubject = shot.subject;
                            if (shot.isEvaluatorDriven()) {
                                preSampledPreview.sampled = true;
                                if (auto const eval = timeline->sample(*camSampleTime)) {
                                    preSampledPreview.state = eval->state;
                                }
                            }
                        }
                    }
                    lock.lock();
                }

                previewShot = preSampledPreview.state.has_value() || effectiveMode != CameraMode::Interpolated;
                bool const holdingPausedFirstPerson = mClock.isPaused() && mCamera.timelinePreviewActive()
                                                   && mObserverRenderSnapshot.followViewActive
                                                   && !mObserverRenderSnapshot.thirdPerson;
                if (mFullscreenNativeControl && mObserverRenderSnapshot.evaluatedCamera && mClock.isPaused()
                    && (previewShot || holdingPausedFirstPerson)) {
                    // The rendered camera still reflects our override. Only acknowledge a park
                    // from the player after both the local move and any server move have settled.
                    lock.unlock();
                    observerSyncPending = mDriver.observerPending();
                    controlPose         = mDriver.readLivePose();
                    lock.lock();
                    if (mPendingObserverPark || observerSyncPending) {
                        controlPose.hasPosition = controlPose.hasRotation = false;
                    }
                }
                manualFollow = mCamera.isFollowingRecordedPlayer();
                auto const effectiveChoice =
                    manualFollow ? mCamera.effectiveSubjectChoice() : std::move(previewSubject);
                if (manualFollow) {
                    auto const policy = playback::core::replay::evaluateFollowSubjectPolicy(
                        manualFollow,
                        mCamera.isFollowThirdPerson()
                    );
                    effectiveMode = policy.thirdPerson ? CameraMode::ThirdPerson : CameraMode::FirstPerson;
                } else if (!mCamera.wantsPreviewTimelineSample()) {
                    effectiveMode = CameraMode::Interpolated;
                }
                if (effectiveMode != CameraMode::Interpolated) {
                    resolveFollow(effectiveChoice);
                }

                // Sampling and reading the observer release the lock. A seek can supersede this frame.
                if (generation != keyframe::previewPoseGeneration()) return;
            }
            bool const wasPreviewing = keyframe::wasPreviewCameraApplied();
            camOut = mCamera.evaluateFrame(
                true,
                mLiveSession,
                camSampleTime,
                render.eyeAnchor,
                [this, &render](ReplaySampleTime const& time, std::string const& choice) {
                    render.eyeAnchor = sampleEntityAnchorLocked(time, choice);
                    return render.eyeAnchor;
                },
                controlPose,
                preSampledPreview,
                [this, &lock](auto const& anchor, auto const& target) {
                    lock.unlock();
                    auto const clipped = mDriver.clipCameraRay(anchor, target);
                    lock.lock();
                    return clipped;
                },
                render.effectiveSubjectId,
                {.isPaused            = mClock.isPaused(),
                 .seekFinishCount     = seekFinishCount(),
                 .observerSyncPending = observerSyncPending,
                 .nonSpectator        = nonSpectator}
            );
            if (generation != keyframe::previewPoseGeneration()) {
                if (camOut.clearOverride) {
                    auto const mode = takeCameraClearModeLocked({.userTakeoverActive = camOut.preserveLiveUserInput});
                    mCamera.notifyOverrideClearFailed(mode);
                }
                keyframe::setPreviewCameraApplied(false);
                return;
            }
            if (nonSpectator) {
                effectiveMode = CameraMode::Interpolated;
                render.effectiveSubjectId.reset();
                render.eyeAnchor.reset();
                render.followingRecorder = false;
                render.evaluatedCamera.reset();
                render.parkPending = false;
                mPendingObserverPark.reset();
            } else {
                bool const pausedNative = !manualFollow && mFullscreenNativeControl && mClock.isPaused();
                auto const& parked = mObserverRenderSnapshot;
                bool const isPersonMode      = effectiveMode == CameraMode::FirstPerson
                                            || effectiveMode == CameraMode::ThirdPerson;
                bool       isThirdPersonMode = effectiveMode == CameraMode::ThirdPerson;
                bool const atPersonShot      = pausedNative && !camOut.clearOverride && isPersonMode
                    && ((camOut.applyOverride && mCamera.timelinePreviewActive())
                        || (parked.followViewActive && parked.thirdPerson == isThirdPersonMode
                            && parked.evaluatedCamera && stillAtParkedEye(controlPose, *parked.evaluatedCamera)));
                bool const holdPausedFirstPerson = pausedNative && !camOut.clearOverride && camOut.applyOverride
                                                && mCamera.timelinePreviewActive() && parked.followViewActive
                                                && !parked.thirdPerson && !camOut.thirdPersonValue
                                                && (!isPersonMode || isThirdPersonMode);
                if (holdPausedFirstPerson) {
                    effectiveMode             = CameraMode::FirstPerson;
                    isThirdPersonMode         = false;
                    render.thirdPerson        = false;
                    render.effectiveSubjectId = parked.effectiveSubjectId;
                    render.followingRecorder  = parked.followingRecorder;
                    render.evaluatedCamera    = parked.evaluatedCamera;
                } else if (atPersonShot) {
                    // Clearing the override hands input back to the user. Keep the eye position fixed
                    // for subsequent movement checks, including when only the view direction changes.
                    if (!camOut.applyOverride) render.evaluatedCamera = parked.evaluatedCamera;
                    if (!render.effectiveSubjectId && parked.followViewActive
                        && parked.thirdPerson == isThirdPersonMode) {
                        render.effectiveSubjectId = parked.effectiveSubjectId;
                        render.followingRecorder  = parked.followingRecorder;
                    }
                } else if (pausedNative) {
                    effectiveMode = CameraMode::Interpolated;
                    render.effectiveSubjectId.reset();
                    render.eyeAnchor.reset();
                    render.followingRecorder = false;
                }
                if (camOut.applyOverride) {
                    listener               = {camOut.x, camOut.y, camOut.z, true};
                    render.evaluatedCamera = mCamera.captureClientCamera(std::nullopt, {}).toRenderState();
                }
                bool const heldPersonView = atPersonShot || holdPausedFirstPerson;
                bool const personViewChanged =
                    !parked.followViewActive || parked.thirdPerson != isThirdPersonMode
                    || render.evaluatedCamera != parked.evaluatedCamera;
                if (!pausedNative) {
                    mPendingObserverPark.reset();
                } else if (previewShot && camOut.applyOverride
                           && (heldPersonView ? personViewChanged
                                              : (wasPreviewing || render.evaluatedCamera != parked.evaluatedCamera))) {
                    mPendingObserverPark = render.evaluatedCamera;
                }
                if (!camOut.clearOverride && mPendingObserverPark
                    && (effectiveMode == CameraMode::Interpolated || heldPersonView)) {
                    render.parkPending     = true;
                    render.evaluatedCamera = mPendingObserverPark;
                }
            }
        }
        render.followViewActive = !nonSpectator && effectiveMode != CameraMode::Interpolated;
        render.thirdPerson      = !nonSpectator
                               && playback::core::replay::evaluateCameraModeSubjectPolicy(effectiveMode).thirdPerson;
        paused                        = mClock.isPaused();
        mObserverRenderSnapshot       = render;
        mObserverRenderPoseGeneration = snapshotPoseGeneration;
    }
    publishCameraFeedback(mDriver, effectiveMode, render.followingRecorder, listener);
    // The offline sample owns the whole presentation. A client tick must not replace just its subject.
    if (exportActive) return;
    bool const targetThirdPerson = render.followViewActive ? render.thirdPerson : camOut.thirdPersonValue;
    auto const activeGuard =
        mLiveSessionAtomic.load(std::memory_order_acquire) ? session.guard : mDriver.sync().activeGuard();
    auto const resolvedSubjectId = (render.followViewActive && render.followingRecorder && !render.effectiveSubjectId)
                                     ? std::optional<int64_t>{protocol::kRecordedPlayerUniqueId}
                                     : render.effectiveSubjectId;
    uint64_t const bindingRevision = entityBindingRevision();
    bool const     needRoster =
        render.followViewActive && resolvedSubjectId && *resolvedSubjectId != protocol::kRecordedPlayerUniqueId;
    auto const roster = needRoster ? std::optional<ReplayEntityRoster>{mDriver.streamer().roster()} : std::nullopt;
    uint64_t const runtimeId = !render.followViewActive || !resolvedSubjectId               ? 0
                             : *resolvedSubjectId == protocol::kRecordedPlayerUniqueId
                                 ? protocol::kRecordedPlayerRuntimeId
                                 : roster->resolveRuntimeId(*resolvedSubjectId).value_or(0);
    DegradedFollowKey const followKey{
        .sessionId         = activeGuard.sessionId,
        .dimensionId       = activeGuard.dimensionId,
        .bindingRevision   = bindingRevision,
        .subjectId         = render.effectiveSubjectId,
        .runtimeId         = runtimeId,
        .followActive      = render.followViewActive,
        .followingRecorder = render.followingRecorder,
        .thirdPerson       = render.thirdPerson,
        .paused            = paused,
        .seekFinishCount   = seekFinishCount(),
    };
    auto const now          = std::chrono::steady_clock::now();
    auto const beforeFollow = mDriver.presentation();
    bool       skipFollow   = false;
    bool       retryDue     = false;
    if (render.followViewActive && beforeFollow.observer.followActive && !beforeFollow.observer.mirrorSkin
        && !beforeFollow.observer.mirrorHud && beforeFollow.camera.thirdPerson == render.thirdPerson
        && beforeFollow.observer.subjectActorId == resolvedSubjectId
        && beforeFollow.observer.followingRecorder == render.followingRecorder) {
        std::lock_guard lock(mMutex);
        auto const      decision = mDegradedFollowRetry.evaluate(followKey, now);
        skipFollow               = decision.skip;
        retryDue                 = decision.retryDue;
    }
    if (!skipFollow) {
        mDriver.syncNativeFollowPresentation(
            render.effectiveSubjectId,
            render.followViewActive,
            render.followingRecorder,
            render.thirdPerson
        );
        auto const afterFollow   = mDriver.presentation();
        bool const checkDegraded = render.followViewActive && !render.thirdPerson
                                && afterFollow.observer.followActive && !afterFollow.observer.mirrorSkin
                                && !afterFollow.observer.mirrorHud
                                && afterFollow.observer.subjectActorId == resolvedSubjectId
                                && afterFollow.observer.followingRecorder == render.followingRecorder
                                && mHost.clientSession().capabilityBits().has(game::CapBit::ObserverSkinHud);
        bool const degraded =
            checkDegraded
            && (render.followingRecorder
                || (resolvedSubjectId
                    && isPlayerSubject(classifyCameraSubject(
                        resolvedSubjectId, roster ? roster->isKnownPlayer(*resolvedSubjectId) : false
                    ))));
        std::lock_guard lock(mMutex);
        mDegradedFollowRetry.recordOutcome(followKey, degraded, retryDue, now);
    }
    if (camOut.clearOverride) clearCameraOverrideOwned({.userTakeoverActive = camOut.preserveLiveUserInput});
    // Evaluator-driven orbits already include the pullback, but still need third-person visibility and hands.
    if (camOut.setThirdPerson && mDriver.presentation().camera.thirdPerson != targetThirdPerson)
        mDriver.setThirdPerson(targetThirdPerson);
    if (!nonSpectator && !camOut.clearOverride && !render.waitingForScreenClose
        && (render.parkPending || camOut.applyOverride) && render.evaluatedCamera) {
        // The override can be committed even if the subsequent observer move fails.
        bool       overrideCommitted = false;
        bool const takeoverPending   = mUserCameraTakeoverPending.load(std::memory_order_acquire);
        bool const synced            = mDriver.setObserverPose(
            *render.evaluatedCamera,
            render.parkPending || takeoverPending,
            &overrideCommitted
        );
        if (overrideCommitted) mUserCameraTakeoverPending.store(false, std::memory_order_release);
        if (synced && render.parkPending) {
            std::lock_guard lock(mMutex);
            if (mPendingObserverPark == render.evaluatedCamera) mPendingObserverPark.reset();
        }
    }
}

void Replayer::setFullscreenNativeControl(bool enabled, bool suppressTimelinePreview) noexcept {
    bool changed        = false;
    bool active         = false;
    bool isPacketReplay = false;
    bool paused         = false;
    {
        std::lock_guard lock(mMutex);
        changed                  = (mFullscreenNativeControl != enabled);
        mFullscreenNativeControl = enabled;
        mCamera.setFullscreenNativeControl(enabled, suppressTimelinePreview);
        active         = mActive.load(std::memory_order_acquire);
        isPacketReplay = mPublishedSnapshot->isOpen;
        paused         = mClock.isPaused();
    }
    if (changed && active && !isPacketReplay) {
        mDriver.setSimulationPaused(enabled ? false : paused);
    }
}

bool Replayer::isReplayWorldTransitioning() const noexcept { return mDriver.worldState().transitioning; }

bool Replayer::isWaitingForScreenClose() const noexcept { return mDriver.isWaitingForScreenClose(); }

bool Replayer::isSeekDrainPending() const noexcept { return mDriver.isSeekDrainPending(); }

std::string Replayer::replayWorldStatusBanner() const { return mDriver.worldState().statusBanner; }

std::vector<WorldEntitySnapshot> Replayer::snapshotReplayWorldEntities() const {
    std::lock_guard lock(mMutex);
    if (mPublishedSnapshot->isOpen) {
        auto       entities = mPublishedSnapshot->worldEntities;
        auto const cam      = mCamera.freeCamera();
        for (auto& ent : entities) {
            float const dx   = cam.x - ent.x;
            float const dy   = cam.y - ent.y;
            float const dz   = cam.z - ent.z;
            float const dist = std::sqrt(dx * dx + dy * dy + dz * dz);
            ent.distance     = std::isfinite(dist) ? dist : 0.0f;
        }
        return entities;
    }
    return mCachedLiveEntities;
}

ReplayExportTimelinePhase Replayer::exportPhase() const noexcept {
    std::lock_guard lock(mMutex);
    return mExport.phase();
}

bool Replayer::isExportSeekRequested() const noexcept {
    std::lock_guard lock(mMutex);
    return mExport.seekRequested();
}

int Replayer::activeSeekTarget() const noexcept {
    std::lock_guard lock(mMutex);
    return mActiveSeekTarget;
}

int Replayer::currentChunkIndex() const noexcept {
    std::lock_guard lock(mMutex);
    return mPublishedSnapshot->currentChunkIndex;
}

bool Replayer::hasPendingChunkBoundary() const noexcept {
    std::lock_guard lock(mMutex);
    return mPublishedSnapshot->hasPendingChunkBoundary;
}

bool Replayer::hasDeferredSnapshot() const noexcept {
    std::lock_guard lock(mMutex);
    return mPublishedSnapshot->hasDeferredSnapshot;
}

bool Replayer::isActive() const noexcept { return mActive.load(std::memory_order_acquire); }

bool Replayer::isLiveSession() const noexcept { return mLiveSessionAtomic.load(std::memory_order_acquire); }

bool Replayer::hasJoinedReplayWorld() const noexcept {
    if (!mActive.load(std::memory_order_acquire)) {
        return false;
    }
    if (mLiveSessionAtomic.load(std::memory_order_acquire)) {
        return true;
    }
    auto const ws = mDriver.worldState();
    return ws.joined || ws.ready;
}

bool Replayer::isReplayWorldReady() const {
    if (!mActive.load(std::memory_order_acquire)) {
        return false;
    }
    if (mLiveSessionAtomic.load(std::memory_order_acquire)) {
        return true;
    }
    return mDriver.worldState().ready;
}

bool Replayer::hasPendingReload() const noexcept { return mDriver.sync().hasPendingReload(); }

std::filesystem::path Replayer::getReplayFilePath() const {
    std::lock_guard lock(mMutex);
    return mReplayFilePath;
}

std::string Replayer::recordedGameVersion() const {
    std::lock_guard lock(mMutex);
    if (!mRecordedGameVersion.empty()) {
        return mRecordedGameVersion;
    }
    return mHost.system().gameVersion();
}

format::ReplayCompatibilityReport Replayer::compatibilityReport() const {
    format::ReplayCompatibilityReport report;
    {
        std::lock_guard lock(mMutex);
        report = mPublishedSnapshot->isOpen ? mPublishedSnapshot->compatibilityReport : mCompatibilityReport;
    }
    mDriver.mergeCompatibilityStats(report);
    return report;
}

bool Replayer::isPaused() const {
    std::lock_guard lock(mMutex);
    return mClock.isPaused();
}

std::optional<keyframe::CameraRenderState> Replayer::parkPausedPreviewLocked() {
    if (isSeekPending() || mExport.phase() != ReplayExportTimelinePhase::Inactive || !mFullscreenNativeControl
        || !mCamera.wantsPreviewTimelineSample()) return {};
    auto const poseGenBefore = keyframe::previewPoseGeneration();
    bool const applied       = keyframe::wasPreviewCameraApplied();
    bool const hasTimeline   = keyframe::hasCameraTimeline(keyframe::CameraTimelineSource::Preview);
    bool const freshBefore   = mObserverRenderPoseGeneration != 0 && mObserverRenderPoseGeneration == poseGenBefore;
    bool const fallback      = !applied && mCamera.timelinePreviewActive() && freshBefore && hasTimeline
                            && mObserverRenderSnapshot.evaluatedCamera.has_value();
    if (!applied && !fallback) return {};
    auto       displayed    = keyframe::takeLastPreviewPose();
    auto const poseGenAfter = keyframe::previewPoseGeneration();
    if (poseGenAfter != poseGenBefore) return {};
    bool const hasFreshTimeline = keyframe::hasCameraTimeline(keyframe::CameraTimelineSource::Preview);
    if (!displayed && freshBefore && hasFreshTimeline) displayed = mObserverRenderSnapshot.evaluatedCamera;
    if (displayed) {
        mCamera.parkPlayingPreviewAt(*displayed);
        mPendingObserverPark                    = displayed;
        mObserverRenderSnapshot.evaluatedCamera = displayed;
        mObserverRenderSnapshot.parkPending     = true;
        mObserverRenderPoseGeneration           = poseGenAfter;
    } else if (applied && freshBefore && hasFreshTimeline) {
        mCamera.parkPlayingPreviewOnPause();
    }
    return displayed;
}

void Replayer::presentPausedPreview(keyframe::CameraRenderState const& p, float frozenPartial) {
    // Publish the frame before freezing the level. The next owned tick moves the observer.
    auto const guard = mLiveSessionAtomic.load(std::memory_order_acquire) ? mHost.clientSession().sessionState().guard
                                                                          : mDriver.sync().activeGuard();
    auto const status = present(guard, mDriver.pausedPreviewPresentation(p, frozenPartial));
    if (auto error = game::errorOf(status)) log::warn(mHost.context(), "Failed to publish paused camera: {}", error->reason);
}

bool Replayer::setPaused(bool paused) {
    std::optional<keyframe::CameraRenderState> displayed;
    float               frozenPartial    = 0.0f;
    std::optional<bool> pauseNotify;
    bool                isPacketReplay   = false;
    bool                fullscreenNative = false;
    bool                changed          = false;
    bool                evaluateOnResume = false;
    {
        std::lock_guard lock(mMutex);
        if (mExport.phase() == ReplayExportTimelinePhase::Inactive) {
            if (mPendingSeekTick) mPendingPauseOnLanding = paused;
            if (mActiveSeekTarget >= 0 || mSeekPending.load(std::memory_order_relaxed)) {
                mActivePauseOnLanding = paused;
            }
        }
        changed = (mClock.isPaused() != paused);
        mClock.setPaused(paused);
        pauseNotify = takePauseNotificationLocked();
        if (changed) {
            auto const now = std::chrono::steady_clock::now();
            if (paused) {
                mClientTickClock.pause(now);
                frozenPartial = mClientTickClock.previewPartialTick(now);
                displayed = parkPausedPreviewLocked();
            } else {
                mPendingObserverPark.reset();
                mClientTickClock.resume(now);
                evaluateOnResume = mActive.load(std::memory_order_acquire)
                                && mExport.phase() == ReplayExportTimelinePhase::Inactive
                                && mActiveSeekTarget < 0 && !mPendingSeekTick
                                && !mSeekPending.load(std::memory_order_relaxed)
                                && mCamera.wantsPreviewTimelineSample()
                                && keyframe::hasCameraTimeline(keyframe::CameraTimelineSource::Preview);
            }
        }
        isPacketReplay   = mPublishedSnapshot->isOpen;
        fullscreenNative = mFullscreenNativeControl;
    }
    if (displayed) presentPausedPreview(*displayed, frozenPartial);
    if (changed) {
        mDriver.setSimulationPaused((isPacketReplay || fullscreenNative) ? false : paused);
    }
    if (pauseNotify) mDriver.onPausedChanged(*pauseNotify);
    if (evaluateOnResume) {
        // Same lock order as onTick/onClientUpdate: acquire archive owner before mMutex.
        std::lock_guard owner(mArchiveOwnerMutex);
        bool            shouldEvaluate = false;
        if (!mShuttingDown && mActive.load(std::memory_order_acquire)) {
            std::lock_guard lock(mMutex);
            shouldEvaluate = !mClock.isPaused() && mExport.phase() == ReplayExportTimelinePhase::Inactive
                          && mActiveSeekTarget < 0 && !mPendingSeekTick
                          && !mSeekPending.load(std::memory_order_relaxed)
                          && mCamera.wantsPreviewTimelineSample()
                          && keyframe::hasCameraTimeline(keyframe::CameraTimelineSource::Preview);
        }
        if (shouldEvaluate) {
            auto const world = mDriver.worldState();
            if (world.ready && !world.dimensionTransitionPending) {
                evaluateCameraPresentationOwned();
            }
        }
    }
    return true;
}

int Replayer::getCurrentTick() const { return mPreviewPlayheadTickAtomic.load(std::memory_order_acquire); }

int Replayer::appliedTick() const noexcept { return mAppliedTickAtomic.load(std::memory_order_acquire); }

int Replayer::getTotalTicks() const {
    std::lock_guard lock(mMutex);
    return mClock.totalTicks();
}

float Replayer::previewPartialTick() const noexcept {
    return mClientTickClock.previewPartialTick(std::chrono::steady_clock::now());
}

LiveRenderClockState Replayer::liveRenderClock() const noexcept {
    LiveRenderClockState clock;
    clock.playheadTick      = mPreviewPlayheadTickAtomic.load(std::memory_order_acquire);
    clock.totalTicks        = mTotalTicksAtomic.load(std::memory_order_acquire);
    clock.appliedTick       = appliedTick();
    clock.freezeTrackActive = mPreviewFreeze.load(std::memory_order_acquire) != PreviewFreeze::None;
    clock.effectiveSpeed    = mClientTickClock.effectiveSpeed();
    clock.seekPending       = isSeekPending();
    auto const progress     = mClientTickClock.previewProgress(std::chrono::steady_clock::now());
    if (std::isfinite(progress.partial) && progress.partial >= 0.0f) clock.previewPartial = progress.partial;
    if (std::isfinite(progress.cameraOffset) && progress.cameraOffset >= 0.0f)
        clock.cameraOffset = progress.cameraOffset;
    return clock;
}

bool Replayer::isSeekPending() const noexcept { return mSeekPending.load(std::memory_order_acquire); }

void Replayer::requestSeek(int tick) {
    std::optional<bool> pauseNotify;
    {
        std::lock_guard lock(mMutex);
        int const       maxTick = std::max(0, mClock.totalTicks());
        int const       clamped = std::clamp(tick, 0, maxTick);

        mLifecycleResetRequested.store(true, std::memory_order_relaxed);
        queueArchiveSeekLocked(clamped, true, false);
        if (!mPublishedSnapshot->isOpen) {
            mClientTickClock.resetAccumulator();
            mClientTickClock.freezePartial(0.0f);
            mClock.setPaused(true);
            pauseNotify = takePauseNotificationLocked();
        }
        syncAtomicsLocked();
    }
    if (pauseNotify) mDriver.onPausedChanged(*pauseNotify);
}

float Replayer::getPlaybackSpeed() const {
    std::lock_guard lock(mMutex);
    return mClock.playbackSpeed();
}

void Replayer::adjustPlaybackSpeed(int direction) {
    bool  changed        = false;
    bool  isPacketReplay = false;
    float newSpeed       = 1.0f;
    {
        std::lock_guard lock(mMutex);
        float const     prev = mClock.playbackSpeed();
        mClock.adjustPlaybackSpeed(direction);
        (void)mClientTickClock.adjustPlaybackSpeed(direction, std::chrono::steady_clock::now());
        newSpeed       = mClock.playbackSpeed();
        changed        = (newSpeed != prev);
        isPacketReplay = mPublishedSnapshot->isOpen;
    }
    float const targetScale = isPacketReplay ? 1.0f : newSpeed;
    if (changed || mDriver.sync().simulationMode().timeScale != targetScale) {
        mDriver.setSimulationTimeScale(targetScale);
    }
    bool notify = false;
    if (mDriver.sync().simulationMode().timeScale == targetScale) {
        std::lock_guard lock(mMutex);
        if (mClock.playbackSpeed() == newSpeed && mNotifiedTimeScale != newSpeed) {
            mNotifiedTimeScale = newSpeed;
            notify             = true;
        }
    }
    if (notify) {
        mDriver.onPlaybackSpeedChanged(newSpeed);
    }
}

void Replayer::setPlaybackSpeed(float speed) {
    bool  changed        = false;
    bool  isPacketReplay = false;
    float newSpeed       = 1.0f;
    {
        std::lock_guard lock(mMutex);
        float const     prev = mClock.playbackSpeed();
        mClock.setPlaybackSpeed(speed);
        (void)mClientTickClock.setPlaybackSpeed(speed, std::chrono::steady_clock::now());
        newSpeed       = mClock.playbackSpeed();
        changed        = (newSpeed != prev);
        isPacketReplay = mPublishedSnapshot->isOpen;
    }
    float const targetScale = isPacketReplay ? 1.0f : newSpeed;
    if (changed || mDriver.sync().simulationMode().timeScale != targetScale) {
        mDriver.setSimulationTimeScale(targetScale);
    }
    bool notify = false;
    if (mDriver.sync().simulationMode().timeScale == targetScale) {
        std::lock_guard lock(mMutex);
        if (mClock.playbackSpeed() == newSpeed && mNotifiedTimeScale != newSpeed) {
            mNotifiedTimeScale = newSpeed;
            notify             = true;
        }
    }
    if (notify) {
        mDriver.onPlaybackSpeedChanged(newSpeed);
    }
}

void Replayer::setClipSpeedScale(float scale) noexcept {
    std::lock_guard lock(mMutex);
    mClock.setClipSpeedScale(scale);
    mClientTickClock.setClipSpeedScale(scale, std::chrono::steady_clock::now());
}

std::vector<int> Replayer::getDimensionTransitionTicks() const {
    std::lock_guard lock(mMutex);
    return mPublishedSnapshot->dimensionTransitionTicks;
}

void Replayer::setPreviewFreezeTrack(core::model::FreezeTrack const& track) {
    std::lock_guard lock(mMutex);
    mClock.setFreezeTrack(track);
    syncPreviewFreezeLocked();
}

std::optional<ReplaySampleTime> Replayer::getEntityRenderSampleTime() const noexcept {
    if (!hasJoinedReplayWorld()) {
        return std::nullopt;
    }
    int const   applied = mAppliedTickAtomic.load(std::memory_order_acquire);
    float const partial = mClientTickClock.previewPartialTick(std::chrono::steady_clock::now());
    return ReplayPlaybackClock::entitySample(applied, partial);
}

std::optional<ReplaySampleTime> Replayer::getCameraRenderSampleTime() const noexcept {
    if (!hasJoinedReplayWorld()) {
        return std::nullopt;
    }
    int const   playhead = mPreviewPlayheadTickAtomic.load(std::memory_order_acquire);
    float const partial  = mClientTickClock.previewPartialTick(std::chrono::steady_clock::now());
    return ReplayPlaybackClock::cameraSample(playhead, partial);
}

std::optional<keyframe::CameraRenderState>
Replayer::sampleEntityAnchor(ReplaySampleTime const& time, std::string const& choice) const {
    std::lock_guard lock(mMutex);
    return sampleEntityAnchorLocked(time, choice);
}

std::optional<keyframe::CameraRenderState> Replayer::sampleRecordedPlayerView(ReplaySampleTime const& time) const {
    // The recorded pose already contains the eye position and field of view.
    if (!time.isValid()) {
        return std::nullopt;
    }
    std::lock_guard lock(mMutex);
    return sampleEntityAnchorLocked(time, mCamera.effectiveSubjectChoice());
}

std::optional<keyframe::CameraRenderState>
Replayer::sampleManualFollowCamera(ReplaySampleTime const& time, int64_t subjectId, bool thirdPerson) const {
    std::unique_lock lock(mMutex);
    if (!time.isValid() || !mCamera.isFollowingRecordedPlayer() || mCamera.isFollowThirdPerson() != thirdPerson)
        return std::nullopt;
    auto const choice = mCamera.effectiveSubjectChoice();
    if (resolveReplaySubjectRawIdLocked(choice) != subjectId) return std::nullopt;
    auto const eye = sampleEntityAnchorLocked(time, choice);
    if (!eye) return std::nullopt;
    if (!thirdPerson) return mCamera.captureClientCamera(eye, {}).toRenderState();
    // Preserve the orbit (including its unseeded state) without holding the replay lock across terrain queries.
    auto const camera = mCamera;
    lock.unlock();
    return camera
        .captureClientCamera(
            eye,
            {},
            [this](auto const& anchor, auto const& target) { return clipCameraRay(anchor, target); }
        )
        .toRenderState();
}

core::model::Vec3 Replayer::clipCameraRay(core::model::Vec3 const& anchor, core::model::Vec3 const& target) const {
    return mDriver.clipCameraRay(anchor, target);
}

std::optional<CapturedCameraPose> Replayer::captureClientCamera() const {
    if (auto captured = mDriver.captureClientCamera()) {
        if (mActive.load(std::memory_order_acquire) && std::fabs(captured->roll) <= 1e-3f) {
            std::lock_guard lock(mMutex);
            if (!mCamera.isFollowingRecordedPlayer() && !mCamera.timelinePreviewActive()) {
                float const freeRoll = mCamera.freeCamera().roll;
                if (std::fabs(freeRoll) > 1e-3f) captured->roll = freeRoll;
            }
        }
        return captured;
    }
    if (!mActive.load(std::memory_order_acquire)) return std::nullopt;
    std::lock_guard lock(mMutex);
    auto const      pose = mCamera.freeCamera();
    return CapturedCameraPose{pose.x, pose.y, pose.z, pose.yaw, pose.pitch, pose.roll, pose.fov};
}

OrbitCameraSnapshot Replayer::thirdPersonOrbitSnapshot() const {
    std::lock_guard lock(mMutex);
    return mCamera.thirdPersonOrbitSnapshot();
}

std::string Replayer::userReplaySubjectChoice() const {
    std::lock_guard lock(mMutex);
    return mCamera.userSubjectChoice();
}

void Replayer::setReplaySubjectChoice(std::string choice) {
    std::lock_guard lock(mMutex);
    mCamera.setSubjectChoice(std::move(choice));
}

std::optional<int64_t> Replayer::resolveReplaySubjectRawId(std::string const& choice) const {
    std::lock_guard lock(mMutex);
    return resolveReplaySubjectRawIdLocked(choice);
}

std::optional<int64_t> Replayer::resolveReplaySubjectRawIdLocked(std::string_view choice) const {
    if (choice.empty() && mPublishedSnapshot->isOpen) return protocol::kRecordedPlayerUniqueId;
    return mPublishedSnapshot->poses->resolveSubjectRawId(choice);
}

uint64_t Replayer::entityBindingRevision() const {
    auto const      revision = mDriver.entityBindingRevision();
    std::lock_guard lock(mMutex);
    if (revision != mLastDriverBindingRevision) {
        mLastDriverBindingRevision = revision;
        ++mBindingGeneration;
    }
    return mBindingGeneration;
}

bool Replayer::timelinePreviewActive() const {
    std::lock_guard lock(mMutex);
    return mCamera.timelinePreviewActive();
}

bool Replayer::isFollowingRecordedPlayer() const noexcept {
    return mFollowingRecordedPlayerAtomic.load(std::memory_order_acquire);
}

void Replayer::setFollowRecordedPlayer(bool follow) {
    std::lock_guard lock(mMutex);
    mCamera.setFollowRecordedPlayer(follow);
    mFollowingRecordedPlayerAtomic.store(follow, std::memory_order_release);
}

bool Replayer::isFollowThirdPerson() const noexcept { return mFollowThirdPersonAtomic.load(std::memory_order_acquire); }

void Replayer::setFollowThirdPerson(bool thirdPerson) {
    std::lock_guard lock(mMutex);
    mCamera.setFollowThirdPerson(thirdPerson);
    mFollowThirdPersonAtomic.store(thirdPerson, std::memory_order_release);
}

void Replayer::adjustThirdPersonOrbit(float deltaYaw, float deltaPitch, float deltaDistance) {
    auto const                                 sampleTime = getEntityRenderSampleTime();
    std::lock_guard                            lock(mMutex);
    std::optional<keyframe::CameraRenderState> followedAnchor;
    if (mCamera.isFollowingRecordedPlayer() && sampleTime) {
        followedAnchor = sampleEntityAnchorLocked(*sampleTime, mCamera.effectiveSubjectChoice());
    }
    mCamera.adjustThirdPersonOrbit(deltaYaw, deltaPitch, deltaDistance, followedAnchor);
}

void Replayer::adjustFreeCamera(
    float forward,
    float right,
    float up,
    float deltaYaw,
    float deltaPitch,
    float deltaRoll,
    bool  resetRoll
) {
    std::lock_guard lock(mMutex);
    mCamera.adjustFreeCamera(forward, right, up, deltaYaw, deltaPitch, deltaRoll, resetRoll);
}

void Replayer::resetThirdPersonOrbit() {
    std::lock_guard lock(mMutex);
    mCamera.resetThirdPersonOrbit();
}

void Replayer::requestParkObserver(keyframe::CameraRenderState const& pose) {
    std::lock_guard lock(mMutex);
    mCamera.parkObserver(pose);
    mPendingObserverPark = pose;
}

void Replayer::requestTeleportToRecordedPlayer() {
    auto const sampleTime = getEntityRenderSampleTime();
    if (!sampleTime) {
        return;
    }
    std::lock_guard lock(mMutex);
    if (auto const anchor = sampleEntityAnchorLocked(*sampleTime, {})) {
        mCamera.teleportToAnchor(*anchor);
        mFollowingRecordedPlayerAtomic.store(mCamera.isFollowingRecordedPlayer(), std::memory_order_release);
    }
}

std::vector<ReplayPlayerInfo> Replayer::replayPlayers() const {
    std::lock_guard               lock(mMutex);
    std::vector<ReplayPlayerInfo> out;
    if (mPublishedSnapshot->isOpen) {
        out = mPublishedSnapshot->players;
        for (auto const& snap : mPublishedSnapshot->worldEntities) {
            if (!snap.player) {
                continue;
            }
            bool const exists = std::ranges::any_of(out, [&](ReplayPlayerInfo const& existing) {
                return (snap.recorder && existing.recorder) || (!snap.recorder && existing.uuid == snap.choice);
            });
            if (!exists) {
                out.push_back(
                    ReplayPlayerInfo{
                        .uuid     = snap.choice,
                        .name     = snap.label,
                        .recorder = snap.recorder,
                        .present  = true,
                    }
                );
            }
        }
    } else if (mHasLegacyData) {
        out = mLegacyData.players;
    }

    for (auto const& live : mCachedLiveEntities) {
        if (!live.player) {
            continue;
        }
        bool const exists = std::ranges::any_of(out, [&](ReplayPlayerInfo const& existing) {
            return (live.recorder && existing.recorder) || (!live.recorder && existing.uuid == live.choice);
        });
        if (!exists) {
            out.push_back(
                ReplayPlayerInfo{
                    .uuid     = live.choice,
                    .name     = live.label,
                    .recorder = live.recorder,
                    .present  = true,
                }
            );
        }
    }
    return out;
}

std::vector<ReplayEntityInfo> Replayer::replayEntities() const {
    std::lock_guard               lock(mMutex);
    auto const                    cam = mCamera.freeCamera();
    std::vector<ReplayEntityInfo> out;
    if (mPublishedSnapshot->isOpen) {
        out = mPublishedSnapshot->entities;
        for (auto& ent : out) {
            float const dx   = cam.x - ent.x;
            float const dy   = cam.y - ent.y;
            float const dz   = cam.z - ent.z;
            float const dist = std::sqrt(dx * dx + dy * dy + dz * dz);
            ent.distance     = std::isfinite(dist) ? dist : 0.0f;
        }
        for (auto const& snap : mPublishedSnapshot->worldEntities) {
            bool const exists = std::ranges::any_of(out, [&](ReplayEntityInfo const& existing) {
                return (snap.recorder && existing.recorder) || (!snap.recorder && existing.choice == snap.choice);
            });
            if (!exists) {
                float const dx   = cam.x - snap.x;
                float const dy   = cam.y - snap.y;
                float const dz   = cam.z - snap.z;
                float const dist = std::sqrt(dx * dx + dy * dy + dz * dz);
                out.push_back(
                    ReplayEntityInfo{
                        .choice   = snap.choice,
                        .label    = snap.label,
                        .filter   = snap.filter,
                        .x        = snap.x,
                        .y        = snap.y,
                        .z        = snap.z,
                        .height   = snap.height,
                        .distance = std::isfinite(dist) ? dist : 0.0f,
                        .recorder = snap.recorder,
                        .player   = snap.player,
                        .mob      = snap.mob,
                    }
                );
            }
        }
    } else if (mHasLegacyData) {
        out = mLegacyData.entities;
    }

    for (auto const& live : mCachedLiveEntities) {
        bool const exists =
            std::ranges::any_of(out, [&](ReplayEntityInfo const& existing) { return existing.choice == live.choice; });
        if (!exists) {
            out.push_back(
                ReplayEntityInfo{
                    .choice   = live.choice,
                    .label    = live.label,
                    .filter   = live.filter,
                    .x        = live.x,
                    .y        = live.y,
                    .z        = live.z,
                    .height   = live.height,
                    .distance = live.distance,
                    .recorder = live.recorder,
                    .player   = live.player,
                    .mob      = live.mob,
                }
            );
        }
    }
    return out;
}

void Replayer::setTimeOfDayOverride(std::optional<double> ticks) noexcept { mDriver.setTimeOfDayOverride(ticks); }

void Replayer::setWeatherOverride(ReplayWeatherMode mode) noexcept { mDriver.setWeatherOverride(mode); }

void Replayer::enforceReplayWorldTime(std::optional<float> partialTickOverride) {
    mDriver.enforceReplayWorldTime(partialTickOverride);
}

void Replayer::setSolidSky(bool enabled, uint32_t color) noexcept { mDriver.setSolidSky(enabled, color); }

void Replayer::applyEntityVisibility(core::model::SceneVisibility const& visibility, uint64_t subjectGeneration) {
    mDriver.applyEntityVisibility(visibility, subjectGeneration);
}

void Replayer::clearEntityVisibility() { mDriver.clearEntityVisibility(); }

void Replayer::invalidateEntityVisibility() noexcept { mDriver.invalidateEntityVisibility(); }

void Replayer::applyBlockOverrides(core::model::BlockOverrideSet overrides) {
    mDriver.setBlockOverrides(std::move(overrides));
    mDriver.reapplyBlockOverrides(true);
}

void Replayer::invalidateBlockOverrides() { mDriver.setBlockOverrides({}); }

ServerResourcePackStatus Replayer::serverResourcePackStatus() const noexcept {
    std::lock_guard lock(mMutex);
    if (!mReplayHasServerResourcePacks) return ServerResourcePackStatus::None;
    if (mLoadedWithServerResourcePacksDisabled) return ServerResourcePackStatus::Skipped;
    return mDriver.sync().serverResourcePackStatus();
}

bool Replayer::replayHasServerResourcePacks() const noexcept {
    std::lock_guard lock(mMutex);
    return mReplayHasServerResourcePacks;
}

bool Replayer::loadedWithServerResourcePacksDisabled() const noexcept {
    std::lock_guard lock(mMutex);
    return mLoadedWithServerResourcePacksDisabled;
}

ReplayExportTimelineSettle
Replayer::exportTimelineSettleLocked(ReplayWorldState const& world, bool injectionPending) const {
    // Callers outside the archive owner lock must use the published dispatch flags.
    bool const dispatchSettled = (!mPublishedSnapshot->isOpen || mSnapshotPrimed)
                              && !mPublishedSnapshot->hasDeferredSnapshot && !mPublishedSnapshot->hasInterruptedTick
                              && !mDriver.isSeekDrainPending();
    bool const active = mActive.load(std::memory_order_acquire);
    bool const live   = mLiveSession;
    return ReplayExportTimelineSettle{
        .active           = active,
        .failed           = mExportFailed || world.failed,
        .currentTick      = mPreviewPlayheadTick,
        .totalTicks       = mClock.totalTicks(),
        .pendingSeek      = mPendingSeekTick.value_or(-1),
        .worldJoined      = live || world.joined || world.ready,
        .worldReady       = live || world.ready,
        .networkReady     = live || (world.ready && world.networkReady),
        .dimensionPending = world.dimensionTransitionPending,
        .injectionPending = injectionPending || !dispatchSettled,
        // An exhausted chunk only gates the next step. Its last committed tick is already capturable.
        .readerBoundaryPending = world.readerBoundaryPending,
        .readersExhausted      = mPublishedSnapshot->readersExhausted,
        .seekTargetTick        = mActiveSeekTarget >= 0 ? mActiveSeekTarget : mPendingSeekTick.value_or(-1),
    };
}

std::optional<keyframe::CameraRenderState> Replayer::currentCameraViewpoint() const noexcept {
    if (!isReadyForExport()) return std::nullopt;
    auto const captured = captureClientCamera();
    if (!captured) return std::nullopt;
    auto const state = captured->toRenderState();
    if (!std::isfinite(state.x) || !std::isfinite(state.y) || !std::isfinite(state.z) || !std::isfinite(state.pitch)
        || !std::isfinite(state.yaw) || !std::isfinite(state.roll) || !std::isfinite(state.fov))
        return std::nullopt;
    return state;
}

std::optional<keyframe::CameraRenderState> Replayer::exportCameraViewpoint() const noexcept {
    std::lock_guard lock(mMutex);
    return mExport.cameraViewpoint();
}

void Replayer::setExportCameraViewpoint(std::optional<keyframe::CameraRenderState> viewpoint) noexcept {
    std::lock_guard lock(mMutex);
    mExport.setCameraViewpoint(std::move(viewpoint));
}

bool Replayer::updateExportObserver(keyframe::CameraRenderState const& viewpoint) {
    auto const             world = mDriver.worldState();
    CameraMode             mode;
    std::optional<int64_t> subjectId;
    std::string            choice;
    {
        std::lock_guard lock(mMutex);
        bool const      joined = mLiveSession || world.joined || world.ready;
        if (mExport.phase() == ReplayExportTimelinePhase::Inactive || !joined || world.dimensionTransitionPending
            || !std::isfinite(viewpoint.x) || !std::isfinite(viewpoint.y) || !std::isfinite(viewpoint.z)
            || !std::isfinite(viewpoint.pitch) || !std::isfinite(viewpoint.yaw)
            || !std::isfinite(viewpoint.roll) || !std::isfinite(viewpoint.fov)) {
            return false;
        }
        mode = mExport.shotMode();
        if (mode != CameraMode::Interpolated) {
            choice    = mExport.shotSubject().value_or(mCamera.effectiveSubjectChoice());
            subjectId = resolveReplaySubjectRawIdLocked(choice);
        }
    }
    if (mode != CameraMode::Interpolated && !subjectId) subjectId = mDriver.streamer().resolveSubjectRawId(choice);
    if (!mDriver.moveExportObserver(viewpoint, mode, subjectId)) return false;
    publishCameraFeedback(
        mDriver, mode, subjectId == protocol::kRecordedPlayerUniqueId, {viewpoint.x, viewpoint.y, viewpoint.z, true}
    );
    // During preparation the observer can move before a UUID is bound. Capture must wait for a valid identity.
    return mode == CameraMode::Interpolated || classifyCameraSubject(subjectId, false) != CameraSubjectKind::None;
}

void Replayer::setExportCompatCamera(core::model::CameraKeyframeMode mode, std::optional<std::string> subject) {
    bool                       changed = false;
    std::optional<std::string> storedSubject;
    {
        std::lock_guard lock(mMutex);
        changed = mExport.setCompatCamera(mode, std::move(subject));
        if (changed) {
            storedSubject = mExport.shotSubject();
        }
    }
    if (changed) {
        std::optional<std::string_view> subjectView;
        if (storedSubject) {
            subjectView = *storedSubject;
        }
        mDriver.onExportCompatCameraChanged(mode, subjectView);
    }
}

bool Replayer::beginExportTimeline(int startTick) {
    std::lock_guard owner(mArchiveOwnerMutex);
    if (mPreExportPresentation || mShuttingDown) return false;
    auto                before           = presentation();
    auto const          world            = mDriver.worldState();
    bool const          injectionPending = mActive.load(std::memory_order_acquire) && !mDriver.isReplaySettled();
    std::optional<bool> pauseNotify;
    {
        std::lock_guard lock(mMutex);
        if (!mExport.begin(startTick, exportTimelineSettleLocked(world, injectionPending))) return false;
        mPreExportPresentation.emplace(std::move(before));
        startTick = mExport.targetTick();
        mClock.setExportTimelineActive(true);
        mClock.setPaused(true);
        pauseNotify = takePauseNotificationLocked();
        mClientTickClock.resetAccumulator();
        mClientTickClock.freezePartial(0.0f);
        queueExportSeekLocked(startTick, true);
        syncAtomicsLocked();
    }
    if (pauseNotify) mDriver.onPausedChanged(*pauseNotify);
    mDriver.onExportTimeline(true);
    notifyPendingSeekOwned();
    return true;
}

bool Replayer::beginExportCutSeek(int targetTick, bool forceSnapshot) {
    std::lock_guard     owner(mArchiveOwnerMutex);
    std::optional<bool> pauseNotify;
    bool                notifyExportInit = false;
    auto const          world            = mDriver.worldState();
    bool const          injectionPending = mActive.load(std::memory_order_acquire) && !mDriver.isReplaySettled();
    {
        std::lock_guard lock(mMutex);
        notifyExportInit = mExport.phase() == ReplayExportTimelinePhase::Continuous;
        if (!mExport.beginCutSeek(targetTick, exportTimelineSettleLocked(world, injectionPending), forceSnapshot)) {
            return false;
        }
        targetTick = mExport.targetTick();
        mClock.setPaused(true);
        pauseNotify = takePauseNotificationLocked();
        queueExportSeekLocked(targetTick, forceSnapshot);
    }
    if (pauseNotify) mDriver.onPausedChanged(*pauseNotify);
    if (notifyExportInit) mDriver.onExportTimeline(true);
    notifyPendingSeekOwned();
    return true;
}

ReplayExportTickState Replayer::prepareExportTick(int targetTick) {
    std::lock_guard       owner(mArchiveOwnerMutex);
    auto const            world            = mDriver.worldState();
    bool const            injectionPending = mActive.load(std::memory_order_acquire) && !mDriver.isReplaySettled();
    std::optional<int>    seekRequest;
    std::optional<bool>   pauseNotify;
    ReplayExportTickState state = ReplayExportTickState::Unavailable;
    {
        std::lock_guard lock(mMutex);
        auto const      settle = exportTimelineSettleLocked(world, injectionPending);
        auto const      result = mExport.prepare(targetTick, settle);
        state                  = result.state;
        if (state == ReplayExportTickState::Unavailable || state == ReplayExportTickState::Failed
            || state == ReplayExportTickState::Invalid) {
            return state;
        }
        mClock.setPaused(true);
        pauseNotify = takePauseNotificationLocked();
        if (result.seekRequest) {
            seekRequest = result.seekRequest;
            queueExportSeekLocked(*seekRequest, mExport.forceSnapshot());
        }
    }
    if (pauseNotify) mDriver.onPausedChanged(*pauseNotify);
    if (seekRequest) {
        notifyPendingSeekOwned();
        return ReplayExportTickState::Waiting;
    }
    return state;
}

bool Replayer::finishExportTimelineInitialization() {
    auto const world            = mDriver.worldState();
    bool const injectionPending = mActive.load(std::memory_order_acquire) && !mDriver.isReplaySettled();
    bool       finished         = false;
    {
        std::lock_guard lock(mMutex);
        finished = mExport.finishInitialization(exportTimelineSettleLocked(world, injectionPending));
    }
    if (finished) {
        mDriver.onExportInitFinished();
        mDriver.publishCompatSnapshot();
    }
    return finished;
}

void Replayer::endExportTimeline() {
    std::lock_guard owner(mArchiveOwnerMutex);
    endExportTimelineOwned();
}

void Replayer::endExportTimelineOwned() {
    bool notify = false;
    {
        std::lock_guard lock(mMutex);
        notify = mExport.phase() != ReplayExportTimelinePhase::Inactive;
        if (notify) {
            mPendingSeekTick.reset();
            mExportForceSnapshot = false;
            mSeekPending.store(false, std::memory_order_release);
            // ExportSession restores the pre-export pause.
            mExport.end();
            mExportFailed = false;
            mClock.setExportTimelineActive(false);
            mActiveSeekTarget = -1;
            syncAtomicsLocked();
        }
    }
    if (notify) {
        // A cancelled cut never lands. Close its drain before the driver can arm a restore seek.
        mDriver.cancelSeekDrain();
        mDriver.onExportTimeline(false);
    }
    restorePresentationOwned();
}

void Replayer::restorePresentationOwned() {
    if (!mPreExportPresentation) return;
    auto const guard  = mLiveSessionAtomic.load(std::memory_order_acquire) ? mHost.clientSession().sessionState().guard
                                                                           : mDriver.sync().activeGuard();
    auto       result = present(guard, *mPreExportPresentation);
    if (auto error = game::errorOf(result)) {
        if (error->code == game::ErrorCode::Busy || mDriver.sync().isDimensionTransitionPending()) return;
        log::warn(mHost.context(), "Failed to restore pre-export presentation: {}", error->reason);
    }
    mPreExportPresentation.reset();
}

bool Replayer::isDimensionTransitionPending() const noexcept { return mDriver.worldState().dimensionTransitionPending; }

bool Replayer::isReadyForExport() const {
    if (!mActive.load(std::memory_order_acquire)) return false;
    auto const world = mDriver.worldState();
    if (world.failed) return false;
    bool const live   = mLiveSessionAtomic.load(std::memory_order_acquire);
    bool const joined = live || world.joined || world.ready;
    bool const ready  = live || (world.ready && world.networkReady);
    if (!joined || !ready || world.dimensionTransitionPending || world.readerBoundaryPending) {
        return false;
    }
    {
        std::lock_guard lock(mMutex);
        if (mExportFailed || mActiveSeekTarget >= 0 || mPendingSeekTick || mDriver.isSeekDrainPending()
            || (mPublishedSnapshot->isOpen && !mSnapshotPrimed) || mPublishedSnapshot->hasDeferredSnapshot
            || mPublishedSnapshot->hasInterruptedTick) {
            return false;
        }
    }
    return mDriver.isReplaySettled();
}

void Replayer::setShotSubject(std::optional<std::string> subject) {
    {
        std::lock_guard lock(mMutex);
        if (mCamera.shotSubjectOverride() == subject) return;
        if (subject) {
            mCamera.setShotSubjectOverride(std::move(subject));
        } else {
            mCamera.clearShotSubjectOverride();
        }
    }
    // A new subject must not keep the previous visibility push.
    mDriver.invalidateEntityVisibility();
}

keyframe::CameraRenderState Replayer::thirdPersonView(keyframe::CameraRenderState const& eye) const {
    return keyframe::thirdPersonFollowPose(
        eye,
        [](keyframe::CameraRenderState const& from,
           keyframe::CameraRenderState const& to,
           void*                              user) -> std::optional<keyframe::ThirdPersonClipHit> {
            auto const* worldDriver = static_cast<WorldDriver const*>(user);
            auto const  hit         = worldDriver->clipCameraRay({from.x, from.y, from.z}, {to.x, to.y, to.z});
            if (hit.x == to.x && hit.y == to.y && hit.z == to.z) return std::nullopt;
            return keyframe::ThirdPersonClipHit{hit.x, hit.y, hit.z};
        },
        const_cast<WorldDriver*>(&mDriver),
        4.0f,
        0.0f // The driver already applied the wall margin.
    );
}

void Replayer::publishCompatSnapshot() const { mDriver.publishCompatSnapshot(); }

void Replayer::setPreviewClipMuted(bool muted) noexcept { audio::preview::setClipMuted(muted); }

float Replayer::previewAudioVolume() const noexcept { return audio::preview::volume(); }

bool Replayer::isPreviewAudioMuted() const noexcept { return audio::preview::isMuted(); }

void Replayer::updateExternalAudioPreview(
    state::editing::model::EditorStateExt const& project,
    long double                                  replayTick,
    bool                                         playing,
    bool                                         seeking,
    bool                                         exporting,
    float                                        masterVolume,
    bool                                         masterMuted
) {
    audio::external::updatePreview(project, replayTick, playing, seeking, exporting, masterVolume, masterMuted);
}

void Replayer::stopExternalAudioPreview() { audio::external::stopPreview(); }

void Replayer::clearSessionStateLocked() noexcept {
    invalidatePreviewLocked(mObserverRenderSnapshot, mPendingObserverPark);
    mLastLifecycleTick = std::chrono::steady_clock::now();
    ++mBindingGeneration;
    mActive.store(false, std::memory_order_release);
    mLiveSession = false;
    mLiveSessionAtomic.store(false, std::memory_order_release);
    mLiveWorldExitPending.store(false, std::memory_order_release);
    mSeekPending.store(false, std::memory_order_release);
    mPendingSeekTick.reset();
    mSnapshotPrimed = false;
    mSawWorldActive = false;
    mHasLegacyData  = false;
    mLegacyData     = {};
    mCachedLiveEntities.clear();
    mReplayFilePath.clear();
    mRecordedGameVersion.clear();
    mCompatibilityReport                   = {};
    mReplayHasServerResourcePacks          = false;
    mLoadedWithServerResourcePacksDisabled = false;
    mExport.end();
    mExportForceSnapshot = false;
    mExportFailed        = false;
    mClock.reset(0, false);
    mClientTickClock.reset();
    mWorldFailureHandled          = false;
    mPreviewPlayheadTick          = 0;
    mActiveSeekTarget             = -1;
    mPendingPauseOnLanding        = true;
    mActivePauseOnLanding         = true;
    mLastNotifiedPaused           = mClock.isPaused();
    mNotifiedTimeScale            = 1.0f;
    mDegradedFollowRetry.reset();
    mClientTickSeekWindowEntered  = false;
    mClientTickBulkCatchUpActive  = false;
    mClientTickWorldReadyNotified = false;
    mPreviewPlayheadTickAtomic.store(0, std::memory_order_release);
    mFullscreenNativeControl      = false;
    mObserverRenderSnapshot       = {};
    mObserverRenderPoseGeneration = 0;
    mPendingObserverPark.reset();
    mCamera.reset();
    mUserCameraTakeoverPending.store(false);
    syncAtomicsLocked();
}

void Replayer::failReplaySession(std::string_view reason) {
    bool exportActive;
    {
        std::lock_guard lock(mMutex);
        exportActive           = mExport.phase() != ReplayExportTimelinePhase::Inactive;
        mExportFailed          = true;
        mActiveSeekTarget      = -1;
        mPendingPauseOnLanding = true;
        mActivePauseOnLanding  = true;
        mExportForceSnapshot   = false;
        mExport.clearSeekRequested();
        mPendingSeekTick.reset();
        if (!exportActive) {
            mSeekPending.store(false, std::memory_order_release);
        }
        mWorldFailureHandled = true;
        syncAtomicsLocked();
    }
    if (exportActive) {
        mDriver.cancelSeekDrain();
        restorePresentationOwned();
    }
    mDriver.onSessionFailure(reason);
    if (!exportActive) (void)checkWorldLifecycleOwned(mDriver.worldState());
}

std::optional<bool> Replayer::takePauseNotificationLocked() noexcept {
    bool const paused = mClock.isPaused();
    if (!paused) mUserCameraTakeoverPending.store(false);
    if (paused == mLastNotifiedPaused) return std::nullopt;
    mLastNotifiedPaused = paused;
    return paused;
}

void Replayer::syncPreviewFreezeLocked() noexcept {
    auto const freeze = keyframe::evaluateFreezeAt(mClock.freezeTrack(), mPreviewPlayheadTick);
    auto const phase  = freeze.worldFrozen ? PreviewFreeze::Frozen
                      : freeze.frozen      ? PreviewFreeze::Easing
                                           : PreviewFreeze::None;
    mPreviewFreeze.store(phase, std::memory_order_release);
}

void Replayer::syncAtomicsLocked() noexcept {
    syncPreviewFreezeLocked();
    mTotalTicksAtomic.store(mClock.totalTicks(), std::memory_order_release);
    mPreviewPlayheadTickAtomic.store(mPreviewPlayheadTick, std::memory_order_release);
    mAppliedTickAtomic.store(mClock.appliedTick(), std::memory_order_release);
    mFollowingRecordedPlayerAtomic.store(mCamera.isFollowingRecordedPlayer(), std::memory_order_release);
    mFollowThirdPersonAtomic.store(mCamera.isFollowThirdPerson(), std::memory_order_release);
}

std::optional<keyframe::CameraRenderState>
Replayer::sampleEntityAnchorLocked(ReplaySampleTime const& time, std::string_view choice) const {
    if (mPublishedSnapshot->isOpen) {
        if (auto const pose = mPublishedSnapshot->poses->sampleEntityAnchor(time, choice)) {
            return pose;
        }
    }

    if (mHasLegacyData) {
        if (choice.empty()) {
            if (!mLegacyData.samples.empty()) {
                return interpolateLegacySamples(mLegacyData.samples, static_cast<double>(time.value()));
            }
            for (auto const& ent : mLegacyData.entities) {
                if (ent.recorder) {
                    float const eyeHeight = ent.player ? std::min(1.62f, ent.height) : ent.height * 0.85f;
                    return keyframe::CameraRenderState{ent.x, ent.y + eyeHeight, ent.z, 0.0f, 0.0f, 0.0f, 70.0f};
                }
            }
        } else {
            for (auto const& ent : mLegacyData.entities) {
                if (ent.choice == choice) {
                    float const eyeHeight = ent.player ? std::min(1.62f, ent.height) : ent.height * 0.85f;
                    return keyframe::CameraRenderState{ent.x, ent.y + eyeHeight, ent.z, 0.0f, 0.0f, 0.0f, 70.0f};
                }
            }
        }
    }

    if (!choice.empty()) {
        for (auto const& live : mCachedLiveEntities) {
            if (live.choice == choice) {
                float const eyeHeight = live.player ? std::min(1.62f, live.height) : live.height * 0.85f;
                return keyframe::CameraRenderState{live.x, live.y + eyeHeight, live.z, 0.0f, 0.0f, 0.0f, 70.0f};
            }
        }
    }

    return std::nullopt;
}

} // namespace playback::core::replay
