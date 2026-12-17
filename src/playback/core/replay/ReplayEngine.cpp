#include "playback/core/replay/ReplayEngine.h"

#include "playback/audio/ExternalAudioPreview.h"
#include "playback/audio/PreviewAudio.h"
#include "playback/core/format/ByteBuffer.h"
#include "playback/core/format/PlaybackArchiveReader.h"
#include "playback/core/io/ReplayPackArchive.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/replay/CameraSubjectPolicy.h"
#include "playback/core/replay/LegacyReplayLoader.h"
#include "playback/core/replay/ReplayDimensionState.h"
#include "playback/core/replay/ReplayWorldSpec.h"
#include "playback/core/util/PathUtf8.h"
#include "playback/exporting/ReplayExportService.h"
#include "playback/keyframe/CameraFollowMath.h"
#include "playback/keyframe/CameraTimelineEvaluator.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/keyframe/FreezeTimelineEvaluator.h"
#include "playback/keyframe/ThirdPersonPullBack.h"
#include "playback/ports/PacketCodec.h"
#include "playback/ports/PlatformHost.h"
#include "playback/ports/ZipArchive.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <utility>

namespace playback::core::replay {

namespace {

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

[[nodiscard]] std::optional<ports::ReplayArchiveContext> readArchiveContext(
    ReplayArchiveDispatch&       dispatch,
    std::filesystem::path const& filePath,
    ReplayWorldSpec*             spec = nullptr
) {
    // CerealOnly snapshots may omit the manual list. Always validate a present index,
    // even if the snapshot already declares packs.
    auto const entry = ports::zipArchive().readEntryDetailed(filePath, "resource_packs/index.json", 4u * 1024u * 1024u);
    bool       hasEmbeddedPacks = false;
    if (entry.status == ports::ZipEntryReadStatus::Ok) {
        auto const index = io::packs::parseEmbeddedPackIndex(entry.data);
        if (!index) {
            ports::logWarn("ReplayEngine: malformed resource_packs/index.json in {}", util::pathToUtf8(filePath));
            return std::nullopt;
        }
        hasEmbeddedPacks = !index->folders.empty();
    } else if (entry.status != ports::ZipEntryReadStatus::NotFound) {
        ports::logWarn(
            "ReplayEngine: cannot read resource_packs/index.json in {}: {}",
            util::pathToUtf8(filePath),
            entry.status == ports::ZipEntryReadStatus::TooLarge ? "index too large" : entry.error
        );
        return std::nullopt;
    }

    ports::ReplayArchiveContext context{};
    context.filePath              = filePath;
    context.meta                  = dispatch.meta();
    context.usingPersistentChunks = dispatch.usingPersistentChunks();
    context.snapshotContexts      = dispatch.snapshotContexts();

    std::vector<format::ReplayPacketEvent> packets;
    if (dispatch.loadInitialSnapshotPackets(packets)) {
        for (auto const& packet : packets) {
            if (spec && packet.packetId == protocol::PacketIds::StartGame) {
                ports::StartGameEnvironmentValues env{};
                if (ports::packetCodec().parseStartGameEnvironment(packet.payload, env)) {
                    spec->randomSeed = env.randomSeed;
                }
            }
            if (packet.isConfiguration) context.initialConfigPackets.push_back({packet.packetId, packet.payload});
        }
    }
    context.hasServerResourcePacks = hasEmbeddedPacks || snapshotDeclaresServerResourcePacks(packets);
    context.compatibilityReport    = dispatch.compatibilityReport();
    return context;
}

// BlockPos(Vec3) floors toward -inf (Minecraft.Windows.exe 26.60, floorf then cvttss2si at RVA 0x74F4EA2).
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

[[nodiscard]] ports::LivePose readBackendLivePose(ports::IReplayBackend const& backend) {
    auto const live = backend.readLivePose();
    if (live.valid || backend.capabilities().usesFreeCameraViewpoint) return live;
    if (auto const cap = backend.captureClientCamera()) {
        return ports::LivePose{
            .x     = static_cast<float>(cap->x),
            .y     = static_cast<float>(cap->y),
            .z     = static_cast<float>(cap->z),
            .yaw   = cap->yaw,
            .pitch = cap->pitch,
            .fov   = cap->fov,
            .valid = true,
        };
    }
    return ports::LivePose{};
}

using CameraMode = state::editing::model::CameraKeyframeMode;

void publishCameraFeedback(
    ports::IReplayBackend&     backend,
    CameraMode                 mode,
    bool                       followingRecorder,
    ports::AudioListenerSample listener
) {
    listener.followingRecorder = followingRecorder;
    auto const policy          = playback::core::replay::evaluateCameraModeSubjectPolicy(mode);
    backend.setFollowingRecorder(followingRecorder, followingRecorder && policy.hideSubject);
    backend.setAudioListenerSample(listener);
}

} // namespace

ReplayEngine::ReplayEngine(ports::IReplayBackend& backend) : mBackend(backend) {}

void ReplayEngine::publishDispatch(bool newSession) {
    if (newSession) mLastLifecycleTick = std::chrono::steady_clock::now();
    auto  next                     = std::make_shared<PublishedDispatchSnapshot>();
    auto& d                        = *mDispatch;
    next->isOpen                   = d.isOpen();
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
    if (next->isOpen) {
        next->players            = d.replayPlayers();
        next->entities           = d.replayEntities();
        next->worldEntities      = d.snapshotWorldEntities();
        auto& poses              = *next->poses;
        poses.mRoster            = d.mRoster;
        poses.mHasLatestPose     = d.mHasLatestPose;
        poses.mLatestPose        = d.mLatestPose;
        poses.mEntityPoses       = d.mEntityPoses;
        poses.mPlayerUuidChoices = d.mPlayerUuidChoices;
        std::swap(static_cast<EntityPoseHistory&>(poses.mPoseHistory), static_cast<EntityPoseHistory&>(d.mPoseHistory));
    }
    std::shared_ptr<PublishedDispatchSnapshot const> retired;
    {
        std::lock_guard lock(mMutex);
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

ReplayEngine::~ReplayEngine() {
    std::lock_guard owner(mArchiveOwnerMutex);
    mActive.store(false, std::memory_order_release);
    audio::external::stopPreview();
    audio::preview::reset();
    mDispatch->close();
}

void ReplayEngine::attachExportService(exporting::ReplayExportService* service) noexcept { mExportService = service; }

void ReplayEngine::setLegacyReplayLoader(LegacyReplayLoaderFn fn) {
    std::lock_guard lock(mMutex);
    mLegacyLoader = std::move(fn);
}

void ReplayEngine::setSaveLayoutPreferencesCallback(SaveLayoutPreferencesFn fn) {
    std::lock_guard lock(mMutex);
    mSaveLayoutFn = std::move(fn);
}

void ReplayEngine::sweepOrphanWorldsIfIdle() { mBackend.sweepOrphanWorldsIfIdle(); }

void ReplayEngine::enterLiveSession() {
    std::lock_guard owner(mArchiveOwnerMutex);
    if (isReplayWorldTransitioning()) {
        return;
    }

    if (!mActive.load(std::memory_order_acquire)) {
        mLiveWorldExitPending.store(false, std::memory_order_release);
    }
    ports::LivePose const                   livePose     = readBackendLivePose(mBackend);
    std::vector<ports::WorldEntitySnapshot> liveEntities = mBackend.queryWorldEntities();
    std::string const                       gameVer      = ports::platformHost().currentGameVersion();
    int const                               protoVer     = ports::platformHost().currentProtocolVersion();

    bool resetLifecycle = false;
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
                ports::ReplayPlayerInfo{
                    .uuid     = {},
                    .name     = "Recorder",
                    .recorder = true,
                    .present  = true,
                }
            );
            liveData.entities.push_back(
                ports::ReplayEntityInfo{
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
            mLastNotifiedPaused      = mClock.isPaused();
            mFullscreenNativeControl = false;
            mCamera.reset();
            mCamera.seedFreeCamera(s0.x, s0.y, s0.z, s0.yaw, s0.pitch, s0.fov);
            mSeekPending.store(false, std::memory_order_release);
            mActive.store(true, std::memory_order_release);
            resetLifecycle = true;
        } else if (livePose.valid) {
            mCamera.syncFreeCameraFromLivePose(livePose);
        }

        mCachedLiveEntities = std::move(liveEntities);
        syncAtomicsLocked();
    }

    if (resetLifecycle) mBackend.resetWorldLifecycle();
}

void ReplayEngine::exitLiveSession() { requestStop(); }

void ReplayEngine::notifyLiveWorldExited() noexcept { mLiveWorldExitPending.store(true, std::memory_order_release); }

bool ReplayEngine::start(std::filesystem::path const& filePath) {
    std::lock_guard owner(mArchiveOwnerMutex);
    if (filePath.empty() || isReplayWorldTransitioning()) {
        return false;
    }

    LegacyReplayLoaderFn legacyLoader;
    {
        std::lock_guard lock(mMutex);
        legacyLoader = mLegacyLoader;
    }

    std::string const runtimeGameVer  = ports::platformHost().currentGameVersion();
    int const         runtimeProtoVer = ports::platformHost().currentProtocolVersion();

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
        archiveOpened = staged->open(ports::zipArchive(), filePath, runtimeGameVer, runtimeProtoVer, &archiveErr)
                     && staged->isOpen();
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
        auto const archiveCtx = readArchiveContext(*staged, filePath, &spec);
        if (!archiveCtx || !mBackend.onArchiveOpened(*archiveCtx, &archiveErr)) return false;
        hasServerPacks = archiveCtx->hasServerResourcePacks;
    }

    if (!archiveOpened) {
        if (!legacyLoader || !isLegacyReplayArchive(filePath)) {
            ports::logWarn(
                "ReplayEngine: failed to open archive {}: {}",
                util::pathToUtf8(filePath),
                archiveErr.empty() ? "unknown error" : archiveErr
            );
            return false;
        }

        std::string legacyErr;
        if (!legacyLoader(filePath, legacyData, legacyErr, runtimeGameVer, runtimeProtoVer)) {
            ports::logWarn(
                "ReplayEngine: failed to load replay {}: {}",
                util::pathToUtf8(filePath),
                legacyErr.empty() ? archiveErr : legacyErr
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

    if (archiveOpened) {
        mBackend.setPacketCaptureEnabled(false);
    }

    bool const disablePacks = hasServerPacks && ports::platformHost().withConfigLock([](auto const& config) {
        return config.replay.disableServerResourcePacks;
    });
    if (archiveOpened && hasServerPacks && !disablePacks) {
        spec.replayFile = filePath;
    }

    std::string worldErr;
    if (!mBackend.enterReplayWorld(spec, &worldErr)) {
        ports::logWarn(
            "ReplayEngine: enterReplayWorld failed for {}: {}",
            util::pathToUtf8(filePath),
            worldErr.empty() ? "unknown error" : worldErr
        );
        mDispatch->close();
        publishDispatch();
        if (exportPhase() != ReplayExportTimelinePhase::Inactive) mBackend.cancelSeekDrain();
        std::lock_guard lock(mMutex);
        clearSessionStateLocked();
        return false;
    }

    mDispatch = std::move(staged);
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
        mFrameFailureHandled          = false;
        mPreviewPlayheadTick          = 0;
        mActiveSeekTarget             = -1;
        mLastNotifiedPaused           = mClock.isPaused();
        mClientTickSeekWindowEntered  = false;
        mClientTickBulkCatchUpActive  = false;
        mClientTickWorldReadyNotified = false;
        mPreviewPlayheadTickAtomic.store(0, std::memory_order_release);
        mFullscreenNativeControl = false;
        mSnapshotPrimed          = false;
        mPendingSeekTick.reset();
        mCamera.reset();
        mCamera.seedFreeCamera(camX, camY, camZ, camYaw, camPitch, camFov);
        mSeekPending.store(false, std::memory_order_release);
        mActive.store(true, std::memory_order_release);
        syncAtomicsLocked();
    }

    auto const ws = mBackend.worldState();
    {
        std::lock_guard lock(mMutex);
        mSawWorldActive = ws.active || ws.transitioning || ws.joined || ws.ready;
    }

    // Keep the simulation running until the world can accept its initial snapshot.
    bool pauseSimulation = false;
    if (ws.ready) {
        bool callWorldReady = false;
        bool doPrime        = false;
        {
            std::lock_guard lock(mMutex);
            auto const      caps = mBackend.capabilities();
            if (caps.usesClientTickLoop && !mClientTickWorldReadyNotified) {
                mClientTickWorldReadyNotified = true;
                callWorldReady                = true;
            }
            // Frame-driven screen previews must pass the snapshot gate even if the world is ready immediately.
            if (archiveOpened && mDispatch->isOpen() && !mSnapshotPrimed
                && (caps.usesClientTickLoop || !caps.supportsScreenPreview)) {
                doPrime = true;
            }
        }
        if (callWorldReady) {
            mBackend.onWorldReady();
            ports::logInfo("Replay ready at tick {} ({})", getCurrentTick(), isPaused() ? "paused" : "playing");
        }
        if (doPrime) {
            std::string snapErr;
            bool const  primed =
                mutateDispatch([&](auto& dispatch) { return dispatch.primeInitialSnapshot(mBackend, &snapErr); });
            if (!primed) {
                failReplaySession(snapErr.empty() ? "Failed to prime initial snapshot" : snapErr);
                if (mActive.load(std::memory_order_acquire)) stopOwned();
                return false;
            } else {
                std::lock_guard lock(mMutex);
                mSnapshotPrimed = true;
                mClock.setCurrentAndAppliedTick(mDispatch->appliedTick());
                pauseSimulation      = mClock.isPaused();
                mPreviewPlayheadTick = mClock.currentTick();
                mClientTickClock.markTickAdvanced(std::chrono::steady_clock::now());
                if (auto const pose = sampleEntityAnchorLocked(ReplaySampleTime{0, 1}, {})) {
                    mCamera.seedFreeCamera(pose->x, pose->y, pose->z, pose->yaw, pose->pitch, pose->fov);
                }
                syncAtomicsLocked();
            }
        }
    }

    mBackend.setSimulationPaused(pauseSimulation);
    mBackend.setSimulationTimeScale(1.0f);
    return true;
}

void ReplayEngine::requestStop() {
    std::lock_guard owner(mArchiveOwnerMutex);
    stopOwned();
}

void ReplayEngine::stopOwned() {
    if (exportPhase() != ReplayExportTimelinePhase::Inactive) mBackend.cancelSeekDrain();
    mDispatch->close();
    publishDispatch();
    {
        std::lock_guard lock(mMutex);
        clearSessionStateLocked();
    }

    audio::external::stopPreview();
    audio::preview::reset();

    publishCameraFeedback(mBackend, CameraMode::Interpolated, false, {});
    mBackend.clearCameraOverride();
    mBackend.setThirdPerson(false);
    mBackend.setSimulationPaused(false);
    mBackend.setSimulationTimeScale(1.0f);
    mBackend.setHudHidden(false);
    mBackend.leaveReplayWorld();
}

bool ReplayEngine::requestReloadCurrentReplay(int restoreTick) {
    std::lock_guard       owner(mArchiveOwnerMutex);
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
        wasPacketReplay   = mDispatch->isOpen();
        legacyLoader      = mLegacyLoader;
        currentTotalTicks = mClock.totalTicks();
    }

    if (mBackend.capabilities().supportsAsyncWorldReload) {
        int const clampedTick = std::clamp(restoreTick, 0, std::max(0, currentTotalTicks));
        stopOwned();
        return mBackend.schedulePendingReload(targetPath, clampedTick);
    }

    std::string const runtimeGameVer  = ports::platformHost().currentGameVersion();
    int const         runtimeProtoVer = ports::platformHost().currentProtocolVersion();

    if (wasPacketReplay) {
        auto staged                    = std::make_unique<ReplayArchiveDispatch>();
        staged->mPoseHistory.recording = true;
        std::string openErr;
        if (!staged->open(ports::zipArchive(), targetPath, runtimeGameVer, runtimeProtoVer, &openErr)
            || !staged->isOpen()) {
            ports::logWarn("ReplayEngine: archive reload failed for {}: {}", util::pathToUtf8(targetPath), openErr);
            return false;
        }

        int const  totalTicks  = std::max(1, staged->schedule().totalTicks());
        int const  clampedTick = std::clamp(restoreTick, 0, std::max(0, totalTicks));
        auto const archiveCtx  = readArchiveContext(*staged, targetPath);
        if (!archiveCtx) return false;
        bool const hasServerPacks = archiveCtx->hasServerResourcePacks;
        bool const disablePacks   = ports::platformHost().withConfigLock([](auto const& config) {
            return config.replay.disableServerResourcePacks;
        });
        auto const packPath       = hasServerPacks && !disablePacks ? targetPath : std::filesystem::path{};
        if (!mBackend.onArchiveOpened(*archiveCtx, &openErr)
            || !mBackend.reloadReplayResourcePacks(packPath, &openErr)) {
            return false;
        }
        mBackend.clearPendingDispatches();
        std::string snapErr;
        if (!staged->primeInitialSnapshot(mBackend, &snapErr)) {
            ports::logWarn(
                "ReplayEngine: reload primeInitialSnapshot failed: {}",
                snapErr.empty() ? "unknown error" : snapErr
            );
            return false;
        }

        if (clampedTick > 0 && !staged->hasDeferredSnapshot()) {
            std::string seekErr;
            if (!staged->seekToTick(clampedTick, mBackend, &seekErr)) {
                ports::logWarn(
                    "ReplayEngine: reload seekToTick({}) failed: {}",
                    clampedTick,
                    seekErr.empty() ? "unknown error" : seekErr
                );
                // Priming already replaced the world underneath the old playhead.
                stopOwned();
                return false;
            }
        }

        mDispatch = std::move(staged);
        publishDispatch(true);
        std::unique_lock lock(mMutex);
        mReplayHasServerResourcePacks          = hasServerPacks;
        mLoadedWithServerResourcePacksDisabled = hasServerPacks && disablePacks;
        mPendingSeekTick.reset();
        mTickBeforePendingSeek.reset();
        mActiveSeekTarget = -1;
        mSeekPending.store(false, std::memory_order_release);
        mSnapshotPrimed    = true;
        bool const pending = clampedTick > 0 && (mDispatch->hasDeferredSnapshot() || mDispatch->hasInterruptedTick());
        if (pending) {
            mFrameSeekOptions     = {};
            mActiveSeekTarget     = clampedTick;
            mActivePauseOnLanding = mClock.isPaused();
            mSeekPending.store(true, std::memory_order_release);
        }
        int const  landedTick = mDispatch->appliedTick();
        bool const paused     = mClock.isPaused();
        mClock.setTotalTicks(totalTicks);
        mClock.seek(pending ? clampedTick : landedTick);
        mClock.setAppliedTick(landedTick);
        mRecordedGameVersion = mDispatch->meta().gameVersion.empty() ? runtimeGameVer : mDispatch->meta().gameVersion;
        mCompatibilityReport = mPublishedSnapshot->compatibilityReport;
        mPreviewPlayheadTick = pending ? clampedTick : landedTick;

        if (auto const pose = sampleEntityAnchorLocked(ReplaySampleTime{clampedTick, 1}, {})) {
            mCamera.seedFreeCamera(pose->x, pose->y, pose->z, pose->yaw, pose->pitch, pose->fov);
        } else {
            auto const seed = computeSafeSpawnAndInitialCamera(mPublishedSnapshot->initialCameraPose);
            mCamera.seedFreeCamera(seed.camX, seed.camY, seed.camZ, seed.camYaw, seed.camPitch, seed.camFov);
        }

        syncAtomicsLocked();
        lock.unlock();
        if (clampedTick > 0 && !pending) {
            mSeekFinishCount.fetch_add(1, std::memory_order_release);
            mBackend.onSeekFinished(landedTick, !paused);
            mBackend.syncPreviewAfterSeek();
        }
        return true;
    }

    if (!legacyLoader || !isLegacyReplayArchive(targetPath)) {
        return false;
    }

    LegacyReplayData reloaded;
    std::string      err;
    if (!legacyLoader(targetPath, reloaded, err, runtimeGameVer, runtimeProtoVer)) {
        ports::logWarn(
            "ReplayEngine: reload failed for {}: {}",
            util::pathToUtf8(targetPath),
            err.empty() ? "unknown error" : err
        );
        return false;
    }

    mLastLifecycleTick = std::chrono::steady_clock::now();
    std::lock_guard lock(mMutex);
    mLegacyData          = std::move(reloaded);
    mHasLegacyData       = true;
    int const totalTicks = std::max(0, mLegacyData.totalTicks);
    int const clamped    = std::clamp(restoreTick, 0, std::max(0, totalTicks));
    mPendingSeekTick.reset();
    mSeekPending.store(false, std::memory_order_release);
    mClock.setTotalTicks(totalTicks);
    mClock.setCurrentAndAppliedTick(clamped);
    mRecordedGameVersion = mLegacyData.gameVersion.empty() ? runtimeGameVer : mLegacyData.gameVersion;
    mCompatibilityReport = mLegacyData.compatibility;

    if (!mLegacyData.samples.empty()) {
        auto const pose = interpolateLegacySamples(mLegacyData.samples, static_cast<double>(clamped));
        mCamera.seedFreeCamera(pose.x, pose.y, pose.z, pose.yaw, pose.pitch, pose.fov);
    }

    syncAtomicsLocked();
    return true;
}

void ReplayEngine::queueExportSeekLocked(int tick, bool forceSnapshot) {
    mLifecycleResetRequested.store(true, std::memory_order_relaxed);
    int const maxTick = std::max(0, mClock.totalTicks());
    int const clamped = std::clamp(tick, 0, maxTick);
    if (mPublishedSnapshot->isOpen) {
        mPendingSeekTick       = clamped;
        mPendingPauseOnLanding = true;
        mSeekPending.store(true, std::memory_order_release);
        // Sticky until the seek is consumed: a preview seek queued afterwards must not rebuild a snapshot.
        if (forceSnapshot) mExportForceSnapshot = true;
    } else {
        mPendingSeekTick.reset();
        mTickBeforePendingSeek.reset();
        mClock.setCurrentAndAppliedTick(clamped);
        mSeekPending.store(false, std::memory_order_release);
        mExportForceSnapshot = false;
    }
    syncAtomicsLocked();
}

ports::MutationGateStatus ReplayEngine::gateSnapshotMutation(std::string_view failure) {
    auto const gate = mBackend.prepareMutationForSnapshot();
    if (gate == ports::MutationGateStatus::Failed) failReplaySession(failure);
    return gate;
}

ports::MutationGateStatus ReplayEngine::gatePendingChunkBoundarySnapshot() {
    {
        std::lock_guard lock(mMutex);
        if (mPendingSeekTick.has_value() || !mDispatch || !mDispatch->hasPendingChunkBoundary()
            || !mDispatch->nextChunkForcesSnapshot()) {
            return ports::MutationGateStatus::Ready;
        }
    }
    return gateSnapshotMutation("Backend failed to prepare mutation for chunk boundary snapshot");
}

bool ReplayEngine::consumePendingSeek(bool exportActive) {
    std::optional<bool> pauseNotify;
    auto const          caps          = mBackend.capabilities();
    bool const          screenPreview = !caps.usesClientTickLoop && caps.supportsScreenPreview;
    int                 worldTarget   = 0;
    {
        std::unique_lock lock(mMutex);
        if (!mPendingSeekTick.has_value() || !mDispatch->isOpen()) return true;
        int const target = *mPendingSeekTick;
        worldTarget      = exportActive ? target : mClock.worldTargetTickForPlayhead(target);
        if (screenPreview) {
            bool const fastForward = worldTarget >= mDispatch->currentTick();
            lock.unlock();
            auto const gate = mBackend.prepareMutationForSeek(worldTarget, fastForward);
            if (gate == ports::MutationGateStatus::Wait) return true;
            lock.lock();
            if (mPendingSeekTick != target || !mDispatch->isOpen()) return true;
            if (gate == ports::MutationGateStatus::Failed) {
                lock.unlock();
                failReplaySession("Backend failed to prepare mutation for seek");
                return false;
            }
        }
        // Keep the original seek policy across deferred snapshots and interrupted ticks.
        mFrameSeekOptions = ReplayArchiveDispatch::SeekOptions{
            .forceSnapshot = mExportForceSnapshot,
            .exportSeek    = mExport.seekRequested(),
        };
        if (!exportActive && mClock.currentTick() != target) mClock.seek(target);
        mPendingSeekTick.reset();
        mTickBeforePendingSeek.reset();
        mExportForceSnapshot  = false;
        mActiveSeekTarget     = worldTarget;
        mActivePauseOnLanding = exportActive || mPendingPauseOnLanding;
        if (worldTarget != mDispatch->currentTick() || mFrameSeekOptions.forceSnapshot) mClock.setPaused(true);
        pauseNotify = takePauseNotificationLocked();
    }
    if (pauseNotify) mBackend.onPausedChanged(*pauseNotify);
    return executeFrameSeek(worldTarget, exportActive);
}

bool ReplayEngine::executeFrameSeek(int worldTarget, bool exportActive) {
    mLastLifecycleTick = std::chrono::steady_clock::now();
    std::string seekErr;
    bool const  ok = mDispatch->seekToTick(worldTarget, mBackend, mFrameSeekOptions, &seekErr);
    publishDispatch();
    if (!ok) {
        failReplaySession(seekErr.empty() ? "Failed to seek replay" : seekErr);
        return false;
    }
    {
        std::lock_guard lock(mMutex);
        if (mDispatch->hasDeferredSnapshot() || mDispatch->hasInterruptedTick()) {
            mClock.setAppliedTick(mDispatch->appliedTick());
            mSeekPending.store(true, std::memory_order_release);
            syncAtomicsLocked();
            return true;
        }
    }
    finishFrameSeek(exportActive);
    return true;
}

void ReplayEngine::finishFrameSeek(bool exportActive) {
    std::optional<bool> pauseNotify;
    int                 landedTick;
    bool                resumeAfterSeek;
    {
        std::lock_guard lock(mMutex);
        mActiveSeekTarget = -1;
        landedTick        = mDispatch->appliedTick();
        if (exportActive) {
            mClock.setCurrentAndAppliedTick(landedTick);
            mExport.clearSeekRequested();
        } else if (mClock.worldTargetTickForPlayhead(mClock.currentTick()) != mClock.currentTick()) {
            mClock.setAppliedTick(landedTick);
        } else {
            mClock.setCurrentAndAppliedTick(landedTick);
        }
        mClock.setPaused(exportActive || mActivePauseOnLanding);
        pauseNotify     = takePauseNotificationLocked();
        resumeAfterSeek = !mClock.isPaused();
        mSeekPending.store(mPendingSeekTick.has_value(), std::memory_order_release);
        syncAtomicsLocked();
    }
    if (pauseNotify) mBackend.onPausedChanged(*pauseNotify);
    mSeekFinishCount.fetch_add(1, std::memory_order_release);
    mBackend.onSeekFinished(landedTick, resumeAfterSeek);
    mBackend.syncPreviewAfterSeek();
}

uint64_t ReplayEngine::seekFinishCount() const noexcept { return mSeekFinishCount.load(std::memory_order_acquire); }

ObserverRenderSnapshot ReplayEngine::observerRenderSnapshot() const {
    std::lock_guard lock(mMutex);
    return mObserverRenderSnapshot;
}

bool ReplayEngine::checkWorldLifecycleOwned(ports::ReplayWorldState const& ws) {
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
                mObserverRenderSnapshot   = {};
                bool const alreadyHandled = mFrameFailureHandled;
                if (mExport.phase() != ReplayExportTimelinePhase::Inactive) {
                    cancelExportSeek = !alreadyHandled;
                    mExportFailed    = true;
                    mPendingSeekTick.reset();
                    mTickBeforePendingSeek.reset();
                    mActiveSeekTarget = -1;
                    mSeekPending.store(false, std::memory_order_release);
                    syncAtomicsLocked();
                } else {
                    clearSessionStateLocked();
                    mFrameFailureHandled = alreadyHandled;
                    worldDroppedToIdle   = true;
                }
                firstFailure = !std::exchange(mFrameFailureHandled, true);
            } else if (ws.active || ws.transitioning || ws.joined || ws.ready) {
                mSawWorldActive = true;
            } else if (mSawWorldActive) {
                cancelExportSeek = mExport.phase() != ReplayExportTimelinePhase::Inactive;
                clearSessionStateLocked();
                worldDroppedToIdle = true;
            }
        }
        if (cancelExportSeek) mBackend.cancelSeekDrain();
        if (worldDroppedToIdle) {
            mDispatch->close();
            publishDispatch();
            audio::external::stopPreview();
            audio::preview::reset();
            mBackend.clearCameraOverride();
            mBackend.setThirdPerson(false);
            mBackend.setSimulationPaused(false);
            mBackend.setSimulationTimeScale(1.0f);
            mBackend.setHudHidden(false);
        }
        if (firstFailure) mBackend.onSessionFailure("Replay world failed");
        if (ws.failed || worldDroppedToIdle) {
            publishCameraFeedback(mBackend, CameraMode::Interpolated, false, {});
            return false;
        }
    }
    return true;
}

void ReplayEngine::updateControlPlane() {
    std::unique_lock owner(mArchiveOwnerMutex);
    // Launch, dimension polling and teardown must run even when there is no client tick.
    auto const now     = std::chrono::steady_clock::now();
    auto const elapsed = std::chrono::duration<float>(now - std::exchange(mLastLifecycleTick, now)).count();
    // A seek starts a new settlement window. Discard excess stall time rather than carrying it forward.
    bool const reset = mLifecycleResetRequested.exchange(false, std::memory_order_relaxed);
    // Cleanup can synchronously restart the session via start(), which takes archive ownership.
    owner.unlock();
    mBackend.tickWorldLifecycle(reset ? 0.0f : std::clamp(elapsed, 0.0f, 0.25f));
    owner.lock();
    auto const ws = mBackend.worldState();
    if (!checkWorldLifecycleOwned(ws) || !mActive.load(std::memory_order_acquire)) return;
    bool const waiting = mBackend.isWaitingForScreenClose();
    {
        std::lock_guard lock(mMutex);
        mObserverRenderSnapshot.waitingForScreenClose = waiting;
    }
    if (!ws.ready || !ws.networkReady || ws.dimensionTransitionPending || waiting) return;
    if (ws.readerBoundaryPending || mBackend.chunkInjectionHoldsReplay()) {
        auto const deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(4);
        if (mBackend.drainPendingInjection(deadline, isExportSeekRequested()) == ports::InjectionDrainStatus::Failed) {
            failReplaySession("Chunk injection failed");
        }
    }
}

void ReplayEngine::tickFrame(float dtSeconds) {
    std::lock_guard owner(mArchiveOwnerMutex);
    mLifecycleResetRequested.store(false, std::memory_order_relaxed);
    mLastLifecycleTick = std::chrono::steady_clock::now();
    mBackend.tickWorldLifecycle(dtSeconds);
    auto const ws = mBackend.worldState();
    if (!checkWorldLifecycleOwned(ws)) return;
    bool const activeBeforeCheck = mActive.load(std::memory_order_acquire);
    bool const liveSession       = mLiveSessionAtomic.load(std::memory_order_acquire);

    if (!activeBeforeCheck || (!liveSession && !ws.ready)) {
        ReplayCameraController::FrameCameraOutput camOut{};
        {
            std::lock_guard lock(mMutex);
            mObserverRenderSnapshot = {};
            camOut = mCamera.evaluateFrame(false, false, std::nullopt, std::nullopt, {}, ports::LivePose{});
        }
        if (camOut.clearOverride) {
            mBackend.clearCameraOverride();
        }
        if (activeBeforeCheck || isActive()) {
            audio::preview::update(isActive(), isPaused(), isSeekPending(), isExportActive());
        }
        return;
    }

    ports::LivePose const livePose = readBackendLivePose(mBackend);

    // Seek and step run outside the lock. An export timeline never lets wall time move the playhead.
    auto const caps         = mBackend.capabilities();
    bool       exportActive = false;
    {
        std::lock_guard lock(mMutex);
        exportActive =
            mActive.load(std::memory_order_acquire) && mExport.phase() != ReplayExportTimelinePhase::Inactive;
    }
    bool const          seekDrainPending = mBackend.isSeekDrainPending();
    bool                pauseSimulation  = false;
    bool                pausedAtEnd      = false;
    std::optional<bool> pauseNotify;
    {
        std::unique_lock lock(mMutex);
        bool const       isArchiveReplay = mDispatch->isOpen();
        bool const       isLive          = mLiveSession;

        if (!isLive && isArchiveReplay && !mSnapshotPrimed) {
            std::string snapErr;
            lock.unlock();
            if (gateSnapshotMutation("Backend failed to prepare mutation for snapshot")
                != ports::MutationGateStatus::Ready) {
                return;
            }
            bool const primed =
                mutateDispatch([&](auto& dispatch) { return dispatch.primeInitialSnapshot(mBackend, &snapErr); });
            if (!primed) {
                failReplaySession(snapErr.empty() ? "Failed to prime initial snapshot" : snapErr);
                return;
            }
            lock.lock();
            pauseSimulation = mClock.isPaused();
            mSnapshotPrimed = true;

            if (auto const pose = sampleEntityAnchorLocked(ReplaySampleTime{mClock.currentTick(), 1}, {})) {
                mCamera.seedFreeCamera(pose->x, pose->y, pose->z, pose->yaw, pose->pitch, pose->fov);
            } else {
                auto const seed = computeSafeSpawnAndInitialCamera(mPublishedSnapshot->initialCameraPose);
                mCamera.seedFreeCamera(seed.camX, seed.camY, seed.camZ, seed.camYaw, seed.camPitch, seed.camFov);
            }
        }

        if (isArchiveReplay) {
            bool const deferred = mDispatch->hasDeferredSnapshot();
            if (deferred || mDispatch->hasInterruptedTick()) {
                if (!ws.dimensionTransitionPending) {
                    lock.unlock();
                    std::string error;
                    bool        ok = true;
                    if (deferred) {
                        if (gateSnapshotMutation("Backend failed to prepare mutation for snapshot")
                            != ports::MutationGateStatus::Ready) {
                            return;
                        }
                        ok = mutateDispatch([&](auto& dispatch) {
                            return dispatch.flushDeferredSnapshot(mBackend, &error);
                        });
                    }
                    lock.lock();
                    int const activeTarget = mActiveSeekTarget;
                    lock.unlock();
                    if (ok && activeTarget >= 0) {
                        ok = mDispatch->resumeSeekToTick(activeTarget, mBackend, mFrameSeekOptions, &error);
                        publishDispatch();
                    } else if (ok && !deferred) {
                        ok = mutateDispatch([&](auto& dispatch) {
                            return dispatch.stepTicks(1, mBackend, false, &error);
                        });
                    }
                    if (!ok) {
                        failReplaySession(error.empty() ? "Failed to resume replay dispatch" : error);
                        return;
                    }
                    lock.lock();
                    if (activeTarget >= 0 && !mDispatch->hasDeferredSnapshot() && !mDispatch->hasInterruptedTick()) {
                        lock.unlock();
                        finishFrameSeek(exportActive);
                        lock.lock();
                    } else if (activeTarget < 0
                               && mClock.worldTargetTickForPlayhead(mClock.currentTick()) == mClock.currentTick()) {
                        mClock.setCurrentAndAppliedTick(mDispatch->appliedTick());
                    } else {
                        mClock.setAppliedTick(mDispatch->appliedTick());
                    }
                }
            } else if (mPendingSeekTick.has_value()) {
                lock.unlock();
                if (!consumePendingSeek(exportActive)) return;
                lock.lock();
            } else if (!exportActive && !ws.dimensionTransitionPending && !seekDrainPending) {
                auto const plan               = mClock.planFrameAdvance(dtSeconds, 20);
                int        committedSteps     = 0;
                bool       dispatchReachedEnd = false;
                if (plan.worldSteps > 0) {
                    std::string stepErr;
                    lock.unlock();
                    if (gatePendingChunkBoundarySnapshot() != ports::MutationGateStatus::Ready) return;
                    if (!mutateDispatch([&](auto& dispatch) {
                            while (committedSteps < plan.worldSteps) {
                                int stepped = 0;
                                if (!dispatch.stepTicks(1, mBackend, false, &stepErr, &stepped, &dispatchReachedEnd)) {
                                    return false;
                                }
                                if (!stepped) break;
                                ++committedSteps;
                                // Commit the prefix now; the next frame gates the boundary before crossing it.
                                if (dispatch.hasPendingChunkBoundary() && dispatch.nextChunkForcesSnapshot()) break;
                            }
                            return true;
                        })) {
                        failReplaySession(stepErr.empty() ? "Failed to advance replay" : stepErr);
                        return;
                    }
                    lock.lock();
                }
                auto adv    = mClock.commitFrameAdvance(dtSeconds, 20, committedSteps, dispatchReachedEnd);
                pausedAtEnd = adv.reachedEnd;
                if (mClock.isPaused() && keyframe::hasActiveFreezeTrack(mClock.freezeTrack())) {
                    int const desiredWorld = mClock.worldTargetTickForPlayhead(mClock.currentTick());
                    if (desiredWorld != mDispatch->currentTick()) adv.worldSeekTarget = desiredWorld;
                }
                if (adv.worldSeekTarget && !mPendingSeekTick) {
                    // Queue the playhead so a waiting screen mutation can retry the same mapped seek next frame.
                    mTickBeforePendingSeek = mDispatch->appliedTick();
                    mPendingSeekTick       = mClock.currentTick();
                    mPendingPauseOnLanding = mClock.isPaused();
                    mClock.setAppliedTick(mDispatch->appliedTick());
                    mSeekPending.store(true, std::memory_order_release);
                    lock.unlock();
                    if (!consumePendingSeek(false)) return;
                    lock.lock();
                }
            }
        } else {
            if (mPendingSeekTick.has_value()) {
                int const target = *mPendingSeekTick;
                mPendingSeekTick.reset();
                mTickBeforePendingSeek.reset();
                mClock.setCurrentAndAppliedTick(target);
                mClock.setPaused(mPendingPauseOnLanding);
                mSeekPending.store(false, std::memory_order_release);
            } else if (!exportActive) {
                pausedAtEnd = mClock.advanceFrame(dtSeconds, 20).reachedEnd;
            }
        }

        syncAtomicsLocked();
        pauseNotify = takePauseNotificationLocked();
    }
    auto const camOut = evaluateCameraPresentation(livePose);
    if (pauseSimulation || pausedAtEnd) {
        mBackend.setSimulationPaused(true);
    }
    if (pauseNotify) mBackend.onPausedChanged(*pauseNotify);

    if (!exportActive) {
        if (camOut.clearOverride) {
            mBackend.clearCameraOverride();
        }
        if (camOut.setThirdPerson) {
            mBackend.setThirdPerson(camOut.thirdPersonValue);
        }
        if (camOut.applyOverride) {
            mBackend.setObserverPose(
                keyframe::CameraRenderState{camOut.x, camOut.y, camOut.z, camOut.yaw, camOut.pitch, 0.0f, camOut.fov}
            );
        }
    }
    if (!caps.usesClientTickLoop) mBackend.afterReplayTickAdvanced(false);
    audio::preview::update(isActive(), isPaused(), isSeekPending(), isExportActive());
}

void ReplayEngine::evaluateCameraPresentation() {
    std::lock_guard owner(mArchiveOwnerMutex);
    if (!isReplayWorldReady()) {
        bool const      waiting = mBackend.isWaitingForScreenClose();
        std::lock_guard lock(mMutex);
        mObserverRenderSnapshot                       = {};
        mObserverRenderSnapshot.waitingForScreenClose = waiting;
        return;
    }
    evaluateCameraPresentation(readBackendLivePose(mBackend));
}

ReplayCameraController::FrameCameraOutput ReplayEngine::evaluateCameraPresentation(ports::LivePose const& livePose) {
    auto const             caps = mBackend.capabilities();
    ObserverRenderSnapshot render;
    render.bindingRevision       = entityBindingRevision();
    render.waitingForScreenClose = mBackend.isWaitingForScreenClose();
    ReplayCameraController::FrameCameraOutput camOut{};
    CameraMode                                effectiveMode = CameraMode::Interpolated;
    ports::AudioListenerSample                listener{livePose.x, livePose.y, livePose.z, livePose.valid};
    auto const                                partial = caps.usesClientTickLoop ? previewPartialTick() : 0.0f;
    {
        std::unique_lock lock(mMutex);
        auto const       camSampleTime = caps.usesClientTickLoop
                                           ? ReplayPlaybackClock::cameraSample(mPreviewPlayheadTick, partial)
                                           : mClock.cameraRenderSampleTime(true);
        auto const       entityTime    = caps.usesClientTickLoop
                                           ? ReplayPlaybackClock::entitySample(mClock.appliedTick(), partial)
                                           : mClock.entityRenderSampleTime(true);
        auto             resolveFollow = [&](std::string const& choice) {
            // Only the owned dispatch knows whether the empty recorder choice is bound.
            render.effectiveSubjectId = mDispatch->resolveSubjectRawId(choice);
            render.followingRecorder = choice.empty() || render.effectiveSubjectId == protocol::kRecordedPlayerUniqueId;
            if (entityTime) render.eyeAnchor = sampleEntityAnchorLocked(*entityTime, choice);
        };
        bool const exportActive = mExport.phase() != ReplayExportTimelinePhase::Inactive;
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
            ReplayCameraController::PreSampledPreview preSampledPreview{};
            std::string                               previewSubject;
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

            bool const manualFollow    = mCamera.isFollowingRecordedPlayer();
            auto const effectiveChoice = manualFollow ? mCamera.effectiveSubjectChoice() : std::move(previewSubject);
            if (manualFollow) {
                auto const policy =
                    playback::core::replay::evaluateFollowSubjectPolicy(manualFollow, mCamera.isFollowThirdPerson());
                effectiveMode = policy.thirdPerson ? CameraMode::ThirdPerson : CameraMode::FirstPerson;
            } else if (!mCamera.wantsPreviewTimelineSample()) {
                effectiveMode = CameraMode::Interpolated;
            }
            if (effectiveMode != CameraMode::Interpolated) {
                resolveFollow(effectiveChoice);
            }

            camOut = mCamera.evaluateFrame(
                true,
                mLiveSession,
                camSampleTime,
                render.eyeAnchor,
                [this, &render](ReplaySampleTime const& time, std::string const& choice) {
                    render.eyeAnchor = sampleEntityAnchorLocked(time, choice);
                    return render.eyeAnchor;
                },
                livePose,
                preSampledPreview,
                [this, &lock](auto const& anchor, auto const& target) {
                    lock.unlock();
                    auto const clipped = mBackend.clipCameraRay(anchor, target);
                    lock.lock();
                    return clipped;
                },
                render.effectiveSubjectId
            );
            if (camOut.applyOverride) {
                listener               = {camOut.x, camOut.y, camOut.z, true};
                render.evaluatedCamera = keyframe::CameraRenderState{
                    camOut.x,
                    camOut.y,
                    camOut.z,
                    camOut.yaw,
                    camOut.pitch,
                    0.0f,
                    camOut.fov
                };
            }
            if (mPendingObserverPark && effectiveMode == CameraMode::Interpolated) {
                render.parkPending     = true;
                render.evaluatedCamera = mPendingObserverPark;
                if (!render.waitingForScreenClose) mPendingObserverPark.reset();
            }
        }
        render.followViewActive = effectiveMode != CameraMode::Interpolated;
        render.thirdPerson      = playback::core::replay::evaluateCameraModeSubjectPolicy(effectiveMode).thirdPerson;
        mObserverRenderSnapshot = render;
    }
    publishCameraFeedback(mBackend, effectiveMode, render.followingRecorder, listener);
    return camOut;
}

void ReplayEngine::setFullscreenNativeControl(bool enabled, bool suppressTimelinePreview) noexcept {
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
        mBackend.setSimulationPaused(enabled ? false : paused);
    }
}

bool ReplayEngine::isReplayWorldTransitioning() const noexcept { return mBackend.worldState().transitioning; }

bool ReplayEngine::isWaitingForScreenClose() const noexcept { return mBackend.isWaitingForScreenClose(); }

bool ReplayEngine::isSeekDrainPending() const noexcept { return mBackend.isSeekDrainPending(); }

std::string ReplayEngine::replayWorldStatusBanner() const { return mBackend.worldState().statusBanner; }

std::vector<ports::WorldEntitySnapshot> ReplayEngine::snapshotReplayWorldEntities() const {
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

ReplayExportTimelinePhase ReplayEngine::exportPhase() const noexcept {
    std::lock_guard lock(mMutex);
    return mExport.phase();
}

bool ReplayEngine::isExportSeekRequested() const noexcept {
    std::lock_guard lock(mMutex);
    return mExport.seekRequested();
}

int ReplayEngine::activeSeekTarget() const noexcept {
    std::lock_guard lock(mMutex);
    return mActiveSeekTarget;
}

int ReplayEngine::currentChunkIndex() const noexcept {
    std::lock_guard lock(mMutex);
    return mPublishedSnapshot->currentChunkIndex;
}

bool ReplayEngine::hasPendingChunkBoundary() const noexcept {
    std::lock_guard lock(mMutex);
    return mPublishedSnapshot->hasPendingChunkBoundary;
}

bool ReplayEngine::hasDeferredSnapshot() const noexcept {
    std::lock_guard lock(mMutex);
    return mPublishedSnapshot->hasDeferredSnapshot;
}

bool ReplayEngine::isActive() const noexcept {
    if (mActive.load(std::memory_order_acquire)) return true;
    auto const world = mBackend.worldState();
    return world.active && !world.failed;
}

bool ReplayEngine::hasJoinedReplayWorld() const noexcept {
    if (!mActive.load(std::memory_order_acquire)) {
        return false;
    }
    if (mLiveSessionAtomic.load(std::memory_order_acquire)) {
        return true;
    }
    auto const ws = mBackend.worldState();
    return ws.joined || ws.ready;
}

bool ReplayEngine::isReplayWorldReady() const {
    if (!mActive.load(std::memory_order_acquire)) {
        return false;
    }
    if (mLiveSessionAtomic.load(std::memory_order_acquire)) {
        return true;
    }
    return mBackend.worldState().ready;
}

bool ReplayEngine::hasPendingReload() const noexcept { return mBackend.hasPendingReload(); }

std::filesystem::path ReplayEngine::getReplayFilePath() const {
    std::lock_guard lock(mMutex);
    return mReplayFilePath;
}

std::string ReplayEngine::recordedGameVersion() const {
    std::lock_guard lock(mMutex);
    if (!mRecordedGameVersion.empty()) {
        return mRecordedGameVersion;
    }
    return ports::platformHost().currentGameVersion();
}

format::ReplayCompatibilityReport ReplayEngine::compatibilityReport() const {
    format::ReplayCompatibilityReport report;
    {
        std::lock_guard lock(mMutex);
        report = mPublishedSnapshot->isOpen ? mPublishedSnapshot->compatibilityReport : mCompatibilityReport;
    }
    mBackend.mergeCompatibilityStats(report);
    return report;
}

bool ReplayEngine::isPaused() const {
    std::lock_guard lock(mMutex);
    return mClock.isPaused();
}

bool ReplayEngine::setPaused(bool paused) {
    std::optional<bool> pauseNotify;
    bool                isPacketReplay   = false;
    bool                fullscreenNative = false;
    bool                changed          = false;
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
        if (changed && mBackend.capabilities().usesClientTickLoop) {
            auto const now = std::chrono::steady_clock::now();
            if (paused) {
                mClientTickClock.pause(now);
            } else {
                mClientTickClock.resume(now);
            }
        }
        isPacketReplay   = mPublishedSnapshot->isOpen;
        fullscreenNative = mFullscreenNativeControl;
    }
    if (changed) {
        mBackend.setSimulationPaused((isPacketReplay || fullscreenNative) ? false : paused);
    }
    if (pauseNotify) mBackend.onPausedChanged(*pauseNotify);
    return true;
}

int ReplayEngine::getCurrentTick() const {
    if (mBackend.capabilities().usesClientTickLoop) {
        return mPreviewPlayheadTickAtomic.load(std::memory_order_acquire);
    }
    return mCurrentTickAtomic.load(std::memory_order_acquire);
}

int ReplayEngine::getAppliedReplayTick() const { return mAppliedTickAtomic.load(std::memory_order_acquire); }

int ReplayEngine::getTotalTicks() const {
    std::lock_guard lock(mMutex);
    return mClock.totalTicks();
}

float ReplayEngine::previewPartialTick() const noexcept {
    if (mBackend.capabilities().usesClientTickLoop) {
        return mClientTickClock.previewPartialTick(std::chrono::steady_clock::now());
    }
    return mPreviewPartialTickAtomic.load(std::memory_order_acquire);
}

bool ReplayEngine::isSeekPending() const noexcept { return mSeekPending.load(std::memory_order_acquire); }

void ReplayEngine::requestSeek(int tick) {
    std::optional<bool> pauseNotify;
    int                 clamped     = 0;
    bool                archiveSeek = false;
    {
        std::lock_guard lock(mMutex);
        int const       maxTick = std::max(0, mClock.totalTicks());
        clamped                 = std::clamp(tick, 0, maxTick);

        int const landedTick = mTickBeforePendingSeek.value_or(mClock.currentTick());
        mLifecycleResetRequested.store(true, std::memory_order_relaxed);
        mClock.seek(clamped);
        archiveSeek = mPublishedSnapshot->isOpen;
        if (archiveSeek) {
            // Remember the landed tick so an export timeline can tell this optimistic move from a consumed seek.
            if (!mTickBeforePendingSeek.has_value()) mTickBeforePendingSeek = landedTick;
            mPendingSeekTick       = clamped;
            mPendingPauseOnLanding = true;
            mSeekPending.store(true, std::memory_order_release);
        } else {
            mPendingSeekTick.reset();
            mTickBeforePendingSeek.reset();
            mClock.setAppliedTick(clamped);
            mClock.setPaused(true);
            pauseNotify = takePauseNotificationLocked();
            mSeekPending.store(false, std::memory_order_release);
        }
        syncAtomicsLocked();
    }
    if (pauseNotify) mBackend.onPausedChanged(*pauseNotify);
    // Only queued archive seeks will later call onSeekFinished to close the backend drain.
    if (archiveSeek) mBackend.onSeekRequested(clamped, false, false);
}

float ReplayEngine::getPlaybackSpeed() const {
    std::lock_guard lock(mMutex);
    return mClock.playbackSpeed();
}

void ReplayEngine::adjustPlaybackSpeed(int direction) {
    bool  changed        = false;
    bool  isPacketReplay = false;
    float newSpeed       = 1.0f;
    {
        std::lock_guard lock(mMutex);
        float const     prev = mClock.playbackSpeed();
        mClock.adjustPlaybackSpeed(direction);
        if (mBackend.capabilities().usesClientTickLoop) {
            (void)mClientTickClock.adjustPlaybackSpeed(direction);
        }
        newSpeed       = mClock.playbackSpeed();
        changed        = (newSpeed != prev);
        isPacketReplay = mPublishedSnapshot->isOpen;
    }
    if (changed) {
        mBackend.setSimulationTimeScale(isPacketReplay ? 1.0f : newSpeed);
        mBackend.onPlaybackSpeedChanged(newSpeed);
    }
}

void ReplayEngine::setPlaybackSpeed(float speed) {
    bool  changed        = false;
    bool  isPacketReplay = false;
    float newSpeed       = 1.0f;
    {
        std::lock_guard lock(mMutex);
        float const     prev = mClock.playbackSpeed();
        mClock.setPlaybackSpeed(speed);
        if (mBackend.capabilities().usesClientTickLoop) {
            (void)mClientTickClock.setPlaybackSpeed(speed);
        }
        newSpeed       = mClock.playbackSpeed();
        changed        = (newSpeed != prev);
        isPacketReplay = mPublishedSnapshot->isOpen;
    }
    if (changed) {
        mBackend.setSimulationTimeScale(isPacketReplay ? 1.0f : newSpeed);
        mBackend.onPlaybackSpeedChanged(newSpeed);
    }
}

void ReplayEngine::setClipSpeedScale(float scale) noexcept {
    std::lock_guard lock(mMutex);
    mClock.setClipSpeedScale(scale);
    if (mBackend.capabilities().usesClientTickLoop) {
        mClientTickClock.setClipSpeedScale(scale);
    }
}

std::vector<int> ReplayEngine::getDimensionTransitionTicks() const {
    std::lock_guard lock(mMutex);
    return mPublishedSnapshot->dimensionTransitionTicks;
}

void ReplayEngine::setPreviewFreezeTrack(state::editing::model::FreezeTrack const& track) {
    std::lock_guard lock(mMutex);
    mClock.setFreezeTrack(track);
}

std::optional<ReplaySampleTime> ReplayEngine::getEntityRenderSampleTime() const noexcept {
    if (!hasJoinedReplayWorld()) {
        return std::nullopt;
    }
    if (mBackend.capabilities().usesClientTickLoop) {
        int const   applied = mAppliedTickAtomic.load(std::memory_order_acquire);
        float const partial = mClientTickClock.previewPartialTick(std::chrono::steady_clock::now());
        return ReplayPlaybackClock::entitySample(applied, partial);
    }
    std::lock_guard lock(mMutex);
    return mClock.entityRenderSampleTime(true);
}

std::optional<ReplaySampleTime> ReplayEngine::getCameraRenderSampleTime() const noexcept {
    if (!hasJoinedReplayWorld()) {
        return std::nullopt;
    }
    if (mBackend.capabilities().usesClientTickLoop) {
        int const   playhead = mPreviewPlayheadTickAtomic.load(std::memory_order_acquire);
        float const partial  = mClientTickClock.previewPartialTick(std::chrono::steady_clock::now());
        return ReplayPlaybackClock::cameraSample(playhead, partial);
    }
    std::lock_guard lock(mMutex);
    return mClock.cameraRenderSampleTime(true);
}

std::optional<keyframe::CameraRenderState>
ReplayEngine::sampleEntityAnchor(ReplaySampleTime const& time, std::string const& choice) const {
    std::lock_guard lock(mMutex);
    return sampleEntityAnchorLocked(time, choice);
}

std::optional<keyframe::CameraRenderState> ReplayEngine::sampleRecordedPlayerView(ReplaySampleTime const& time) const {
    // FirstPersonView.cpp:20 rejects an invalid time before sampling. The pose is already the eye position
    // (RecordedPlayerView.h:11); FOV is the recorded value or 70 (RecordedPlayerView.cpp:23).
    if (!time.isValid()) {
        return std::nullopt;
    }
    std::lock_guard lock(mMutex);
    return sampleEntityAnchorLocked(time, mCamera.effectiveSubjectChoice());
}

state::editing::model::Vec3 ReplayEngine::clipCameraRay(
    state::editing::model::Vec3 const& anchor,
    state::editing::model::Vec3 const& target
) const {
    return mBackend.clipCameraRay(anchor, target);
}

std::optional<ports::CapturedCameraPose> ReplayEngine::captureClientCamera() const {
    if (!mBackend.capabilities().usesFreeCameraViewpoint) {
        if (auto backendPose = mBackend.captureClientCamera()) {
            return backendPose;
        }
        if (!isActive()) {
            return std::nullopt;
        }
    }

    ports::LivePose const livePose = mBackend.readLivePose();
    bool const            joined   = hasJoinedReplayWorld();

    std::unique_lock                           lock(mMutex);
    std::optional<keyframe::CameraRenderState> followedAnchor;
    if (mCamera.isFollowingRecordedPlayer()) {
        if (auto const sampleTime = mClock.entityRenderSampleTime(joined || mActive.load(std::memory_order_acquire))) {
            followedAnchor = sampleEntityAnchorLocked(*sampleTime, mCamera.effectiveSubjectChoice());
        }
    }
    auto const camera = mCamera;
    lock.unlock();
    return camera.captureClientCamera(followedAnchor, livePose, [this](auto const& anchor, auto const& target) {
        return mBackend.clipCameraRay(anchor, target);
    });
}

ports::OrbitCameraSnapshot ReplayEngine::thirdPersonOrbitSnapshot() const {
    std::lock_guard lock(mMutex);
    return mCamera.thirdPersonOrbitSnapshot();
}

std::string ReplayEngine::userReplaySubjectChoice() const {
    std::lock_guard lock(mMutex);
    return mCamera.userSubjectChoice();
}

void ReplayEngine::setReplaySubjectChoice(std::string choice) {
    std::lock_guard lock(mMutex);
    mCamera.setSubjectChoice(std::move(choice));
}

std::optional<int64_t> ReplayEngine::resolveReplaySubjectRawId(std::string const& choice) const {
    std::lock_guard lock(mMutex);
    if (choice.empty() && mPublishedSnapshot->isOpen) return protocol::kRecordedPlayerUniqueId;
    return mPublishedSnapshot->poses->resolveSubjectRawId(choice);
}

uint64_t ReplayEngine::entityBindingRevision() const {
    auto const      revision = mBackend.entityBindingRevision();
    std::lock_guard lock(mMutex);
    if (revision != mLastBackendBindingRevision) {
        mLastBackendBindingRevision = revision;
        ++mBindingGeneration;
    }
    return mBindingGeneration;
}

bool ReplayEngine::isFollowingRecordedPlayer() const noexcept {
    return mFollowingRecordedPlayerAtomic.load(std::memory_order_acquire);
}

void ReplayEngine::setFollowRecordedPlayer(bool follow) {
    std::lock_guard lock(mMutex);
    mCamera.setFollowRecordedPlayer(follow);
    mFollowingRecordedPlayerAtomic.store(follow, std::memory_order_release);
}

bool ReplayEngine::isFollowThirdPerson() const noexcept {
    return mFollowThirdPersonAtomic.load(std::memory_order_acquire);
}

void ReplayEngine::setFollowThirdPerson(bool thirdPerson) {
    std::lock_guard lock(mMutex);
    mCamera.setFollowThirdPerson(thirdPerson);
    mFollowThirdPersonAtomic.store(thirdPerson, std::memory_order_release);
}

void ReplayEngine::adjustThirdPersonOrbit(float deltaYaw, float deltaPitch, float deltaDistance) {
    bool const                                 joined = hasJoinedReplayWorld();
    std::lock_guard                            lock(mMutex);
    std::optional<keyframe::CameraRenderState> followedAnchor;
    if (mCamera.isFollowingRecordedPlayer()) {
        if (auto const sampleTime = mClock.entityRenderSampleTime(joined || mActive.load(std::memory_order_acquire))) {
            followedAnchor = sampleEntityAnchorLocked(*sampleTime, mCamera.effectiveSubjectChoice());
        }
    }
    mCamera.adjustThirdPersonOrbit(deltaYaw, deltaPitch, deltaDistance, followedAnchor);
}

void ReplayEngine::adjustFreeCamera(float forward, float right, float up, float deltaYaw, float deltaPitch) {
    std::lock_guard lock(mMutex);
    mCamera.adjustFreeCamera(forward, right, up, deltaYaw, deltaPitch);
}

void ReplayEngine::resetThirdPersonOrbit() {
    std::lock_guard lock(mMutex);
    mCamera.resetThirdPersonOrbit();
}

void ReplayEngine::requestParkObserver(keyframe::CameraRenderState const& pose) {
    std::lock_guard lock(mMutex);
    mCamera.parkObserver(pose);
    mPendingObserverPark = pose;
}

void ReplayEngine::requestTeleportToRecordedPlayer() {
    bool const      joined = hasJoinedReplayWorld();
    std::lock_guard lock(mMutex);
    auto const      sampleTime = mClock.entityRenderSampleTime(joined || mActive.load(std::memory_order_acquire));
    if (!sampleTime) {
        return;
    }
    if (auto const anchor = sampleEntityAnchorLocked(*sampleTime, {})) {
        mCamera.teleportToAnchor(*anchor);
        mFollowingRecordedPlayerAtomic.store(mCamera.isFollowingRecordedPlayer(), std::memory_order_release);
    }
}

std::vector<ports::ReplayPlayerInfo> ReplayEngine::replayPlayers() const {
    std::lock_guard                      lock(mMutex);
    std::vector<ports::ReplayPlayerInfo> out;
    if (mPublishedSnapshot->isOpen) {
        out = mPublishedSnapshot->players;
        for (auto const& snap : mPublishedSnapshot->worldEntities) {
            if (!snap.player) {
                continue;
            }
            bool const exists = std::ranges::any_of(out, [&](ports::ReplayPlayerInfo const& existing) {
                return (snap.recorder && existing.recorder) || (!snap.recorder && existing.uuid == snap.choice);
            });
            if (!exists) {
                out.push_back(
                    ports::ReplayPlayerInfo{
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
        bool const exists = std::ranges::any_of(out, [&](ports::ReplayPlayerInfo const& existing) {
            return existing.uuid == live.choice;
        });
        if (!exists) {
            out.push_back(
                ports::ReplayPlayerInfo{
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

std::vector<ports::ReplayEntityInfo> ReplayEngine::replayEntities() const {
    std::lock_guard                      lock(mMutex);
    auto const                           cam = mCamera.freeCamera();
    std::vector<ports::ReplayEntityInfo> out;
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
            bool const exists = std::ranges::any_of(out, [&](ports::ReplayEntityInfo const& existing) {
                return (snap.recorder && existing.recorder) || (!snap.recorder && existing.choice == snap.choice);
            });
            if (!exists) {
                float const dx   = cam.x - snap.x;
                float const dy   = cam.y - snap.y;
                float const dz   = cam.z - snap.z;
                float const dist = std::sqrt(dx * dx + dy * dy + dz * dz);
                out.push_back(
                    ports::ReplayEntityInfo{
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
        bool const exists = std::ranges::any_of(out, [&](ports::ReplayEntityInfo const& existing) {
            return existing.choice == live.choice;
        });
        if (!exists) {
            out.push_back(
                ports::ReplayEntityInfo{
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

void ReplayEngine::setTimeOfDayOverride(std::optional<double> ticks) noexcept { mBackend.setTimeOfDayOverride(ticks); }

void ReplayEngine::setWeatherOverride(ReplayWeatherMode mode) noexcept { mBackend.setWeatherOverride(mode); }

void ReplayEngine::enforceReplayWorldTime(std::optional<float> partialTickOverride) {
    mBackend.enforceReplayWorldTime(partialTickOverride);
}

void ReplayEngine::setSolidSky(bool enabled, uint32_t color) noexcept { mBackend.setSolidSky(enabled, color); }

void ReplayEngine::applyEntityVisibility(
    state::editing::model::SceneVisibility const& visibility,
    uint64_t                                      subjectGeneration
) {
    mBackend.applyEntityVisibility(visibility, subjectGeneration);
}

void ReplayEngine::clearEntityVisibility() { mBackend.clearEntityVisibility(); }

void ReplayEngine::invalidateEntityVisibility() noexcept { mBackend.invalidateEntityVisibility(); }

bool ReplayEngine::isExportAvailable() const { return mExportService && mExportService->isExportAvailable(); }

bool ReplayEngine::isExportFormatAvailable(exporting::ExportFormat format) const {
    return mExportService && mExportService->isExportFormatAvailable(format);
}

bool ReplayEngine::isExportActive() const { return mExportService && mExportService->isExportActive(); }

exporting::ExportStatus ReplayEngine::exportStatus() const {
    return mExportService ? mExportService->exportStatus() : exporting::ExportStatus{};
}

void ReplayEngine::setExportRendererAvailable(bool available) {
    if (mExportService) mExportService->setExportRendererAvailable(available);
}

bool ReplayEngine::startExport(
    exporting::ExportSettings                    settings,
    state::editing::model::EditorStateExt const& project,
    std::optional<std::string>                   cameraFallback
) {
    return mExportService && mExportService->startExport(std::move(settings), project, std::move(cameraFallback));
}

void ReplayEngine::failExport(exporting::ExportError error, std::string message) {
    if (mExportService) mExportService->failExport(error, std::move(message));
}

void ReplayEngine::cancelExport() {
    if (mExportService) mExportService->cancelExport();
}

bool ReplayEngine::pauseExport() { return mExportService && mExportService->pauseExport(); }

bool ReplayEngine::resumeExport() { return mExportService && mExportService->resumeExport(); }

void ReplayEngine::resetExport() {
    if (mExportService) mExportService->resetExport();
}

void ReplayEngine::tickExportBeforeClientUpdate() {
    if (mExportService) mExportService->tickExportBeforeClientUpdate();
}

void ReplayEngine::tickExportDuringGraphics() {
    if (mExportService) mExportService->tickExportDuringGraphics();
}

void ReplayEngine::tickExport() {
    if (mExportService) mExportService->tickExport();
}

ports::ReplaySessionCapabilities ReplayEngine::capabilities() const noexcept {
    auto const caps = mBackend.capabilities();
    return {
        .supportsLiveWorld        = caps.supportsLiveWorld,
        .supportsSeekFreeze       = caps.supportsSeekFreeze,
        .supportsDimensionChange  = caps.supportsDimensionChange,
        .supportsPersistentChunks = caps.supportsPersistentChunks,
        .supportsResourcePacks    = caps.supportsResourcePacks,
        .supportsMemoryAudio      = caps.supportsMemoryAudio,
        .supportsScreenPreview    = caps.supportsScreenPreview,
        .supportsBlockRaycast     = caps.supportsBlockRaycast,
        .supportsCameraRoll       = caps.supportsCameraRoll,
        .supportsHideParticles    = caps.supportsHideParticles,
        .supportsSolidSky         = caps.supportsSolidSky,
    };
}

ports::ServerResourcePackStatus ReplayEngine::serverResourcePackStatus() const noexcept {
    std::lock_guard lock(mMutex);
    if (!mReplayHasServerResourcePacks) return ports::ServerResourcePackStatus::None;
    if (mLoadedWithServerResourcePacksDisabled) return ports::ServerResourcePackStatus::Skipped;
    return mBackend.serverResourcePackStatus();
}

bool ReplayEngine::replayHasServerResourcePacks() const noexcept {
    std::lock_guard lock(mMutex);
    return mReplayHasServerResourcePacks;
}

bool ReplayEngine::loadedWithServerResourcePacksDisabled() const noexcept {
    std::lock_guard lock(mMutex);
    return mLoadedWithServerResourcePacksDisabled;
}

ReplayExportTimelineSettle
ReplayEngine::exportTimelineSettleLocked(ports::ReplayWorldState const& world, bool injectionPending) const {
    // Callers outside the archive owner lock must use the published dispatch flags.
    bool const dispatchSettled = !mPublishedSnapshot->hasDeferredSnapshot && !mPublishedSnapshot->hasInterruptedTick;
    bool const active          = mActive.load(std::memory_order_acquire);
    bool const live            = mLiveSession;
    int const  playheadTick = mBackend.capabilities().usesClientTickLoop ? mPreviewPlayheadTick : mClock.currentTick();
    return ReplayExportTimelineSettle{
        .active           = active,
        .failed           = mExportFailed || world.failed,
        .currentTick      = mTickBeforePendingSeek.value_or(playheadTick),
        .totalTicks       = mClock.totalTicks(),
        .pendingSeek      = mPendingSeekTick.value_or(-1),
        .worldJoined      = live || world.joined || world.ready,
        .worldReady       = live || world.ready,
        .networkReady     = live || (world.ready && world.networkReady),
        .dimensionPending = world.dimensionTransitionPending,
        .injectionPending = injectionPending || !dispatchSettled,
        // An exhausted chunk only gates the next step. Its last committed tick is already capturable.
        .readerBoundaryPending = mReaderBoundaryPending || world.readerBoundaryPending,
        .readersExhausted      = mPublishedSnapshot->readersExhausted,
        .seekTargetTick        = mActiveSeekTarget >= 0 ? mActiveSeekTarget : mPendingSeekTick.value_or(-1),
    };
}

std::optional<keyframe::CameraRenderState> ReplayEngine::currentCameraViewpoint() const noexcept {
    // The live actor can be parked on a keyframe while the editor displays the controller's free camera.
    if (!mBackend.capabilities().usesFreeCameraViewpoint) {
        if (!isReadyForExport()) return std::nullopt;
        auto const captured = mBackend.captureClientCamera();
        if (!captured) return std::nullopt;
        auto const state = captured->toRenderState();
        if (!std::isfinite(state.x) || !std::isfinite(state.y) || !std::isfinite(state.z) || !std::isfinite(state.pitch)
            || !std::isfinite(state.yaw) || !std::isfinite(state.roll) || !std::isfinite(state.fov)) {
            return std::nullopt;
        }
        return state;
    }

    if (!mActive.load(std::memory_order_acquire)) return std::nullopt;
    std::lock_guard lock(mMutex);
    auto const      pose = mCamera.freeCamera();
    if (!std::isfinite(pose.x) || !std::isfinite(pose.y) || !std::isfinite(pose.z) || !std::isfinite(pose.pitch)
        || !std::isfinite(pose.yaw) || !std::isfinite(pose.fov)) {
        return std::nullopt;
    }
    return keyframe::CameraRenderState{pose.x, pose.y, pose.z, pose.yaw, pose.pitch, 0.0f, pose.fov};
}

std::optional<keyframe::CameraRenderState> ReplayEngine::exportCameraViewpoint() const noexcept {
    std::lock_guard lock(mMutex);
    return mExport.cameraViewpoint();
}

void ReplayEngine::setExportCameraViewpoint(std::optional<keyframe::CameraRenderState> viewpoint) noexcept {
    std::lock_guard lock(mMutex);
    mExport.setCameraViewpoint(std::move(viewpoint));
}

bool ReplayEngine::exportFollowsRecorderLocked() const {
    if (mExport.shotMode() == CameraMode::Interpolated) return false;
    auto const choice = mExport.shotSubject().value_or(mCamera.effectiveSubjectChoice());
    return choice.empty()
        || mPublishedSnapshot->poses->resolveSubjectRawId(choice) == protocol::kRecordedPlayerUniqueId;
}

void ReplayEngine::updateExportObserver(keyframe::CameraRenderState const& viewpoint) {
    auto const world = mBackend.worldState();
    CameraMode mode;
    bool       followingRecorder;
    {
        std::lock_guard lock(mMutex);
        bool const      joined = mLiveSession || world.joined || world.ready;
        if (mExport.phase() == ReplayExportTimelinePhase::Inactive || !joined || world.dimensionTransitionPending
            || !std::isfinite(viewpoint.x) || !std::isfinite(viewpoint.y) || !std::isfinite(viewpoint.z)
            || !std::isfinite(viewpoint.pitch) || !std::isfinite(viewpoint.yaw)) {
            return;
        }
        mode              = mExport.shotMode();
        followingRecorder = exportFollowsRecorderLocked();
    }
    publishCameraFeedback(mBackend, mode, followingRecorder, {viewpoint.x, viewpoint.y, viewpoint.z, true});
    mBackend.moveExportObserver(viewpoint);
}

void ReplayEngine::setExportCompatCamera(
    state::editing::model::CameraKeyframeMode mode,
    std::optional<std::string>                subject
) {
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
        mBackend.onExportCompatCameraChanged(mode, subjectView);
        mBackend.publishCompatSnapshot();
    }
}

bool ReplayEngine::beginExportTimeline(int startTick) {
    auto const          world            = mBackend.worldState();
    bool const          injectionPending = mActive.load(std::memory_order_acquire) && !mBackend.isReplaySettled();
    std::optional<bool> pauseNotify;
    {
        std::lock_guard lock(mMutex);
        if (!mExport.begin(startTick, exportTimelineSettleLocked(world, injectionPending))) return false;
        startTick = mExport.targetTick();
        mClock.setExportTimelineActive(true);
        mClock.setPaused(true);
        pauseNotify = takePauseNotificationLocked();
        if (mBackend.capabilities().usesClientTickLoop) {
            mClientTickClock.resetAccumulator();
            mPreviewPlayheadTick = startTick;
        }
        // The playhead stays where it is until tickFrame consumes the seek, matching the PC session.
        queueExportSeekLocked(startTick, true);
        syncAtomicsLocked();
    }
    if (pauseNotify) mBackend.onPausedChanged(*pauseNotify);
    mBackend.onExportTimeline(true);
    return true;
}

bool ReplayEngine::beginExportCutSeek(int targetTick, bool forceSnapshot) {
    std::optional<bool> pauseNotify;
    bool                archiveSeek      = false;
    auto const          world            = mBackend.worldState();
    bool const          injectionPending = mActive.load(std::memory_order_acquire) && !mBackend.isReplaySettled();
    {
        std::lock_guard lock(mMutex);
        if (!mExport.beginCutSeek(targetTick, exportTimelineSettleLocked(world, injectionPending), forceSnapshot)) {
            return false;
        }
        targetTick = mExport.targetTick();
        mClock.setPaused(true);
        pauseNotify = takePauseNotificationLocked();
        // Archive cuts land on dispatch; live and legacy cuts land synchronously.
        queueExportSeekLocked(targetTick, forceSnapshot);
        archiveSeek = mPendingSeekTick.has_value();
    }
    if (pauseNotify) mBackend.onPausedChanged(*pauseNotify);
    if (archiveSeek) mBackend.onSeekRequested(targetTick, true, forceSnapshot);
    return true;
}

ports::ReplayExportTickState ReplayEngine::prepareExportTick(int targetTick) {
    std::lock_guard     owner(mArchiveOwnerMutex);
    auto const          world            = mBackend.worldState();
    bool const          injectionPending = mActive.load(std::memory_order_acquire) && !mBackend.isReplaySettled();
    std::optional<int>  seekRequest;
    std::optional<bool> pauseNotify;
    ports::ReplayExportTickState state   = ports::ReplayExportTickState::Unavailable;
    bool                         stepOne = false;
    {
        std::lock_guard lock(mMutex);
        auto const      settle = exportTimelineSettleLocked(world, injectionPending);
        auto const      result = mExport.prepare(targetTick, settle);
        state                  = result.state;
        if (state == ports::ReplayExportTickState::Unavailable || state == ports::ReplayExportTickState::Failed
            || state == ports::ReplayExportTickState::Invalid) {
            return state;
        }
        mClock.setPaused(true);
        pauseNotify = takePauseNotificationLocked();
        if (result.seekRequest) {
            seekRequest = result.seekRequest;
            queueExportSeekLocked(*seekRequest, mExport.forceSnapshot());
        } else if (mExport.phase() == ReplayExportTimelinePhase::Continuous && settle.currentTick < mExport.targetTick()
                   && settle.worldReady && settle.networkReady && !settle.dimensionPending && !settle.injectionPending
                   && !settle.readerBoundaryPending && settle.seekTargetTick < 0) {
            if (!mPublishedSnapshot->isOpen) {
                // Live and legacy timelines have no packet dispatch to advance the paused clock.
                mClock.setCurrentAndAppliedTick(mExport.targetTick());
                mPreviewPlayheadTick = mClock.currentTick();
                syncAtomicsLocked();
                auto const landed = exportTimelineSettleLocked(world, injectionPending);
                state             = mExport.prepare(mExport.targetTick(), landed).state;
            } else if (!mBackend.capabilities().usesClientTickLoop) {
                // Catch up one committed world tick per call, including multi-tick frame gaps.
                stepOne = true;
            }
        }
    }
    if (pauseNotify) mBackend.onPausedChanged(*pauseNotify);

    if (stepOne) {
        auto const gate = gatePendingChunkBoundarySnapshot();
        if (gate == ports::MutationGateStatus::Failed) return ports::ReplayExportTickState::Failed;
        if (gate == ports::MutationGateStatus::Wait) return ports::ReplayExportTickState::Waiting;
        std::string stepErr;
        int         committedSteps = 0;
        bool        reachedEnd     = false;
        bool const  ok             = mutateDispatch([&](auto& dispatch) {
            return dispatch.stepTicks(1, mBackend, false, &stepErr, &committedSteps, &reachedEnd);
        });
        if (!ok) {
            failReplaySession(stepErr.empty() ? "Failed to advance export replay" : stepErr);
            return ports::ReplayExportTickState::Failed;
        }
        auto const      postWorld            = mBackend.worldState();
        bool const      postInjectionPending = mActive.load(std::memory_order_acquire) && !mBackend.isReplaySettled();
        std::lock_guard lock(mMutex);
        if (committedSteps > 0) mClock.setCurrentAndAppliedTick(mDispatch->appliedTick());
        syncAtomicsLocked();
        return mExport.prepare(mExport.targetTick(), exportTimelineSettleLocked(postWorld, postInjectionPending)).state;
    }

    if (seekRequest) return ports::ReplayExportTickState::Waiting;
    return state;
}

bool ReplayEngine::finishExportTimelineInitialization() {
    auto const world            = mBackend.worldState();
    bool const injectionPending = mActive.load(std::memory_order_acquire) && !mBackend.isReplaySettled();
    bool       finished         = false;
    {
        std::lock_guard lock(mMutex);
        finished = mExport.finishInitialization(exportTimelineSettleLocked(world, injectionPending));
    }
    if (finished) {
        mBackend.onExportInitFinished();
        mBackend.publishCompatSnapshot();
    }
    return finished;
}

void ReplayEngine::endExportTimeline() {
    bool notify = false;
    {
        std::lock_guard lock(mMutex);
        notify = mExport.phase() != ReplayExportTimelinePhase::Inactive;
        if (notify) {
            // PC clears the queued seek and the failure latch only for a timeline that was actually running.
            mPendingSeekTick.reset();
            mTickBeforePendingSeek.reset();
            mExportForceSnapshot = false;
            mSeekPending.store(false, std::memory_order_release);
            // Pause stays as the timeline left it. ReplayExportDriver restores the pre-export pause itself.
            mExport.end();
            mExportFailed = false;
            mClock.setExportTimelineActive(false);
            mActiveSeekTarget = -1;
            syncAtomicsLocked();
        }
    }
    if (notify) {
        // A cancelled cut never lands. Close its drain before the driver can arm a restore seek.
        mBackend.cancelSeekDrain();
        mBackend.onExportTimeline(false);
    }
}

bool ReplayEngine::isDimensionTransitionPending() const noexcept {
    return mBackend.worldState().dimensionTransitionPending;
}

bool ReplayEngine::isReadyForExport() const {
    if (!mActive.load(std::memory_order_acquire)) return false;
    auto const world = mBackend.worldState();
    if (world.failed) return false;
    bool const live   = mLiveSessionAtomic.load(std::memory_order_acquire);
    bool const joined = live || world.joined || world.ready;
    bool const ready  = live || (world.ready && world.networkReady);
    if (!joined || !ready || world.dimensionTransitionPending || world.readerBoundaryPending) {
        return false;
    }
    {
        std::lock_guard lock(mMutex);
        if (mExportFailed || mActiveSeekTarget >= 0 || mReaderBoundaryPending || mPublishedSnapshot->hasDeferredSnapshot
            || mPublishedSnapshot->hasInterruptedTick) {
            return false;
        }
    }
    return mBackend.isReplaySettled();
}

void ReplayEngine::setShotSubject(std::optional<std::string> subject) {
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
    mBackend.invalidateEntityVisibility();
}

keyframe::CameraRenderState ReplayEngine::thirdPersonView(keyframe::CameraRenderState const& eye) const {
    return keyframe::thirdPersonFollowPose(
        eye,
        [](keyframe::CameraRenderState const& from,
           keyframe::CameraRenderState const& to,
           void*                              user) -> std::optional<keyframe::ThirdPersonClipHit> {
            auto const* backend = static_cast<ports::IReplayBackend const*>(user);
            auto const  hit     = backend->clipCameraRay({from.x, from.y, from.z}, {to.x, to.y, to.z});
            if (hit.x == to.x && hit.y == to.y && hit.z == to.z) return std::nullopt;
            return keyframe::ThirdPersonClipHit{hit.x, hit.y, hit.z};
        },
        const_cast<ports::IReplayBackend*>(&mBackend),
        4.0f,
        0.0f // The backend already applied the wall margin.
    );
}

void ReplayEngine::publishCompatSnapshot() const { mBackend.publishCompatSnapshot(); }

void ReplayEngine::setPreviewClipMuted(bool muted) noexcept { audio::preview::setClipMuted(muted); }

float ReplayEngine::previewAudioVolume() const noexcept { return audio::preview::volume(); }

bool ReplayEngine::isPreviewAudioMuted() const noexcept { return audio::preview::isMuted(); }

void ReplayEngine::updateExternalAudioPreview(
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

void ReplayEngine::stopExternalAudioPreview() { audio::external::stopPreview(); }

void ReplayEngine::saveLayoutPreferences() {
    SaveLayoutPreferencesFn fn;
    {
        std::lock_guard lock(mMutex);
        fn = mSaveLayoutFn;
    }
    if (fn) {
        fn();
    }
}

void ReplayEngine::clearSessionStateLocked() noexcept {
    mLastLifecycleTick = std::chrono::steady_clock::now();
    ++mBindingGeneration;
    mActive.store(false, std::memory_order_release);
    mLiveSession = false;
    mLiveSessionAtomic.store(false, std::memory_order_release);
    mLiveWorldExitPending.store(false, std::memory_order_release);
    mSeekPending.store(false, std::memory_order_release);
    mPendingSeekTick.reset();
    mTickBeforePendingSeek.reset();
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
    mExportForceSnapshot   = false;
    mExportFailed          = false;
    mReaderBoundaryPending = false;
    mClock.reset(0, false);
    mClientTickClock.reset();
    mFrameFailureHandled          = false;
    mPreviewPlayheadTick          = 0;
    mActiveSeekTarget             = -1;
    mPendingPauseOnLanding        = true;
    mActivePauseOnLanding         = true;
    mLastNotifiedPaused           = mClock.isPaused();
    mClientTickSeekWindowEntered  = false;
    mClientTickBulkCatchUpActive  = false;
    mClientTickWorldReadyNotified = false;
    mPreviewPlayheadTickAtomic.store(0, std::memory_order_release);
    mFullscreenNativeControl = false;
    mObserverRenderSnapshot  = {};
    mPendingObserverPark.reset();
    mCamera.reset();
    syncAtomicsLocked();
}

void ReplayEngine::failReplaySession(std::string_view reason) {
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
        mTickBeforePendingSeek.reset();
        if (!exportActive) {
            mSeekPending.store(false, std::memory_order_release);
        }
        if (mDispatch->isOpen()) {
            mClock.setCurrentAndAppliedTick(mDispatch->appliedTick());
            mPreviewPlayheadTick = mClock.currentTick();
        }
        syncAtomicsLocked();
    }
    if (exportActive) mBackend.cancelSeekDrain();
    mBackend.onSessionFailure(reason);
}

std::optional<bool> ReplayEngine::takePauseNotificationLocked() noexcept {
    bool const paused = mClock.isPaused();
    if (paused == mLastNotifiedPaused) return std::nullopt;
    mLastNotifiedPaused = paused;
    return paused;
}

void ReplayEngine::syncAtomicsLocked() noexcept {
    mCurrentTickAtomic.store(mClock.currentTick(), std::memory_order_release);
    mPreviewPlayheadTickAtomic.store(mPreviewPlayheadTick, std::memory_order_release);
    mAppliedTickAtomic.store(mClock.appliedTick(), std::memory_order_release);
    mPreviewPartialTickAtomic.store(mClock.previewPartialTick(), std::memory_order_release);
    mFollowingRecordedPlayerAtomic.store(mCamera.isFollowingRecordedPlayer(), std::memory_order_release);
    mFollowThirdPersonAtomic.store(mCamera.isFollowThirdPerson(), std::memory_order_release);
}

std::optional<keyframe::CameraRenderState>
ReplayEngine::sampleEntityAnchorLocked(ReplaySampleTime const& time, std::string_view choice) const {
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
