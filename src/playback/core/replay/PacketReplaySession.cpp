#include "playback/core/replay/PacketReplaySession.h"

#include "playback/core/replay/ReplayWorldSpec.h"
#include "playback/core/util/PathUtf8.h"
#include "playback/keyframe/CameraFollowMath.h"
#include "playback/ports/PlatformHost.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <utility>

namespace playback::core::replay {

namespace {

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

} // namespace

PacketReplaySession::PacketReplaySession(ports::IGameRuntime& runtime) : mRuntime(runtime) {
    mStreamer.setTargetGameVersion(ports::platformHost().currentGameVersion());
}

PacketReplaySession::~PacketReplaySession() {
    mActive.store(false, std::memory_order_release);
    std::lock_guard lock(mMutex);
    mStreamer.close();
}

void PacketReplaySession::setLegacyReplayLoader(LegacyReplayLoaderFn fn) {
    std::lock_guard lock(mMutex);
    mLegacyLoader = std::move(fn);
}

void PacketReplaySession::setSaveLayoutPreferencesCallback(SaveLayoutPreferencesFn fn) {
    std::lock_guard lock(mMutex);
    mSaveLayoutFn = std::move(fn);
}

void PacketReplaySession::setWorldPlatformId(int32_t platformId) noexcept {
    std::lock_guard lock(mMutex);
    mWorldPlatformId = platformId;
}

void PacketReplaySession::sweepOrphanWorldsIfIdle() { mLifecycle.sweepOrphanWorldsIfIdle(mRuntime); }

void PacketReplaySession::enterLiveSession() {
    if (isReplayWorldTransitioning()) {
        return;
    }

    ports::LivePose const                   livePose     = mRuntime.readLivePose();
    std::vector<ports::WorldEntitySnapshot> liveEntities = mRuntime.queryWorldEntities();
    std::string const                       gameVer      = ports::platformHost().currentGameVersion();
    int const                               protoVer     = ports::platformHost().currentProtocolVersion();

    bool resetLifecycle = false;
    {
        std::lock_guard lock(mMutex);
        if (!mActive.load(std::memory_order_acquire)) {
            mStreamer.close();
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
            mClock.reset(600, true);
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

    if (resetLifecycle) {
        mLifecycle.reset();
    }
}

void PacketReplaySession::exitLiveSession() { requestStop(); }

bool PacketReplaySession::start(std::filesystem::path const& filePath) {
    if (filePath.empty() || isReplayWorldTransitioning()) {
        return false;
    }

    LegacyReplayLoaderFn legacyLoader;
    int32_t              platformId = 2;
    {
        std::lock_guard lock(mMutex);
        legacyLoader = mLegacyLoader;
        platformId   = mWorldPlatformId;
    }

    std::string const runtimeGameVer  = ports::platformHost().currentGameVersion();
    int const         runtimeProtoVer = ports::platformHost().currentProtocolVersion();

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
        std::lock_guard lock(mMutex);
        mStreamer.setTargetGameVersion(runtimeGameVer);
        archiveOpened = mStreamer.openArchive(filePath, &archiveErr) && mStreamer.isOpen();
        if (archiveOpened) {
            auto const& meta = mStreamer.meta();
            auto const  seed = ReplayPacketStreamer::computeSafeSpawnAndInitialCamera(mStreamer.initialCameraPose());
            totalTicks       = std::max(1, mStreamer.totalTicks());

            spec.levelName = meta.worldName.empty() ? (meta.name.empty() ? std::string("Playback Replay") : meta.name)
                                                    : meta.worldName;
            spec.spawnX    = seed.spawnX;
            spec.spawnY    = seed.spawnY;
            spec.spawnZ    = seed.spawnZ;
            spec.useVoidGenerator = true;
            spec.networkVersion   = runtimeProtoVer;
            spec.platformId       = platformId;

            camX     = seed.camX;
            camY     = seed.camY;
            camZ     = seed.camZ;
            camYaw   = seed.camYaw;
            camPitch = seed.camPitch;
            camFov   = seed.camFov;

            recordedVer  = meta.gameVersion.empty() ? runtimeGameVer : meta.gameVersion;
            compatReport = mStreamer.compatibilityReport(runtimeProtoVer);
        }
    }

    if (!archiveOpened) {
        if (!legacyLoader) {
            ports::logWarn(
                "PacketReplaySession: failed to open archive {}: {}",
                util::pathToUtf8(filePath),
                archiveErr.empty() ? "unknown error" : archiveErr
            );
            return false;
        }

        std::string legacyErr;
        if (!legacyLoader(filePath, legacyData, legacyErr, runtimeGameVer, runtimeProtoVer)) {
            ports::logWarn(
                "PacketReplaySession: failed to load replay {}: {}",
                util::pathToUtf8(filePath),
                legacyErr.empty() ? archiveErr : legacyErr
            );
            return false;
        }

        totalTicks     = std::max(0, legacyData.totalTicks);
        spec.levelName = legacyData.displayName.empty() ? std::string("Playback Replay") : legacyData.displayName;
        spec.useVoidGenerator = false;
        spec.networkVersion   = runtimeProtoVer;
        spec.platformId       = platformId;

        if (!legacyData.samples.empty()) {
            auto const& s0 = legacyData.samples.front();
            spec.spawnX    = static_cast<int32_t>(std::llround(s0.x));
            spec.spawnY    = std::clamp(static_cast<int32_t>(std::llround(s0.y)), 4, 240);
            spec.spawnZ    = static_cast<int32_t>(std::llround(s0.z));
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
        mRuntime.setPacketCaptureEnabled(false);
    }

    auto const worldOutcome = mLifecycle.beginReplayWorld(mRuntime, spec);
    if (!worldOutcome.ok) {
        ports::logWarn(
            "PacketReplaySession: beginReplayWorld failed for {}: {}",
            util::pathToUtf8(filePath),
            worldOutcome.error
        );
        std::lock_guard lock(mMutex);
        clearSessionStateLocked();
        return false;
    }

    {
        std::lock_guard lock(mMutex);
        mReplayFilePath = filePath;
        mLiveSession    = false;
        mLiveSessionAtomic.store(false, std::memory_order_release);
        mRecordedGameVersion = std::move(recordedVer);
        mCompatibilityReport = compatReport;
        mCachedLiveEntities.clear();

        if (archiveOpened) {
            mHasLegacyData = false;
            mLegacyData    = {};
        } else {
            mHasLegacyData = true;
            mLegacyData    = std::move(legacyData);
        }

        mClock.reset(totalTicks, false);
        mFullscreenNativeControl = false;
        mCamera.reset();
        mCamera.seedFreeCamera(camX, camY, camZ, camYaw, camPitch, camFov);
        mSeekPending.store(false, std::memory_order_release);
        mActive.store(true, std::memory_order_release);
        syncAtomicsLocked();
    }

    if (worldOutcome.enteredImmediately && archiveOpened) {
        (void)mRuntime.takePendingSubChunkRequests();
        uint64_t const subChunkReqCount = mRuntime.subChunkRequestCount();
        std::string    snapErr;
        bool           primed = false;
        {
            std::lock_guard lock(mMutex);
            if (mStreamer.isOpen()) {
                primed = mStreamer.primeInitialSnapshot(subChunkReqCount, &snapErr);
            }
        }
        if (!primed) {
            ports::logWarn(
                "PacketReplaySession: primeInitialSnapshot failed: {}",
                snapErr.empty() ? "unknown error" : snapErr
            );
        }
        mRuntime.setReplayIsolation(true, true, true);
    }

    mRuntime.setSimulationPaused(false);
    mRuntime.setSimulationTimeScale(1.0f);
    return true;
}

void PacketReplaySession::requestStop() {
    {
        std::lock_guard lock(mMutex);
        clearSessionStateLocked();
    }

    mRuntime.clearCameraOverride();
    mRuntime.setThirdPerson(false);
    mRuntime.setSimulationPaused(false);
    mRuntime.setSimulationTimeScale(1.0f);
    mRuntime.setHudHidden(false);
    mLifecycle.beginStop(mRuntime);
}

bool PacketReplaySession::requestReloadCurrentReplay(int restoreTick) {
    std::filesystem::path targetPath;
    bool                  wasPacketReplay = false;
    LegacyReplayLoaderFn  legacyLoader;
    {
        std::lock_guard lock(mMutex);
        if (!mActive.load(std::memory_order_acquire) || mReplayFilePath.empty()) {
            return false;
        }
        targetPath      = mReplayFilePath;
        wasPacketReplay = mStreamer.isOpen();
        legacyLoader    = mLegacyLoader;
    }

    std::string const runtimeGameVer  = ports::platformHost().currentGameVersion();
    int const         runtimeProtoVer = ports::platformHost().currentProtocolVersion();

    if (wasPacketReplay) {
        (void)mRuntime.takePendingSubChunkRequests();
        uint64_t const  subChunkReqCount = mRuntime.subChunkRequestCount();
        std::lock_guard lock(mMutex);
        mStreamer.setTargetGameVersion(runtimeGameVer);
        std::string openErr;
        if (!mStreamer.openArchive(targetPath, &openErr) || !mStreamer.isOpen()) {
            ports::logWarn(
                "PacketReplaySession: archive reload failed for {}: {}",
                util::pathToUtf8(targetPath),
                openErr.empty() ? "unknown error" : openErr
            );
            return false;
        }

        int const totalTicks  = std::max(1, mStreamer.totalTicks());
        int const clampedTick = std::clamp(restoreTick, 0, std::max(0, totalTicks - 1));

        std::string snapErr;
        if (!mStreamer.primeInitialSnapshot(subChunkReqCount, &snapErr)) {
            ports::logWarn(
                "PacketReplaySession: reload primeInitialSnapshot failed: {}",
                snapErr.empty() ? "unknown error" : snapErr
            );
        }
        if (clampedTick > 0) {
            std::string seekErr;
            if (!mStreamer.seekToTick(clampedTick, subChunkReqCount, &seekErr)) {
                ports::logWarn(
                    "PacketReplaySession: reload seekToTick({}) failed: {}",
                    clampedTick,
                    seekErr.empty() ? "unknown error" : seekErr
                );
            }
        }

        mClock.setTotalTicks(totalTicks);
        mClock.setCurrentAndAppliedTick(clampedTick);
        mRecordedGameVersion = mStreamer.meta().gameVersion.empty() ? runtimeGameVer : mStreamer.meta().gameVersion;
        mCompatibilityReport = mStreamer.compatibilityReport(runtimeProtoVer);

        if (auto const pose = mStreamer.sampleEntityAnchor({})) {
            mCamera.seedFreeCamera(pose->x, pose->y, pose->z, pose->yaw, pose->pitch, pose->fov);
        } else {
            auto const seed = ReplayPacketStreamer::computeSafeSpawnAndInitialCamera(mStreamer.initialCameraPose());
            mCamera.seedFreeCamera(seed.camX, seed.camY, seed.camZ, seed.camYaw, seed.camPitch, seed.camFov);
        }

        syncAtomicsLocked();
        return true;
    }

    if (!legacyLoader) {
        return false;
    }

    LegacyReplayData reloaded;
    std::string      err;
    if (!legacyLoader(targetPath, reloaded, err, runtimeGameVer, runtimeProtoVer)) {
        ports::logWarn(
            "PacketReplaySession: reload failed for {}: {}",
            util::pathToUtf8(targetPath),
            err.empty() ? "unknown error" : err
        );
        return false;
    }

    std::lock_guard lock(mMutex);
    mLegacyData          = std::move(reloaded);
    mHasLegacyData       = true;
    int const totalTicks = std::max(0, mLegacyData.totalTicks);
    int const clamped    = std::clamp(restoreTick, 0, std::max(0, totalTicks - 1));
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

void PacketReplaySession::tickFrame(float dtSeconds) {
    auto const lifecycleTick = mLifecycle.tick(mRuntime, dtSeconds);

    if (lifecycleTick.launchFailed) {
        ports::logWarn(
            "PacketReplaySession: replay world launch failed: {}",
            lifecycleTick.failureReason.empty() ? "unknown error" : lifecycleTick.failureReason
        );
        {
            std::lock_guard lock(mMutex);
            clearSessionStateLocked();
        }
        mRuntime.clearCameraOverride();
        mRuntime.setThirdPerson(false);
        return;
    }

    if (lifecycleTick.justFinishedCleanup) {
        ports::logInfo("PacketReplaySession: replay world cleanup finished");
        bool wasActive = false;
        {
            std::lock_guard lock(mMutex);
            wasActive = mActive.load(std::memory_order_acquire);
            if (wasActive && !mLiveSession) {
                clearSessionStateLocked();
            }
        }
        if (wasActive) {
            mRuntime.clearCameraOverride();
            mRuntime.setThirdPerson(false);
            mRuntime.setSimulationPaused(false);
            mRuntime.setSimulationTimeScale(1.0f);
            mRuntime.setHudHidden(false);
        }
    }

    if (lifecycleTick.justEnteredReplayWorld) {
        (void)mRuntime.takePendingSubChunkRequests();
        uint64_t const subChunkReqCount = mRuntime.subChunkRequestCount();
        std::string    snapErr;
        bool           primed       = false;
        bool           packetReplay = false;
        {
            std::lock_guard lock(mMutex);
            packetReplay = mStreamer.isOpen();
            if (packetReplay) {
                primed = mStreamer.primeInitialSnapshot(subChunkReqCount, &snapErr);
                if (auto const pose = mStreamer.sampleEntityAnchor({})) {
                    mCamera.seedFreeCamera(pose->x, pose->y, pose->z, pose->yaw, pose->pitch, pose->fov);
                } else {
                    auto const seed =
                        ReplayPacketStreamer::computeSafeSpawnAndInitialCamera(mStreamer.initialCameraPose());
                    mCamera.seedFreeCamera(seed.camX, seed.camY, seed.camZ, seed.camYaw, seed.camPitch, seed.camFov);
                }
            } else if (mHasLegacyData && !mLegacyData.samples.empty()) {
                auto const& s0 = mLegacyData.samples.front();
                mCamera.seedFreeCamera(s0.x, s0.y, s0.z, s0.yaw, s0.pitch, s0.fov);
            }
        }
        if (packetReplay && !primed) {
            ports::logWarn(
                "PacketReplaySession: primeInitialSnapshot failed on world entry: {}",
                snapErr.empty() ? "unknown error" : snapErr
            );
        }
    }

    bool const active = mActive.load(std::memory_order_acquire);
    bool const joined = hasJoinedReplayWorld();
    if (!active || !joined) {
        ReplayCameraController::FrameCameraOutput camOut{};
        {
            std::lock_guard lock(mMutex);
            camOut = mCamera.evaluateFrame(false, false, std::nullopt, std::nullopt, {}, ports::LivePose{});
        }
        if (camOut.clearOverride) {
            mRuntime.clearCameraOverride();
        }
        return;
    }

    uint64_t const           subChunkReqCount = mRuntime.subChunkRequestCount();
    std::vector<std::string> subChunkRequests = mRuntime.takePendingSubChunkRequests();
    ports::LivePose const    livePose         = mRuntime.readLivePose();

    bool                                      dispatchPacketBatch = false;
    ReplayCameraController::FrameCameraOutput camOut{};
    {
        std::lock_guard lock(mMutex);
        bool const      isPacketReplay = mStreamer.isOpen();
        bool const      liveSession    = mLiveSession;
        bool const      seekPending    = mSeekPending.load(std::memory_order_acquire);

        if (isPacketReplay) {
            mStreamer.tickSubChunkWaves(dtSeconds, subChunkReqCount, subChunkRequests);
            if (mStreamer.isInitialSnapshotDrained() && !seekPending) {
                auto const adv = mClock.advanceFrame(dtSeconds);
                if (adv.steps > 0 || adv.wrappedToStart) {
                    int const applied = mStreamer.stepTicks(adv.steps, adv.wrappedToStart, subChunkReqCount);
                    mClock.setAppliedTick(applied);
                }
            }
            dispatchPacketBatch = true;
        } else if (!seekPending) {
            (void)mClock.advanceFrame(dtSeconds);
        }

        syncAtomicsLocked();

        auto const                                 camSampleTime = mClock.cameraRenderSampleTime(true);
        std::optional<keyframe::CameraRenderState> followedAnchor;
        if (mCamera.isFollowingRecordedPlayer()) {
            auto const entSampleTime = mClock.entityRenderSampleTime(true);
            followedAnchor           = sampleEntityAnchorLocked(
                entSampleTime.value_or(ReplaySampleTime{mClock.currentTick(), 1}),
                mCamera.userSubjectChoice()
            );
        }

        camOut = mCamera.evaluateFrame(
            true,
            liveSession,
            camSampleTime,
            followedAnchor,
            [this](ReplaySampleTime const& time, std::string const& choice) {
                return sampleEntityAnchorLocked(time, choice);
            },
            livePose
        );
    }

    if (dispatchPacketBatch) {
        mStreamer.dispatchInjectBatch(mRuntime, true);
    }

    if (camOut.clearOverride) {
        mRuntime.clearCameraOverride();
    }
    if (camOut.setThirdPerson) {
        mRuntime.setThirdPerson(camOut.thirdPersonValue);
    }
    if (camOut.applyOverride) {
        mRuntime.applyCameraOverride(camOut.x, camOut.y, camOut.z, camOut.yaw, camOut.pitch, camOut.fov);
    }
}

void PacketReplaySession::setFullscreenNativeControl(bool enabled, bool suppressTimelinePreview) noexcept {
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
        isPacketReplay = mStreamer.isOpen();
        paused         = mClock.isPaused();
    }
    if (changed && active && !isPacketReplay) {
        mRuntime.setSimulationPaused(enabled ? false : paused);
    }
}

bool PacketReplaySession::isReplayWorldTransitioning() const noexcept { return mLifecycle.isTransitioning(); }

std::string PacketReplaySession::replayWorldStatusBanner() const { return mLifecycle.statusBanner(); }

std::vector<ports::WorldEntitySnapshot> PacketReplaySession::snapshotReplayWorldEntities() const {
    std::lock_guard lock(mMutex);
    if (mStreamer.isOpen()) {
        auto       entities = mStreamer.snapshotWorldEntities();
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

bool PacketReplaySession::isActive() const noexcept {
    return mActive.load(std::memory_order_acquire) || mLifecycle.phase() != ReplayWorldPhase::Idle;
}

bool PacketReplaySession::hasJoinedReplayWorld() const noexcept {
    if (!mActive.load(std::memory_order_acquire)) {
        return false;
    }
    if (mLiveSessionAtomic.load(std::memory_order_acquire)) {
        return true;
    }
    return mLifecycle.hasJoinedReplayWorld();
}

bool PacketReplaySession::isReplayWorldReady() const { return hasJoinedReplayWorld(); }

std::filesystem::path PacketReplaySession::getReplayFilePath() const {
    std::lock_guard lock(mMutex);
    return mReplayFilePath;
}

std::string PacketReplaySession::recordedGameVersion() const {
    std::lock_guard lock(mMutex);
    if (!mRecordedGameVersion.empty()) {
        return mRecordedGameVersion;
    }
    return ports::platformHost().currentGameVersion();
}

format::ReplayCompatibilityReport PacketReplaySession::compatibilityReport() const {
    std::lock_guard lock(mMutex);
    return mCompatibilityReport;
}

bool PacketReplaySession::isPaused() const {
    std::lock_guard lock(mMutex);
    return mClock.isPaused();
}

bool PacketReplaySession::setPaused(bool paused) {
    bool isPacketReplay   = false;
    bool fullscreenNative = false;
    bool changed          = false;
    {
        std::lock_guard lock(mMutex);
        changed = (mClock.isPaused() != paused);
        mClock.setPaused(paused);
        isPacketReplay   = mStreamer.isOpen();
        fullscreenNative = mFullscreenNativeControl;
    }
    if (changed) {
        mRuntime.setSimulationPaused((isPacketReplay || fullscreenNative) ? false : paused);
    }
    return true;
}

int PacketReplaySession::getCurrentTick() const { return mCurrentTickAtomic.load(std::memory_order_acquire); }

int PacketReplaySession::getAppliedReplayTick() const { return mAppliedTickAtomic.load(std::memory_order_acquire); }

int PacketReplaySession::getTotalTicks() const {
    std::lock_guard lock(mMutex);
    return mClock.totalTicks();
}

float PacketReplaySession::previewPartialTick() const noexcept {
    return mPreviewPartialTickAtomic.load(std::memory_order_acquire);
}

bool PacketReplaySession::isSeekPending() const noexcept { return mSeekPending.load(std::memory_order_acquire); }

void PacketReplaySession::requestSeek(int tick) {
    bool const joined = hasJoinedReplayWorld();
    (void)mRuntime.takePendingSubChunkRequests();
    uint64_t const subChunkReqCount = mRuntime.subChunkRequestCount();

    std::lock_guard lock(mMutex);
    int const       maxTick = std::max(0, mClock.totalTicks() - 1);
    int const       clamped = std::clamp(tick, 0, maxTick);

    if (mStreamer.isOpen() && joined) {
        mSeekPending.store(true, std::memory_order_release);
        std::string seekErr;
        if (!mStreamer.seekToTick(clamped, subChunkReqCount, &seekErr)) {
            ports::logWarn(
                "PacketReplaySession: seekToTick({}) failed: {}",
                clamped,
                seekErr.empty() ? "unknown error" : seekErr
            );
        }
        mClock.seek(clamped);
        mClock.setAppliedTick(clamped);
        syncAtomicsLocked();
        mSeekPending.store(false, std::memory_order_release);
        return;
    }

    mClock.seek(clamped);
    mClock.setAppliedTick(clamped);
    syncAtomicsLocked();
}

float PacketReplaySession::getPlaybackSpeed() const {
    std::lock_guard lock(mMutex);
    return mClock.playbackSpeed();
}

void PacketReplaySession::adjustPlaybackSpeed(int direction) {
    bool  changed        = false;
    bool  isPacketReplay = false;
    float newSpeed       = 1.0f;
    {
        std::lock_guard lock(mMutex);
        float const     prev = mClock.playbackSpeed();
        mClock.adjustPlaybackSpeed(direction);
        newSpeed       = mClock.playbackSpeed();
        changed        = (newSpeed != prev);
        isPacketReplay = mStreamer.isOpen();
    }
    if (changed) {
        mRuntime.setSimulationTimeScale(isPacketReplay ? 1.0f : newSpeed);
    }
}

void PacketReplaySession::setPlaybackSpeed(float speed) {
    bool  changed        = false;
    bool  isPacketReplay = false;
    float newSpeed       = 1.0f;
    {
        std::lock_guard lock(mMutex);
        float const     prev = mClock.playbackSpeed();
        mClock.setPlaybackSpeed(speed);
        newSpeed       = mClock.playbackSpeed();
        changed        = (newSpeed != prev);
        isPacketReplay = mStreamer.isOpen();
    }
    if (changed) {
        mRuntime.setSimulationTimeScale(isPacketReplay ? 1.0f : newSpeed);
    }
}

void PacketReplaySession::setClipSpeedScale(float scale) noexcept {
    std::lock_guard lock(mMutex);
    mClock.setClipSpeedScale(scale);
}

std::vector<int> PacketReplaySession::getDimensionTransitionTicks() const { return {}; }

void PacketReplaySession::setPreviewFreezeTrack(state::editing::model::FreezeTrack const& track) {
    std::lock_guard lock(mMutex);
    mClock.setFreezeTrack(track);
}

std::optional<ReplaySampleTime> PacketReplaySession::getEntityRenderSampleTime() const noexcept {
    if (!hasJoinedReplayWorld()) {
        return std::nullopt;
    }
    std::lock_guard lock(mMutex);
    return mClock.entityRenderSampleTime(true);
}

std::optional<ReplaySampleTime> PacketReplaySession::getCameraRenderSampleTime() const noexcept {
    if (!hasJoinedReplayWorld()) {
        return std::nullopt;
    }
    std::lock_guard lock(mMutex);
    return mClock.cameraRenderSampleTime(true);
}

std::optional<keyframe::CameraRenderState>
PacketReplaySession::sampleEntityAnchor(ReplaySampleTime const& time, std::string const& choice) const {
    std::lock_guard lock(mMutex);
    return sampleEntityAnchorLocked(time, choice);
}

state::editing::model::Vec3 PacketReplaySession::clipCameraRay(
    state::editing::model::Vec3 const& anchor,
    state::editing::model::Vec3 const& target
) const {
    (void)anchor;
    return target;
}

std::optional<ports::CapturedCameraPose> PacketReplaySession::captureClientCamera() const {
    ports::LivePose const livePose = mRuntime.readLivePose();
    bool const            joined   = hasJoinedReplayWorld();

    std::lock_guard                            lock(mMutex);
    std::optional<keyframe::CameraRenderState> followedAnchor;
    if (mCamera.isFollowingRecordedPlayer()) {
        if (auto const sampleTime = mClock.entityRenderSampleTime(joined || mActive.load(std::memory_order_acquire))) {
            followedAnchor = sampleEntityAnchorLocked(*sampleTime, mCamera.userSubjectChoice());
        }
    }
    return mCamera.captureClientCamera(followedAnchor, livePose);
}

ports::OrbitCameraSnapshot PacketReplaySession::thirdPersonOrbitSnapshot() const {
    std::lock_guard lock(mMutex);
    return mCamera.thirdPersonOrbitSnapshot();
}

std::string PacketReplaySession::userReplaySubjectChoice() const {
    std::lock_guard lock(mMutex);
    return mCamera.userSubjectChoice();
}

void PacketReplaySession::setReplaySubjectChoice(std::string choice) {
    std::lock_guard lock(mMutex);
    mCamera.setSubjectChoice(std::move(choice));
}

std::optional<int64_t> PacketReplaySession::resolveReplaySubjectRawId(std::string const& choice) const {
    std::lock_guard lock(mMutex);
    return mStreamer.resolveSubjectRawId(choice);
}

bool PacketReplaySession::isFollowingRecordedPlayer() const noexcept {
    return mFollowingRecordedPlayerAtomic.load(std::memory_order_acquire);
}

void PacketReplaySession::setFollowRecordedPlayer(bool follow) {
    std::lock_guard lock(mMutex);
    mCamera.setFollowRecordedPlayer(follow);
    mFollowingRecordedPlayerAtomic.store(follow, std::memory_order_release);
}

bool PacketReplaySession::isFollowThirdPerson() const noexcept {
    return mFollowThirdPersonAtomic.load(std::memory_order_acquire);
}

void PacketReplaySession::setFollowThirdPerson(bool thirdPerson) {
    std::lock_guard lock(mMutex);
    mCamera.setFollowThirdPerson(thirdPerson);
    mFollowThirdPersonAtomic.store(thirdPerson, std::memory_order_release);
}

void PacketReplaySession::adjustThirdPersonOrbit(float deltaYaw, float deltaPitch, float deltaDistance) {
    std::lock_guard lock(mMutex);
    mCamera.adjustThirdPersonOrbit(deltaYaw, deltaPitch, deltaDistance);
}

void PacketReplaySession::adjustFreeCamera(float forward, float right, float up, float deltaYaw, float deltaPitch) {
    std::lock_guard lock(mMutex);
    mCamera.adjustFreeCamera(forward, right, up, deltaYaw, deltaPitch);
}

void PacketReplaySession::resetThirdPersonOrbit() {
    std::lock_guard lock(mMutex);
    mCamera.resetThirdPersonOrbit();
}

void PacketReplaySession::requestParkObserver(keyframe::CameraRenderState const& pose) {
    std::lock_guard lock(mMutex);
    mCamera.parkObserver(pose);
}

void PacketReplaySession::requestTeleportToRecordedPlayer() {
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

std::vector<ports::ReplayPlayerInfo> PacketReplaySession::replayPlayers() const {
    std::lock_guard                      lock(mMutex);
    std::vector<ports::ReplayPlayerInfo> out;
    if (mStreamer.isOpen()) {
        out = mStreamer.replayPlayers();
        for (auto const& snap : mStreamer.snapshotWorldEntities()) {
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

std::vector<ports::ReplayEntityInfo> PacketReplaySession::replayEntities() const {
    std::lock_guard                      lock(mMutex);
    auto const                           cam = mCamera.freeCamera();
    std::vector<ports::ReplayEntityInfo> out;
    if (mStreamer.isOpen()) {
        out = mStreamer.replayEntities(cam.x, cam.y, cam.z);
        for (auto const& snap : mStreamer.snapshotWorldEntities()) {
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

void PacketReplaySession::saveLayoutPreferences() {
    SaveLayoutPreferencesFn fn;
    {
        std::lock_guard lock(mMutex);
        fn = mSaveLayoutFn;
    }
    if (fn) {
        fn();
    }
}

void PacketReplaySession::clearSessionStateLocked() noexcept {
    mActive.store(false, std::memory_order_release);
    mLiveSession = false;
    mLiveSessionAtomic.store(false, std::memory_order_release);
    mSeekPending.store(false, std::memory_order_release);
    mStreamer.close();
    mHasLegacyData = false;
    mLegacyData    = {};
    mCachedLiveEntities.clear();
    mReplayFilePath.clear();
    mRecordedGameVersion.clear();
    mCompatibilityReport = {};
    mClock.reset(0, false);
    mFullscreenNativeControl = false;
    mCamera.reset();
    syncAtomicsLocked();
}

void PacketReplaySession::syncAtomicsLocked() noexcept {
    mCurrentTickAtomic.store(mClock.currentTick(), std::memory_order_release);
    mAppliedTickAtomic.store(mClock.appliedTick(), std::memory_order_release);
    mPreviewPartialTickAtomic.store(mClock.previewPartialTick(), std::memory_order_release);
    mFollowingRecordedPlayerAtomic.store(mCamera.isFollowingRecordedPlayer(), std::memory_order_release);
    mFollowThirdPersonAtomic.store(mCamera.isFollowThirdPerson(), std::memory_order_release);
}

std::optional<keyframe::CameraRenderState>
PacketReplaySession::sampleEntityAnchorLocked(ReplaySampleTime const& time, std::string_view choice) const {
    if (mStreamer.isOpen()) {
        if (auto const pose = mStreamer.sampleEntityAnchor(choice)) {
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
