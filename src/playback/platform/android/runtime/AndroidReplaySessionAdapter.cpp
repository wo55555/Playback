#include "playback/platform/android/runtime/AndroidReplaySessionAdapter.h"

#include "playback/core/replay/ReplayTypes.h"
#include "playback/core/ui/TouchJoystickModel.h"
#include "playback/core/util/PathUtf8.h"
#include "playback/keyframe/CameraFollowMath.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/platform/android/runtime/AndroidReplayWorld.h"
#include "playback/platform/common/StbImageCodec.h"
#include "playback/ports/PlatformHost.h"
#include "playback/state/EditorLayoutStore.h"
#include "playback/utils/PathUtils.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <iomanip>
#include <sstream>
#include <system_error>
#include <utility>

namespace playback::platform::android {

namespace {

[[nodiscard]] std::string makeRecordingName() {
    auto const now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm    tm{};
#if defined(_WIN32)
    localtime_s(&tm, &now);
#else
    localtime_r(&now, &tm);
#endif
    std::ostringstream oss;
    oss << "Replay " << std::put_time(&tm, "%Y-%m-%d %H-%M-%S");
    return oss.str();
}

[[nodiscard]] float lerpAngleDeg(float a, float b, float t) noexcept {
    float const diff = std::remainder(b - a, 360.0f);
    return keyframe::wrapFollowDegrees(a + diff * t);
}

[[nodiscard]] keyframe::CameraRenderState
interpolateSamples(std::vector<AndroidRecordedSample> const& samples, double tick) noexcept {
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

    auto const it = std::lower_bound(
        samples.begin(),
        samples.end(),
        tick,
        [](AndroidRecordedSample const& s, double target) { return static_cast<double>(s.tick) < target; }
    );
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

[[nodiscard]] std::optional<keyframe::CameraRenderState> sampleReplayEntityAnchor(
    AndroidReplayData const&                     replay,
    std::vector<state::ViewportEntityView> const& liveEntities,
    double                                       tick,
    std::string_view                             subject
) {
    if (subject.empty()) {
        if (!replay.samples.empty()) {
            return interpolateSamples(replay.samples, tick);
        }
        for (auto const& ent : replay.entities) {
            if (ent.isRecorder) {
                return keyframe::CameraRenderState{ent.x, ent.y + 1.62f, ent.z, 0.0f, 0.0f, 0.0f, 70.0f};
            }
        }
        return std::nullopt;
    }

    for (auto const& ent : replay.entities) {
        if (ent.id == subject) {
            float const eyeHeight = ent.isPlayer ? 1.62f : 1.5f;
            return keyframe::CameraRenderState{ent.x, ent.y + eyeHeight, ent.z, 0.0f, 0.0f, 0.0f, 70.0f};
        }
    }
    for (auto const& live : liveEntities) {
        if (live.choice == subject) {
            float const eyeHeight = live.player ? std::min(1.62f, live.height) : live.height * 0.85f;
            return keyframe::CameraRenderState{live.x, live.y + eyeHeight, live.z, 0.0f, 0.0f, 0.0f, 70.0f};
        }
    }
    return std::nullopt;
}

} // namespace

AndroidReplaySessionAdapter::AndroidReplaySessionAdapter()
: mAlive(std::make_shared<std::atomic<bool>>(true)),
  mActiveReplay(std::make_shared<AndroidReplayData>()) {}

AndroidReplaySessionAdapter::~AndroidReplaySessionAdapter() {
    mAlive->store(false, std::memory_order_release);
}

void AndroidReplaySessionAdapter::initialize(AndroidGameBridge bridge) {
    AndroidGameBridge bridgeCopy;
    {
        std::lock_guard lock(mMutex);
        mBridge          = std::move(bridge);
        mOrphanSweepDone = false;
        bridgeCopy       = mBridge;
    }
    sweepOrphanWorldsIfIdle(bridgeCopy);
}

std::filesystem::path AndroidReplaySessionAdapter::replaysDir() const { return utils::PathUtils::getReplaysDir(); }

std::string AndroidReplaySessionAdapter::runtimeGameVersionLocked() const {
    if (mBridge.currentGameVersion) {
        return mBridge.currentGameVersion();
    }
    return "1.26.20";
}

int AndroidReplaySessionAdapter::runtimeProtocolVersionLocked() const {
    if (mBridge.currentProtocolVersion) {
        return mBridge.currentProtocolVersion();
    }
    return 0;
}

void AndroidReplaySessionAdapter::clearReplayDataLocked() {
    mHasActiveReplay.store(false, std::memory_order_release);
    mLiveSession  = false;
    mActiveReplay = std::make_shared<AndroidReplayData>();
    mActiveReplayPath.clear();
    mPaused          = true;
    mCurrentTick     = 0;
    mTotalTicks      = 0;
    mTickAccumulator = 0.0f;
    mPlaybackSpeed   = 1.0f;
    mCurrentTickAtomic.store(0, std::memory_order_release);
    mPreviewPartialTick.store(0.0f, std::memory_order_release);
    mClipSpeedScale.store(1.0f, std::memory_order_release);
    mFollowingRecordedPlayer.store(false, std::memory_order_release);
    mFollowThirdPerson.store(false, std::memory_order_release);
    mReplaySubjectChoice.clear();
    mHasAppliedCameraPose = false;
}

void AndroidReplaySessionAdapter::seedFreeCameraFromReplayLocked() {
    if (mActiveReplay && !mActiveReplay->samples.empty()) {
        auto const& s = mActiveReplay->samples.front();
        mFreeX        = s.x;
        mFreeY        = s.y;
        mFreeZ        = s.z;
        mFreeYaw      = s.yaw;
        mFreePitch    = std::clamp(s.pitch, -89.9f, 89.9f);
        mFreeFov      = s.fov > 1.0f ? s.fov : 70.0f;
    } else {
        mFreeX     = 0.0f;
        mFreeY     = 72.0f;
        mFreeZ     = 0.0f;
        mFreeYaw   = 0.0f;
        mFreePitch = 0.0f;
        mFreeFov   = 70.0f;
    }
    mLastAppliedCameraPose = {mFreeX, mFreeY, mFreeZ, mFreeYaw, mFreePitch, 0.0f, mFreeFov};
    mHasAppliedCameraPose  = true;
}

void AndroidReplaySessionAdapter::sweepOrphanWorldsIfIdle(AndroidGameBridge const& bridge) {
    if (mWorldPhase.load(std::memory_order_acquire) != ReplayWorldPhase::Idle) {
        return;
    }
    bool const inWorld  = bridge.isInWorld ? bridge.isInWorld() : false;
    bool const inServer = bridge.isInServer ? bridge.isInServer() : false;
    if (inWorld || inServer) {
        return;
    }
    std::filesystem::path const worldsRoot = bridge.worldsRootPath ? bridge.worldsRootPath() : std::filesystem::path{};
    if (worldsRoot.empty()) {
        return;
    }

    auto const staleIds = findStaleReplayWorldIds(worldsRoot);
    for (auto const& staleId : staleIds) {
        ports::logInfo("AndroidReplaySessionAdapter: sweeping stale replay world id={}", staleId);
        if (bridge.deleteWorldAsync) {
            bridge.deleteWorldAsync(staleId, worldsRoot);
        } else {
            std::error_code ec;
            std::filesystem::remove_all(worldsRoot / core::util::utf8ToPath(staleId), ec);
        }
    }
    std::lock_guard lock(mMutex);
    mOrphanSweepDone = true;
}

std::optional<keyframe::CameraRenderState>
AndroidReplaySessionAdapter::sampleReplayPoseLocked(double tick, std::string_view subject) const {
    if (!mActiveReplay) {
        return std::nullopt;
    }
    return sampleReplayEntityAnchor(*mActiveReplay, mCachedLiveEntities, tick, subject);
}

void AndroidReplaySessionAdapter::enterLiveSession() {
    if (isReplayWorldTransitioning()) {
        return;
    }

    AndroidGameBridge bridgeCopy;
    {
        std::lock_guard lock(mMutex);
        bridgeCopy = mBridge;
    }

    AndroidGameBridge::LivePose            livePose;
    std::vector<state::ViewportEntityView> liveEntities;
    if (bridgeCopy.readLivePose) livePose = bridgeCopy.readLivePose();
    if (bridgeCopy.queryWorldEntities) liveEntities = bridgeCopy.queryWorldEntities();

    std::lock_guard lock(mMutex);
    if (!mHasActiveReplay.load(std::memory_order_acquire)) {
        auto liveReplay                     = std::make_shared<AndroidReplayData>();
        liveReplay->entry.replayId          = "live-session";
        liveReplay->entry.replayName        = "Live Session";
        liveReplay->entry.worldName         = "Live World";
        liveReplay->entry.gameVersion       = runtimeGameVersionLocked();
        liveReplay->entry.protocolVersion   = runtimeProtocolVersionLocked();
        liveReplay->entry.compatibilityMode = core::format::ReplayCompatibilityMode::SameProtocol;
        liveReplay->entry.totalTicks        = 600;
        liveReplay->entry.durationTicks     = 600;
        liveReplay->entry.canOpen           = true;

        AndroidRecordedSample s0;
        s0.tick  = 0;
        s0.x     = livePose.valid ? livePose.x : 0.0f;
        s0.y     = livePose.valid ? livePose.y : 72.0f;
        s0.z     = livePose.valid ? livePose.z : 0.0f;
        s0.yaw   = livePose.valid ? livePose.yaw : 0.0f;
        s0.pitch = livePose.valid ? livePose.pitch : 0.0f;
        s0.fov   = livePose.valid ? livePose.fov : 70.0f;
        liveReplay->samples.push_back(s0);

        auto sEnd = s0;
        sEnd.tick = 600;
        liveReplay->samples.push_back(sEnd);

        AndroidRecordedEntity rec;
        rec.id         = "";
        rec.name       = "Recorder";
        rec.x          = s0.x;
        rec.y          = s0.y - 1.62f;
        rec.z          = s0.z;
        rec.isPlayer   = true;
        rec.isRecorder = true;
        liveReplay->entities.push_back(std::move(rec));

        mActiveReplay = std::move(liveReplay);
        mActiveReplayPath.clear();
        mLiveSession     = true;
        mCurrentTick     = 0;
        mTotalTicks      = 600;
        mTickAccumulator = 0.0f;
        mPlaybackSpeed   = 1.0f;
        mPaused          = true;
        mCurrentTickAtomic.store(0, std::memory_order_release);
        mPreviewPartialTick.store(0.0f, std::memory_order_release);
        mClipSpeedScale.store(1.0f, std::memory_order_release);
        seedFreeCameraFromReplayLocked();
        mWorldPhase.store(ReplayWorldPhase::Idle, std::memory_order_release);
        mHasActiveReplay.store(true, std::memory_order_release);
    } else if (livePose.valid) {
        mFreeX                 = livePose.x;
        mFreeY                 = livePose.y;
        mFreeZ                 = livePose.z;
        mFreeYaw               = livePose.yaw;
        mFreePitch             = std::clamp(livePose.pitch, -89.9f, 89.9f);
        mFreeFov               = livePose.fov > 1.0f ? livePose.fov : 70.0f;
        mLastAppliedCameraPose = {mFreeX, mFreeY, mFreeZ, mFreeYaw, mFreePitch, 0.0f, mFreeFov};
        mHasAppliedCameraPose  = true;
    }

    mCachedLiveEntities = std::move(liveEntities);
}

void AndroidReplaySessionAdapter::exitLiveSession() { requestStop(); }

bool AndroidReplaySessionAdapter::startRecording() {
    AndroidGameBridge bridgeCopy;
    {
        std::lock_guard lock(mMutex);
        bridgeCopy = mBridge;
    }

    AndroidGameBridge::LivePose            livePose;
    std::vector<state::ViewportEntityView> liveEntities;
    if (bridgeCopy.readLivePose) livePose = bridgeCopy.readLivePose();
    if (bridgeCopy.queryWorldEntities) liveEntities = bridgeCopy.queryWorldEntities();

    std::lock_guard lock(mMutex);
    mRecordedSamples.clear();
    mRecordedEntities.clear();
    mRecordedTicks.store(0, std::memory_order_release);
    mRecordedPacketCount.store(0, std::memory_order_release);
    mRecordedWorldName       = "Minecraft World";
    mRecordedGameVersion     = runtimeGameVersionLocked();
    mRecordedProtocolVersion = runtimeProtocolVersionLocked();

    AndroidRecordedSample s0;
    s0.tick  = 0;
    s0.x     = livePose.valid ? livePose.x : 0.0f;
    s0.y     = livePose.valid ? livePose.y : 72.0f;
    s0.z     = livePose.valid ? livePose.z : 0.0f;
    s0.yaw   = livePose.valid ? livePose.yaw : 0.0f;
    s0.pitch = livePose.valid ? livePose.pitch : 0.0f;
    s0.fov   = livePose.valid ? livePose.fov : 70.0f;
    mRecordedSamples.push_back(s0);

    AndroidRecordedEntity recorder;
    recorder.id         = "";
    recorder.name       = "Recorder";
    recorder.x          = s0.x;
    recorder.y          = s0.y - 1.62f;
    recorder.z          = s0.z;
    recorder.isPlayer   = true;
    recorder.isRecorder = true;
    mRecordedEntities.push_back(std::move(recorder));

    for (auto const& ent : liveEntities) {
        if (ent.recorder) continue;
        AndroidRecordedEntity re;
        re.id         = ent.choice;
        re.name       = ent.label;
        re.x          = ent.x;
        re.y          = ent.y;
        re.z          = ent.z;
        re.isPlayer   = ent.player;
        re.isRecorder = false;
        mRecordedEntities.push_back(std::move(re));
    }

    mRecordingPaused.store(false, std::memory_order_release);
    mRecording.store(true, std::memory_order_release);
    return true;
}

bool AndroidReplaySessionAdapter::toggleRecordingPause() {
    if (!mRecording.load(std::memory_order_acquire)) return false;
    bool const next = !mRecordingPaused.load(std::memory_order_acquire);
    mRecordingPaused.store(next, std::memory_order_release);
    return true;
}

bool AndroidReplaySessionAdapter::stopRecordingAndSave() {
    if (!mRecording.load(std::memory_order_acquire)) return false;

    std::function<bool(std::vector<uint8_t>&, int&, int&)> captureFn;
    {
        std::lock_guard lock(mMutex);
        captureFn = mBridge.captureFrameRgba;
    }

    std::vector<uint8_t> thumbnailPng;
    if (captureFn) {
        std::vector<uint8_t> rgba;
        int                  w = 0;
        int                  h = 0;
        if (captureFn(rgba, w, h) && w > 0 && h > 0
            && rgba.size() >= static_cast<size_t>(w) * static_cast<size_t>(h) * 4u) {
            (void)common::encodeRgbaPngToMemory(
                static_cast<uint32_t>(w),
                static_cast<uint32_t>(h),
                rgba.data(),
                static_cast<uint32_t>(w) * 4u,
                thumbnailPng,
                true
            );
        }
    }

    AndroidReplayData data;
    {
        std::lock_guard lock(mMutex);
        mRecording.store(false, std::memory_order_release);
        mRecordingPaused.store(false, std::memory_order_release);

        data.entry.replayName      = makeRecordingName();
        data.entry.worldName       = mRecordedWorldName;
        data.entry.gameVersion     = mRecordedGameVersion;
        data.entry.protocolVersion = mRecordedProtocolVersion;
        data.entry.totalTicks      = std::max(1, mRecordedTicks.load(std::memory_order_acquire));
        data.entry.durationTicks   = data.entry.totalTicks;
        data.samples               = mRecordedSamples;
        data.entities              = mRecordedEntities;
    }

    std::filesystem::path savedPath;
    std::string           error;
    bool const            ok = AndroidReplayStore::saveRecordedReplay(replaysDir(), data, thumbnailPng, savedPath, error);
    if (!ok) {
        ports::logError("Failed to save Android replay: {}", error);
        return false;
    }

    ports::logInfo("Saved Android replay to {}", core::util::pathToUtf8(savedPath));
    return true;
}

bool AndroidReplaySessionAdapter::isRecording() const noexcept { return mRecording.load(std::memory_order_acquire); }

bool AndroidReplaySessionAdapter::isRecordingPaused() const noexcept {
    return mRecording.load(std::memory_order_acquire) && mRecordingPaused.load(std::memory_order_acquire);
}

int AndroidReplaySessionAdapter::recordedTicks() const noexcept {
    return mRecordedTicks.load(std::memory_order_acquire);
}

uint64_t AndroidReplaySessionAdapter::recordedPacketCount() const noexcept {
    return mRecordedPacketCount.load(std::memory_order_acquire);
}

void AndroidReplaySessionAdapter::onGameTick(int tickDelta, uint32_t packetsThisTick) {
    if (!mRecording.load(std::memory_order_acquire) || mRecordingPaused.load(std::memory_order_acquire)) {
        return;
    }

    int const clampedDelta = std::max(0, tickDelta);
    int const newTick      = mRecordedTicks.fetch_add(clampedDelta, std::memory_order_acq_rel) + clampedDelta;
    mRecordedPacketCount.fetch_add(packetsThisTick, std::memory_order_acq_rel);

    std::function<AndroidGameBridge::LivePose()>            poseFn;
    std::function<std::vector<state::ViewportEntityView>()> entitiesFn;
    {
        std::lock_guard lock(mMutex);
        poseFn = mBridge.readLivePose;
        if (clampedDelta > 0 && (newTick % 20 == 0)) {
            entitiesFn = mBridge.queryWorldEntities;
        }
    }

    AndroidGameBridge::LivePose pose;
    if (poseFn) pose = poseFn();

    std::vector<state::ViewportEntityView> polledEntities;
    if (entitiesFn) polledEntities = entitiesFn();

    std::lock_guard lock(mMutex);
    if (!mRecording.load(std::memory_order_acquire)) return;

    if (pose.valid && (clampedDelta > 0 || mRecordedSamples.empty())) {
        AndroidRecordedSample s;
        s.tick        = newTick;
        s.x           = pose.x;
        s.y           = pose.y;
        s.z           = pose.z;
        s.yaw         = pose.yaw;
        s.pitch       = pose.pitch;
        s.fov         = pose.fov > 1.0f ? pose.fov : 70.0f;
        s.packetCount = packetsThisTick;
        mRecordedSamples.push_back(s);
    } else if (!mRecordedSamples.empty()) {
        mRecordedSamples.back().packetCount += packetsThisTick;
    }

    if (!polledEntities.empty()) {
        mRecordedEntities.clear();
        AndroidRecordedEntity recorder;
        recorder.id         = "";
        recorder.name       = "Recorder";
        recorder.x          = pose.valid ? pose.x : 0.0f;
        recorder.y          = pose.valid ? pose.y - 1.62f : 70.0f;
        recorder.z          = pose.valid ? pose.z : 0.0f;
        recorder.isPlayer   = true;
        recorder.isRecorder = true;
        mRecordedEntities.push_back(std::move(recorder));
        for (auto const& ent : polledEntities) {
            if (ent.recorder) continue;
            AndroidRecordedEntity re;
            re.id         = ent.choice;
            re.name       = ent.label;
            re.x          = ent.x;
            re.y          = ent.y;
            re.z          = ent.z;
            re.isPlayer   = ent.player;
            re.isRecorder = false;
            mRecordedEntities.push_back(std::move(re));
        }
    }
}

bool AndroidReplaySessionAdapter::isReplayWorldTransitioning() const noexcept {
    ReplayWorldPhase const phase = mWorldPhase.load(std::memory_order_acquire);
    return phase == ReplayWorldPhase::LeavingExistingWorld || phase == ReplayWorldPhase::LaunchingWorld
        || phase == ReplayWorldPhase::LeavingReplayWorld || phase == ReplayWorldPhase::DeletingWorld;
}

std::string AndroidReplaySessionAdapter::replayWorldStatusBanner() const {
    switch (mWorldPhase.load(std::memory_order_acquire)) {
    case ReplayWorldPhase::LeavingExistingWorld:
    case ReplayWorldPhase::LaunchingWorld:
        return "Opening replay world...";
    case ReplayWorldPhase::LeavingReplayWorld:
    case ReplayWorldPhase::DeletingWorld:
        return "Closing replay world...";
    case ReplayWorldPhase::Idle:
    case ReplayWorldPhase::InReplayWorld:
    default:
        return {};
    }
}

bool AndroidReplaySessionAdapter::start(std::filesystem::path const& filePath) {
    if (isReplayWorldTransitioning()) {
        return false;
    }
    if (filePath.empty()) {
        return false;
    }

    AndroidGameBridge bridgeSnap;
    std::string       gameVer;
    int               protoVer = 0;
    {
        std::lock_guard lock(mMutex);
        bridgeSnap = mBridge;
        gameVer    = runtimeGameVersionLocked();
        protoVer   = runtimeProtocolVersionLocked();
    }

    bool const                  currentInWorld    = bridgeSnap.isInWorld ? bridgeSnap.isInWorld() : false;
    bool const                  currentInServer   = bridgeSnap.isInServer ? bridgeSnap.isInServer() : false;
    std::filesystem::path const currentWorldsRoot =
        bridgeSnap.worldsRootPath ? bridgeSnap.worldsRootPath() : std::filesystem::path{};
    bool const hasWorldBridge =
        static_cast<bool>(bridgeSnap.launchReplayWorldAsync) && static_cast<bool>(bridgeSnap.worldsRootPath);
    bool const canLaunchNow = !bridgeSnap.canLaunchReplayWorld || bridgeSnap.canLaunchReplayWorld();

    AndroidReplayData loaded;
    std::string       err;
    if (!AndroidReplayStore::loadReplay(filePath, loaded, err, gameVer, protoVer)) {
        ports::logWarn("AndroidReplaySessionAdapter: failed to load replay {}: {}", core::util::pathToUtf8(filePath), err);
        return false;
    }

    bool        pendingLeaveExistingWorld = false;
    bool        pendingLaunchWorld        = false;
    std::string pendingLaunchWorldId;
    std::string pendingLaunchLevelName;

    {
        std::lock_guard lock(mMutex);
        *mActiveReplay    = std::move(loaded);
        mActiveReplayPath = filePath;
        mLiveSession      = false;
        mTotalTicks       = std::max(0, mActiveReplay->entry.totalTicks);
        mCurrentTick      = 0;
        mTickAccumulator  = 0.0f;
        mPlaybackSpeed    = 1.0f;
        mPaused           = true;
        mCurrentTickAtomic.store(0, std::memory_order_release);
        mPreviewPartialTick.store(0.0f, std::memory_order_release);
        mClipSpeedScale.store(1.0f, std::memory_order_release);
        mFollowingRecordedPlayer.store(false, std::memory_order_release);
        mFollowThirdPerson.store(false, std::memory_order_release);
        mReplaySubjectChoice.clear();
        seedFreeCameraFromReplayLocked();

        if (hasWorldBridge && canLaunchNow && !currentWorldsRoot.empty()) {
            AndroidReplayWorldSpec spec;
            spec.levelName        = "Playback Replay";
            spec.useVoidGenerator = false;
            if (!mActiveReplay->samples.empty()) {
                auto const& s0 = mActiveReplay->samples.front();
                spec.spawnX    = static_cast<int32_t>(std::llround(s0.x));
                spec.spawnY    = std::clamp(static_cast<int32_t>(std::llround(s0.y)), 4, 240);
                spec.spawnZ    = static_cast<int32_t>(std::llround(s0.z));
                spec.timeOfDay = s0.timeOfDay;
            } else {
                spec.spawnX = 0;
                spec.spawnY = 72;
                spec.spawnZ = 0;
            }

            std::string const newWorldId = createReplayWorldId();
            std::string       worldErr;
            if (!createReplayWorldDirectory(currentWorldsRoot, newWorldId, spec, worldErr)) {
                ports::logError("AndroidReplaySessionAdapter: failed to create replay world: {}", worldErr);
                clearReplayDataLocked();
                return false;
            }

            if (mWorldPhase.load(std::memory_order_acquire) == ReplayWorldPhase::InReplayWorld
                && !mLaunchedReplayWorldId.empty()) {
                mPendingDeleteWorldId = std::move(mLaunchedReplayWorldId);
            }
            mLaunchedReplayWorldId  = newWorldId;
            mPendingLaunchLevelName = spec.levelName;
            mHasActiveReplay.store(true, std::memory_order_release);

            if (currentInWorld || currentInServer) {
                mWorldPhase.store(ReplayWorldPhase::LeavingExistingWorld, std::memory_order_release);
                mWorldPhaseElapsedSec     = 0.0f;
                mLeaveSettleSec           = 0.0f;
                pendingLeaveExistingWorld = currentInWorld;
            } else {
                mWorldPhase.store(ReplayWorldPhase::LaunchingWorld, std::memory_order_release);
                mWorldPhaseElapsedSec  = 0.0f;
                mLaunchSettleSec       = 0.0f;
                mLaunchCallInFlight    = true;
                mLaunchResultReady     = false;
                mLaunchResultOk        = false;
                mLaunchResultError.clear();
                pendingLaunchWorldId   = newWorldId;
                pendingLaunchLevelName = spec.levelName;
                pendingLaunchWorld     = true;
            }
        } else if (currentInWorld) {
            mWorldPhase.store(ReplayWorldPhase::Idle, std::memory_order_release);
            mHasActiveReplay.store(true, std::memory_order_release);
        } else {
            ports::logWarn("AndroidReplaySessionAdapter: replay world launcher not ready and not in world");
            clearReplayDataLocked();
            return false;
        }
    }

    if (pendingLeaveExistingWorld && bridgeSnap.requestLeaveGameAsync) {
        bridgeSnap.requestLeaveGameAsync();
    }
    if (pendingLaunchWorld && bridgeSnap.launchReplayWorldAsync && !pendingLaunchWorldId.empty()) {
        auto alive = mAlive;
        bridgeSnap.launchReplayWorldAsync(
            pendingLaunchWorldId,
            pendingLaunchLevelName,
            [this, alive = std::move(alive), pendingLaunchWorldId](bool ok, std::string error) {
                if (!alive->load(std::memory_order_acquire)) return;
                std::lock_guard lock(mMutex);
                if (mWorldPhase.load(std::memory_order_acquire) == ReplayWorldPhase::LaunchingWorld
                    && mLaunchedReplayWorldId == pendingLaunchWorldId) {
                    mLaunchCallInFlight = false;
                    mLaunchResultReady  = true;
                    mLaunchResultOk     = ok;
                    mLaunchResultError  = std::move(error);
                }
            }
        );
    }

    return true;
}

void AndroidReplaySessionAdapter::requestStop() {
    AndroidGameBridge bridgeCopy;
    bool              shouldRequestLeave = false;

    {
        std::lock_guard lock(mMutex);
        bridgeCopy = mBridge;
        mPaused    = true;
        mFollowingRecordedPlayer.store(false, std::memory_order_release);
        mFollowThirdPerson.store(false, std::memory_order_release);

        ReplayWorldPhase const phase = mWorldPhase.load(std::memory_order_acquire);
        if ((phase == ReplayWorldPhase::InReplayWorld || phase == ReplayWorldPhase::LaunchingWorld
             || phase == ReplayWorldPhase::LeavingExistingWorld)
            && !mLaunchedReplayWorldId.empty()) {
            mPendingDeleteWorldId = std::move(mLaunchedReplayWorldId);
            mLaunchedReplayWorldId.clear();
            mPendingLaunchLevelName.clear();
            mWorldPhase.store(ReplayWorldPhase::LeavingReplayWorld, std::memory_order_release);
            mWorldPhaseElapsedSec = 0.0f;
            mLeaveGraceSec        = 0.0f;
            mLaunchCallInFlight   = false;
            mLaunchResultReady    = false;
            mLaunchResultError.clear();
            shouldRequestLeave    = true;
        } else if (phase != ReplayWorldPhase::LeavingReplayWorld && phase != ReplayWorldPhase::DeletingWorld) {
            clearReplayDataLocked();
            mWorldPhase.store(ReplayWorldPhase::Idle, std::memory_order_release);
        }
    }

    bool const inWorld = bridgeCopy.isInWorld ? bridgeCopy.isInWorld() : false;
    if (inWorld) {
        if (bridgeCopy.setSimPaused) bridgeCopy.setSimPaused(false);
        if (bridgeCopy.setSimTimeScale) bridgeCopy.setSimTimeScale(1.0f);
        if (bridgeCopy.setHudHidden) bridgeCopy.setHudHidden(false);
        if (bridgeCopy.setThirdPerson) bridgeCopy.setThirdPerson(false);
    }
    if (shouldRequestLeave && bridgeCopy.requestLeaveGameAsync) {
        bridgeCopy.requestLeaveGameAsync();
    }
}

bool AndroidReplaySessionAdapter::requestReloadCurrentReplay(int restoreTick) {
    std::filesystem::path targetPath;
    std::string           gameVer;
    int                   protoVer = 0;
    {
        std::lock_guard lock(mMutex);
        if (!mHasActiveReplay.load(std::memory_order_acquire) || mActiveReplayPath.empty()) {
            return false;
        }
        targetPath = mActiveReplayPath;
        gameVer    = runtimeGameVersionLocked();
        protoVer   = runtimeProtocolVersionLocked();
    }

    AndroidReplayData reloaded;
    std::string       err;
    if (!AndroidReplayStore::loadReplay(targetPath, reloaded, err, gameVer, protoVer)) {
        ports::logWarn("AndroidReplaySessionAdapter: reload failed for {}: {}", core::util::pathToUtf8(targetPath), err);
        return false;
    }

    std::lock_guard lock(mMutex);
    *mActiveReplay   = std::move(reloaded);
    mTotalTicks      = std::max(0, mActiveReplay->entry.totalTicks);
    mCurrentTick     = std::clamp(restoreTick, 0, mTotalTicks);
    mTickAccumulator = 0.0f;
    mCurrentTickAtomic.store(mCurrentTick, std::memory_order_release);
    mPreviewPartialTick.store(0.0f, std::memory_order_release);
    return true;
}

bool AndroidReplaySessionAdapter::isActive() const noexcept {
    ReplayWorldPhase const phase = mWorldPhase.load(std::memory_order_acquire);
    return mHasActiveReplay.load(std::memory_order_acquire) || phase != ReplayWorldPhase::Idle;
}

bool AndroidReplaySessionAdapter::hasJoinedReplayWorld() const noexcept {
    ReplayWorldPhase const phase = mWorldPhase.load(std::memory_order_acquire);
    if (phase == ReplayWorldPhase::InReplayWorld) {
        return true;
    }
    if (phase == ReplayWorldPhase::Idle) {
        return mHasActiveReplay.load(std::memory_order_acquire);
    }
    return false;
}

bool AndroidReplaySessionAdapter::isReplayWorldReady() const { return hasJoinedReplayWorld(); }

std::filesystem::path AndroidReplaySessionAdapter::getReplayFilePath() const {
    std::lock_guard lock(mMutex);
    return mActiveReplayPath;
}

std::string AndroidReplaySessionAdapter::recordedGameVersion() const {
    std::lock_guard lock(mMutex);
    if (mActiveReplay && !mActiveReplay->entry.gameVersion.empty()) {
        return mActiveReplay->entry.gameVersion;
    }
    return runtimeGameVersionLocked();
}

core::format::ReplayCompatibilityReport AndroidReplaySessionAdapter::compatibilityReport() const {
    std::lock_guard                         lock(mMutex);
    core::format::ReplayCompatibilityReport report;
    if (mActiveReplay) {
        report.mode = mActiveReplay->entry.compatibilityMode;
    } else {
        report.mode = core::format::ReplayCompatibilityMode::SameProtocol;
    }
    return report;
}

bool AndroidReplaySessionAdapter::isPaused() const {
    std::lock_guard lock(mMutex);
    return mPaused;
}

bool AndroidReplaySessionAdapter::setPaused(bool paused) {
    std::lock_guard lock(mMutex);
    mPaused = paused;
    return true;
}

int AndroidReplaySessionAdapter::getCurrentTick() const {
    return mCurrentTickAtomic.load(std::memory_order_acquire);
}

int AndroidReplaySessionAdapter::getAppliedReplayTick() const {
    return mCurrentTickAtomic.load(std::memory_order_acquire);
}

int AndroidReplaySessionAdapter::getTotalTicks() const {
    std::lock_guard lock(mMutex);
    return mTotalTicks;
}

float AndroidReplaySessionAdapter::previewPartialTick() const noexcept {
    return mPreviewPartialTick.load(std::memory_order_acquire);
}

bool AndroidReplaySessionAdapter::isSeekPending() const noexcept { return false; }

void AndroidReplaySessionAdapter::requestSeek(int tick) {
    std::lock_guard lock(mMutex);
    mCurrentTick     = std::clamp(tick, 0, std::max(0, mTotalTicks));
    mTickAccumulator = 0.0f;
    mCurrentTickAtomic.store(mCurrentTick, std::memory_order_release);
    mPreviewPartialTick.store(0.0f, std::memory_order_release);
}

float AndroidReplaySessionAdapter::getPlaybackSpeed() const {
    std::lock_guard lock(mMutex);
    return mPlaybackSpeed;
}

void AndroidReplaySessionAdapter::adjustPlaybackSpeed(int direction) {
    std::lock_guard lock(mMutex);
    auto const&     speeds  = core::replay::PlaybackSpeeds;
    size_t          nearest = 0;
    for (size_t i = 1; i < speeds.size(); ++i) {
        if (std::abs(speeds[i] - mPlaybackSpeed) < std::abs(speeds[nearest] - mPlaybackSpeed)) {
            nearest = i;
        }
    }
    size_t const next = static_cast<size_t>(
        std::clamp(static_cast<int>(nearest) + (direction < 0 ? -1 : 1), 0, static_cast<int>(speeds.size() - 1))
    );
    mPlaybackSpeed = speeds[next];
}

void AndroidReplaySessionAdapter::setPlaybackSpeed(float speed) {
    if (!std::isfinite(speed)) return;
    std::lock_guard lock(mMutex);
    auto const&     speeds  = core::replay::PlaybackSpeeds;
    size_t          nearest = 0;
    for (size_t i = 1; i < speeds.size(); ++i) {
        if (std::abs(speeds[i] - speed) < std::abs(speeds[nearest] - speed)) {
            nearest = i;
        }
    }
    mPlaybackSpeed = speeds[nearest];
}

void AndroidReplaySessionAdapter::setClipSpeedScale(float scale) noexcept {
    if (!std::isfinite(scale) || scale <= 0.0f) {
        mClipSpeedScale.store(1.0f, std::memory_order_release);
        return;
    }
    mClipSpeedScale.store(std::clamp(scale, 0.01f, 32.0f), std::memory_order_release);
}

std::vector<int> AndroidReplaySessionAdapter::getDimensionTransitionTicks() const { return {}; }

void AndroidReplaySessionAdapter::setPreviewFreezeTrack(state::editing::model::FreezeTrack const& track) {
    (void)track;
}

std::optional<core::replay::ReplaySampleTime>
AndroidReplaySessionAdapter::getEntityRenderSampleTime() const noexcept {
    if (!hasJoinedReplayWorld()) {
        return std::nullopt;
    }
    int const   tick    = std::max(0, mCurrentTickAtomic.load(std::memory_order_acquire));
    float const partial = std::clamp(mPreviewPartialTick.load(std::memory_order_acquire), 0.0f, 0.999f);
    return core::replay::ReplaySampleTime::fromPreview(tick, partial)
        .value_or(core::replay::ReplaySampleTime{tick, 1});
}

std::optional<core::replay::ReplaySampleTime>
AndroidReplaySessionAdapter::getCameraRenderSampleTime() const noexcept {
    return getEntityRenderSampleTime();
}

std::optional<keyframe::CameraRenderState> AndroidReplaySessionAdapter::sampleEntityAnchor(
    core::replay::ReplaySampleTime const& time,
    std::string const&                    choice
) const {
    std::lock_guard lock(mMutex);
    return sampleReplayPoseLocked(static_cast<double>(time.value()), choice);
}

state::editing::model::Vec3 AndroidReplaySessionAdapter::clipCameraRay(
    state::editing::model::Vec3 const& anchor,
    state::editing::model::Vec3 const& target
) const {
    (void)anchor;
    return target;
}

std::optional<ports::CapturedCameraPose> AndroidReplaySessionAdapter::captureClientCamera() const {
    std::lock_guard lock(mMutex);
    if (mFollowingRecordedPlayer.load(std::memory_order_acquire)) {
        double const tick = static_cast<double>(mCurrentTick) + static_cast<double>(mTickAccumulator);
        if (auto const eye = sampleReplayPoseLocked(tick, mReplaySubjectChoice)) {
            keyframe::CameraRenderState pose = *eye;
            if (mFollowThirdPerson.load(std::memory_order_acquire)) {
                pose = keyframe::computeCustomThirdPersonPose(
                           *eye,
                           mOrbitOffset,
                           mOrbitDist,
                           mOrbitYaw,
                           mOrbitPitch,
                           0.0f,
                           eye->fov,
                           false
                )
                           .camera;
            }
            return ports::CapturedCameraPose{pose.x, pose.y, pose.z, pose.yaw, pose.pitch, pose.roll, pose.fov};
        }
    }
    if (mHasAppliedCameraPose) {
        auto const& p = mLastAppliedCameraPose;
        return ports::CapturedCameraPose{p.x, p.y, p.z, p.yaw, p.pitch, p.roll, p.fov};
    }
    return ports::CapturedCameraPose{mFreeX, mFreeY, mFreeZ, mFreeYaw, mFreePitch, 0.0f, mFreeFov};
}

ports::OrbitCameraSnapshot AndroidReplaySessionAdapter::thirdPersonOrbitSnapshot() const {
    std::lock_guard lock(mMutex);
    return ports::OrbitCameraSnapshot{
        .offset   = mOrbitOffset,
        .distance = mOrbitDist,
        .yaw      = mOrbitYaw,
        .pitch    = mOrbitPitch,
        .fov      = mFreeFov,
    };
}

std::string AndroidReplaySessionAdapter::userReplaySubjectChoice() const {
    std::lock_guard lock(mMutex);
    return mReplaySubjectChoice;
}

void AndroidReplaySessionAdapter::setReplaySubjectChoice(std::string choice) {
    std::lock_guard lock(mMutex);
    mReplaySubjectChoice = std::move(choice);
}

bool AndroidReplaySessionAdapter::isFollowingRecordedPlayer() const noexcept {
    return mFollowingRecordedPlayer.load(std::memory_order_acquire);
}

void AndroidReplaySessionAdapter::setFollowRecordedPlayer(bool follow) {
    mFollowingRecordedPlayer.store(follow, std::memory_order_release);
}

bool AndroidReplaySessionAdapter::isFollowThirdPerson() const noexcept {
    return mFollowThirdPerson.load(std::memory_order_acquire);
}

void AndroidReplaySessionAdapter::setFollowThirdPerson(bool thirdPerson) {
    mFollowThirdPerson.store(thirdPerson, std::memory_order_release);
}

void AndroidReplaySessionAdapter::adjustThirdPersonOrbit(float deltaYaw, float deltaPitch, float deltaDistance) {
    std::lock_guard lock(mMutex);
    float const     dYaw   = std::isfinite(deltaYaw) ? deltaYaw : 0.0f;
    float const     dPitch = std::isfinite(deltaPitch) ? deltaPitch : 0.0f;
    float const     dDist  = std::isfinite(deltaDistance) ? deltaDistance : 0.0f;
    mOrbitYaw              = keyframe::wrapFollowDegrees(mOrbitYaw + dYaw);
    mOrbitPitch            = std::clamp(mOrbitPitch + dPitch, -89.0f, 89.0f);
    if (dDist != 0.0f) {
        float const scaled = dDist * std::clamp(mOrbitDist * 0.25f, 0.35f, 3.0f);
        mOrbitDist         = std::clamp(mOrbitDist + scaled, 1.0f, 32.0f);
    }
}

void AndroidReplaySessionAdapter::adjustFreeCamera(
    float forward,
    float right,
    float up,
    float deltaYaw,
    float deltaPitch
) {
    if (mFollowingRecordedPlayer.load(std::memory_order_acquire)) {
        return;
    }
    std::lock_guard lock(mMutex);
    float const     sanitizePitch = std::clamp(mFreePitch, -89.9f, 89.9f);
    auto const      next          = core::ui::applyFreeCameraStep(
        {mFreeX, mFreeY, mFreeZ, mFreeYaw, sanitizePitch},
        forward,
        right,
        up,
        deltaYaw,
        deltaPitch
    );
    mFreeX                 = next.x;
    mFreeY                 = next.y;
    mFreeZ                 = next.z;
    mFreeYaw               = next.yawDeg;
    mFreePitch             = std::clamp(next.pitchDeg, -89.9f, 89.9f);
    mLastAppliedCameraPose = {mFreeX, mFreeY, mFreeZ, mFreeYaw, mFreePitch, 0.0f, mFreeFov};
    mHasAppliedCameraPose  = true;
}

void AndroidReplaySessionAdapter::resetThirdPersonOrbit() {
    std::lock_guard lock(mMutex);
    mOrbitYaw    = 0.0f;
    mOrbitPitch  = 15.0f;
    mOrbitDist   = 4.0f;
    mOrbitOffset = {0.0f, 0.0f, 0.0f};
}

void AndroidReplaySessionAdapter::requestParkObserver(keyframe::CameraRenderState const& pose) {
    std::lock_guard lock(mMutex);
    mFreeX                 = pose.x;
    mFreeY                 = pose.y;
    mFreeZ                 = pose.z;
    mFreeYaw               = pose.yaw;
    mFreePitch             = std::clamp(pose.pitch, -89.9f, 89.9f);
    mFreeFov               = pose.fov > 1.0f ? pose.fov : 70.0f;
    mLastAppliedCameraPose = {mFreeX, mFreeY, mFreeZ, mFreeYaw, mFreePitch, pose.roll, mFreeFov};
    mHasAppliedCameraPose  = true;
}

void AndroidReplaySessionAdapter::requestTeleportToRecordedPlayer() {
    std::lock_guard lock(mMutex);
    double const    tick = static_cast<double>(mCurrentTick) + static_cast<double>(mTickAccumulator);
    if (auto const eye = sampleReplayPoseLocked(tick, {})) {
        mFollowingRecordedPlayer.store(false, std::memory_order_release);
        auto const placed      = keyframe::placeBesideEntity(*eye);
        mFreeX                 = placed.x;
        mFreeY                 = placed.y;
        mFreeZ                 = placed.z;
        mFreeYaw               = placed.yaw;
        mFreePitch             = std::clamp(placed.pitch, -89.9f, 89.9f);
        mFreeFov               = placed.fov > 1.0f ? placed.fov : 70.0f;
        mLastAppliedCameraPose = {mFreeX, mFreeY, mFreeZ, mFreeYaw, mFreePitch, 0.0f, mFreeFov};
        mHasAppliedCameraPose  = true;
    }
}

std::vector<ports::ReplayPlayerInfo> AndroidReplaySessionAdapter::replayPlayers() const {
    std::lock_guard                      lock(mMutex);
    std::vector<ports::ReplayPlayerInfo> out;
    if (mActiveReplay) {
        for (auto const& ent : mActiveReplay->entities) {
            if (ent.isPlayer) {
                out.push_back({ent.id, ent.name, ent.isRecorder, true});
            }
        }
    }
    for (auto const& live : mCachedLiveEntities) {
        if (!live.player) continue;
        bool const exists = std::any_of(out.begin(), out.end(), [&](auto const& existing) {
            return existing.uuid == live.choice;
        });
        if (!exists) {
            out.push_back({live.choice, live.label, live.recorder, true});
        }
    }
    return out;
}

std::vector<ports::ReplayEntityInfo> AndroidReplaySessionAdapter::replayEntities() const {
    std::lock_guard                      lock(mMutex);
    std::vector<ports::ReplayEntityInfo> out;
    if (mActiveReplay) {
        for (auto const& ent : mActiveReplay->entities) {
            out.push_back({
                ent.id,
                ent.name,
                0,
                ent.x,
                ent.y,
                ent.z,
                ent.isPlayer ? 1.8f : 1.5f,
                0.0f,
                ent.isRecorder,
                ent.isPlayer,
                !ent.isPlayer,
            });
        }
    }
    for (auto const& live : mCachedLiveEntities) {
        bool const exists = std::any_of(out.begin(), out.end(), [&](auto const& existing) {
            return existing.choice == live.choice;
        });
        if (!exists) {
            out.push_back({
                live.choice,
                live.label,
                live.filter,
                live.x,
                live.y,
                live.z,
                live.height,
                live.distance,
                live.recorder,
                live.player,
                live.mob,
            });
        }
    }
    return out;
}

void AndroidReplaySessionAdapter::saveLayoutPreferences() { state::saveEditorLayoutPreferences(); }

void AndroidReplaySessionAdapter::tickFrame(float dtSeconds) {
    float const dt = std::isfinite(dtSeconds) ? std::clamp(dtSeconds, 0.0f, 0.25f) : 0.0f;

    AndroidGameBridge bridgeCopy;
    bool              checkOrphanSweep = false;
    {
        std::lock_guard lock(mMutex);
        bridgeCopy = mBridge;
        checkOrphanSweep =
            !mOrphanSweepDone && mWorldPhase.load(std::memory_order_acquire) == ReplayWorldPhase::Idle;
    }

    if (checkOrphanSweep) {
        sweepOrphanWorldsIfIdle(bridgeCopy);
    }

    bool const                  inWorld    = bridgeCopy.isInWorld ? bridgeCopy.isInWorld() : false;
    bool const                  inServer   = bridgeCopy.isInServer ? bridgeCopy.isInServer() : false;
    bool const                  leaveDone  = bridgeCopy.isLeaveGameDone ? bridgeCopy.isLeaveGameDone() : true;
    std::filesystem::path const worldsRoot =
        bridgeCopy.worldsRootPath ? bridgeCopy.worldsRootPath() : std::filesystem::path{};

    std::vector<std::string> worldIdsToDelete;
    bool                     shouldRequestLeave = false;
    bool                     shouldLaunchWorld  = false;
    std::string              launchWorldId;
    std::string              launchLevelName;

    bool                        readyForCamera  = false;
    bool                        pausedSnapshot  = true;
    float                       speedSnapshot   = 1.0f;
    bool                        followingSnap   = false;
    bool                        thirdPersonSnap = false;
    std::string                 subjectSnap;
    int                         currentTickSnap = 0;
    float                       partialSnap     = 0.0f;
    keyframe::CameraRenderState freeCamSnap{};
    state::editing::model::Vec3 orbitOffsetSnap{};
    float                       orbitDistSnap  = 4.0f;
    float                       orbitYawSnap   = 0.0f;
    float                       orbitPitchSnap = 15.0f;

    {
        std::lock_guard lock(mMutex);

        switch (mWorldPhase.load(std::memory_order_acquire)) {
        case ReplayWorldPhase::Idle:
            break;
        case ReplayWorldPhase::LeavingExistingWorld: {
            mWorldPhaseElapsedSec += dt;
            if (!inWorld && !inServer && leaveDone) {
                mLeaveSettleSec += dt;
                if (mLeaveSettleSec >= 0.4f) {
                    if (!mPendingDeleteWorldId.empty()) {
                        worldIdsToDelete.push_back(std::move(mPendingDeleteWorldId));
                        mPendingDeleteWorldId.clear();
                    }
                    mWorldPhase.store(ReplayWorldPhase::LaunchingWorld, std::memory_order_release);
                    mWorldPhaseElapsedSec = 0.0f;
                    mLeaveSettleSec       = 0.0f;
                    mLaunchSettleSec      = 0.0f;
                    mLaunchCallInFlight   = true;
                    mLaunchResultReady    = false;
                    mLaunchResultOk       = false;
                    mLaunchResultError.clear();
                    shouldLaunchWorld = true;
                    launchWorldId     = mLaunchedReplayWorldId;
                    launchLevelName   = mPendingLaunchLevelName;
                }
            } else {
                mLeaveSettleSec = 0.0f;
            }
            if (!shouldLaunchWorld && mWorldPhaseElapsedSec >= 30.0f) {
                if (!mLaunchedReplayWorldId.empty()) {
                    worldIdsToDelete.push_back(std::move(mLaunchedReplayWorldId));
                    mLaunchedReplayWorldId.clear();
                }
                if (!mPendingDeleteWorldId.empty()) {
                    if (!inWorld && !inServer) {
                        worldIdsToDelete.push_back(std::move(mPendingDeleteWorldId));
                    } else {
                        mOrphanSweepDone = false;
                    }
                    mPendingDeleteWorldId.clear();
                }
                mPendingLaunchLevelName.clear();
                clearReplayDataLocked();
                mWorldPhase.store(ReplayWorldPhase::Idle, std::memory_order_release);
                mWorldPhaseElapsedSec = 0.0f;
                mLeaveSettleSec       = 0.0f;
                ports::logWarn("AndroidReplaySessionAdapter: timed out leaving existing world");
            }
            break;
        }
        case ReplayWorldPhase::LaunchingWorld: {
            mWorldPhaseElapsedSec += dt;
            if (mLaunchResultReady && !mLaunchResultOk) {
                if (!mLaunchedReplayWorldId.empty()) {
                    if (!inWorld && !inServer) {
                        worldIdsToDelete.push_back(std::move(mLaunchedReplayWorldId));
                    } else {
                        mOrphanSweepDone = false;
                    }
                    mLaunchedReplayWorldId.clear();
                }
                mPendingLaunchLevelName.clear();
                std::string const errMsg = std::move(mLaunchResultError);
                mLaunchCallInFlight      = false;
                mLaunchResultReady       = false;
                mLaunchResultError.clear();
                clearReplayDataLocked();
                mWorldPhase.store(ReplayWorldPhase::Idle, std::memory_order_release);
                mWorldPhaseElapsedSec = 0.0f;
                mLaunchSettleSec      = 0.0f;
                ports::logWarn(
                    "AndroidReplaySessionAdapter: replay world launch failed: {}",
                    errMsg.empty() ? "unknown error" : errMsg
                );
            } else if (inWorld) {
                mLaunchSettleSec += dt;
                if (mLaunchSettleSec >= 0.5f) {
                    ports::logInfo(
                        "AndroidReplaySessionAdapter: entered replay world id={} elapsed={:.1f}s",
                        mLaunchedReplayWorldId,
                        mWorldPhaseElapsedSec
                    );
                    mWorldPhase.store(ReplayWorldPhase::InReplayWorld, std::memory_order_release);
                    mWorldPhaseElapsedSec = 0.0f;
                    mLaunchSettleSec      = 0.0f;
                    mPaused               = true;
                    seedFreeCameraFromReplayLocked();
                }
            } else {
                mLaunchSettleSec = 0.0f;
            }

            if (mWorldPhase.load(std::memory_order_acquire) == ReplayWorldPhase::LaunchingWorld
                && mWorldPhaseElapsedSec >= 120.0f) {
                std::string failedId = std::move(mLaunchedReplayWorldId);
                mLaunchedReplayWorldId.clear();
                mPendingLaunchLevelName.clear();
                mLaunchCallInFlight = false;
                mLaunchResultReady  = false;
                mLaunchResultError.clear();
                ports::logWarn(
                    "AndroidReplaySessionAdapter: timed out launching replay world id={} inWorld={} inServer={}",
                    failedId,
                    inWorld,
                    inServer
                );
                if ((inWorld || inServer) && !failedId.empty()) {
                    mPendingDeleteWorldId = std::move(failedId);
                    mWorldPhase.store(ReplayWorldPhase::LeavingReplayWorld, std::memory_order_release);
                    mWorldPhaseElapsedSec = 0.0f;
                    mLeaveGraceSec        = 0.0f;
                    shouldRequestLeave    = true;
                } else {
                    if (!failedId.empty()) {
                        worldIdsToDelete.push_back(std::move(failedId));
                    }
                    clearReplayDataLocked();
                    mWorldPhase.store(ReplayWorldPhase::Idle, std::memory_order_release);
                    mWorldPhaseElapsedSec = 0.0f;
                    mLaunchSettleSec      = 0.0f;
                }
            }
            break;
        }
        case ReplayWorldPhase::InReplayWorld:
            if (!inWorld && !inServer) {
                ports::logInfo(
                    "AndroidReplaySessionAdapter: left replay world externally id={}",
                    mLaunchedReplayWorldId
                );
                mPendingLaunchLevelName.clear();
                if (!mLaunchedReplayWorldId.empty()) {
                    mPendingDeleteWorldId = std::move(mLaunchedReplayWorldId);
                    mLaunchedReplayWorldId.clear();
                    mWorldPhase.store(ReplayWorldPhase::DeletingWorld, std::memory_order_release);
                    mWorldPhaseElapsedSec = 0.0f;
                    mLeaveGraceSec        = 0.0f;
                } else {
                    clearReplayDataLocked();
                    mWorldPhase.store(ReplayWorldPhase::Idle, std::memory_order_release);
                    mWorldPhaseElapsedSec = 0.0f;
                }
            }
            break;
        case ReplayWorldPhase::LeavingReplayWorld: {
            mWorldPhaseElapsedSec += dt;
            if (!inWorld && !inServer && leaveDone) {
                mWorldPhase.store(ReplayWorldPhase::DeletingWorld, std::memory_order_release);
                mLeaveGraceSec = 0.0f;
            } else if (mWorldPhaseElapsedSec >= 30.0f) {
                ports::logWarn(
                    "AndroidReplaySessionAdapter: leaving replay world timed out id={} inWorld={} inServer={} "
                    "leaveDone={}; deferring cleanup to orphan sweep",
                    mPendingDeleteWorldId,
                    inWorld,
                    inServer,
                    leaveDone
                );
                mPendingDeleteWorldId.clear();
                mOrphanSweepDone = false;
                clearReplayDataLocked();
                mWorldPhase.store(ReplayWorldPhase::Idle, std::memory_order_release);
                mWorldPhaseElapsedSec = 0.0f;
                mLeaveGraceSec        = 0.0f;
            }
            break;
        }
        case ReplayWorldPhase::DeletingWorld: {
            mWorldPhaseElapsedSec += dt;
            bool const readyToDelete = (!inWorld && !inServer && leaveDone);
            if (readyToDelete) {
                mLeaveGraceSec += dt;
            } else {
                mLeaveGraceSec = 0.0f;
            }
            if (readyToDelete && mLeaveGraceSec >= 1.0f) {
                if (!mPendingDeleteWorldId.empty()) {
                    ports::logInfo(
                        "AndroidReplaySessionAdapter: scheduling cleanup of replay world id={}",
                        mPendingDeleteWorldId
                    );
                    worldIdsToDelete.push_back(std::move(mPendingDeleteWorldId));
                    mPendingDeleteWorldId.clear();
                }
                clearReplayDataLocked();
                mWorldPhase.store(ReplayWorldPhase::Idle, std::memory_order_release);
                mWorldPhaseElapsedSec = 0.0f;
                mLeaveGraceSec        = 0.0f;
            } else if (mWorldPhaseElapsedSec >= 30.0f) {
                ports::logWarn(
                    "AndroidReplaySessionAdapter: deleting replay world timed out id={} inWorld={} inServer={} "
                    "leaveDone={}; deferring cleanup to orphan sweep",
                    mPendingDeleteWorldId,
                    inWorld,
                    inServer,
                    leaveDone
                );
                mPendingDeleteWorldId.clear();
                mOrphanSweepDone = false;
                clearReplayDataLocked();
                mWorldPhase.store(ReplayWorldPhase::Idle, std::memory_order_release);
                mWorldPhaseElapsedSec = 0.0f;
                mLeaveGraceSec        = 0.0f;
            }
            break;
        }
        }

        // Advance replay playback clock when joined & unpaused.
        readyForCamera = hasJoinedReplayWorld();
        if (readyForCamera && !mPaused && mTotalTicks > 0) {
            float const clipScale = mClipSpeedScale.load(std::memory_order_acquire);
            float const effSpeed  = std::clamp(mPlaybackSpeed * clipScale, 0.01f, 32.0f);
            mTickAccumulator += dt * 20.0f * effSpeed;
            while (mTickAccumulator >= 1.0f) {
                mTickAccumulator -= 1.0f;
                ++mCurrentTick;
                if (mCurrentTick > mTotalTicks) {
                    mCurrentTick = 0;
                }
            }
            mCurrentTickAtomic.store(mCurrentTick, std::memory_order_release);
            mPreviewPartialTick.store(std::clamp(mTickAccumulator, 0.0f, 0.999f), std::memory_order_release);
        }

        pausedSnapshot  = mPaused;
        speedSnapshot   = mPlaybackSpeed;
        followingSnap   = mFollowingRecordedPlayer.load(std::memory_order_acquire);
        thirdPersonSnap = mFollowThirdPerson.load(std::memory_order_acquire);
        subjectSnap     = mReplaySubjectChoice;
        currentTickSnap = mCurrentTick;
        partialSnap     = std::clamp(mTickAccumulator, 0.0f, 0.999f);
        freeCamSnap     = {mFreeX, mFreeY, mFreeZ, mFreeYaw, mFreePitch, 0.0f, mFreeFov};
        orbitOffsetSnap = mOrbitOffset;
        orbitDistSnap   = mOrbitDist;
        orbitYawSnap    = mOrbitYaw;
        orbitPitchSnap  = mOrbitPitch;
    }

    // Perform world lifecycle bridge operations outside mMutex.
    if (!worldsRoot.empty()) {
        for (auto const& worldId : worldIdsToDelete) {
            if (bridgeCopy.deleteWorldAsync) {
                bridgeCopy.deleteWorldAsync(worldId, worldsRoot);
            } else {
                std::error_code ec;
                std::filesystem::remove_all(worldsRoot / core::util::utf8ToPath(worldId), ec);
            }
        }
    }
    if (shouldRequestLeave && bridgeCopy.requestLeaveGameAsync) {
        bridgeCopy.requestLeaveGameAsync();
    }
    if (shouldLaunchWorld && bridgeCopy.launchReplayWorldAsync && !launchWorldId.empty()) {
        auto alive = mAlive;
        bridgeCopy.launchReplayWorldAsync(
            launchWorldId,
            launchLevelName,
            [this, alive = std::move(alive), launchWorldId](bool ok, std::string error) {
                if (!alive->load(std::memory_order_acquire)) return;
                std::lock_guard lock(mMutex);
                if (mWorldPhase.load(std::memory_order_acquire) == ReplayWorldPhase::LaunchingWorld
                    && mLaunchedReplayWorldId == launchWorldId) {
                    mLaunchCallInFlight = false;
                    mLaunchResultReady  = true;
                    mLaunchResultOk     = ok;
                    mLaunchResultError  = std::move(error);
                }
            }
        );
    }

    if (bridgeCopy.queryWorldEntities && inWorld) {
        auto liveEntities = bridgeCopy.queryWorldEntities();
        std::lock_guard lock(mMutex);
        mCachedLiveEntities = std::move(liveEntities);
    }

    // Evaluate camera pose outside mMutex so CameraTimelineEvaluator callbacks never re-enter mMutex.
    if (!readyForCamera || !inWorld) {
        keyframe::setPreviewCameraApplied(false);
        return;
    }

    auto const sampleTime = core::replay::ReplaySampleTime::fromPreview(currentTickSnap, partialSnap)
                                .value_or(core::replay::ReplaySampleTime{std::max(0, currentTickSnap), 1});
    bool                        thirdPersonFlag       = false;
    bool                        previewTimelineDriven = false;
    keyframe::CameraRenderState cameraToApply         = freeCamSnap;

    if (followingSnap) {
        thirdPersonFlag = thirdPersonSnap;
        if (auto const eye = sampleEntityAnchor(sampleTime, subjectSnap)) {
            if (thirdPersonSnap) {
                auto const res = keyframe::computeCustomThirdPersonPose(
                    *eye,
                    orbitOffsetSnap,
                    orbitDistSnap,
                    orbitYawSnap,
                    orbitPitchSnap,
                    0.0f,
                    eye->fov,
                    false
                );
                cameraToApply = res.camera;
            } else {
                cameraToApply = *eye;
            }
        }
    } else if (auto const timeline = keyframe::currentCameraTimeline(keyframe::CameraTimelineSource::Preview)) {
        if (auto const shot = timeline->shotAt(currentTickSnap)) {
            previewTimelineDriven = true;
            if (shot.isEvaluatorDriven()) {
                if (auto const eval = timeline->sample(sampleTime)) {
                    cameraToApply = eval->state;
                }
            } else {
                thirdPersonFlag = (shot.mode == state::editing::model::CameraKeyframeMode::ThirdPerson);
                if (auto const eye = sampleEntityAnchor(sampleTime, shot.subject)) {
                    if (thirdPersonFlag) {
                        auto const res = keyframe::computeCustomThirdPersonPose(
                            *eye,
                            {0.0f, 0.0f, 0.0f},
                            4.0f,
                            eye->yaw,
                            15.0f,
                            0.0f,
                            eye->fov,
                            false
                        );
                        cameraToApply = res.camera;
                    } else {
                        cameraToApply = *eye;
                    }
                }
            }
        }
    }

    {
        std::lock_guard lock(mMutex);
        mLastAppliedCameraPose = cameraToApply;
        mHasAppliedCameraPose  = true;
    }
    keyframe::setLastPreviewPose(cameraToApply);
    keyframe::setPreviewCameraApplied(previewTimelineDriven);

    if (bridgeCopy.setSimPaused) bridgeCopy.setSimPaused(pausedSnapshot);
    if (bridgeCopy.setSimTimeScale) bridgeCopy.setSimTimeScale(speedSnapshot);
    if (bridgeCopy.setThirdPerson) bridgeCopy.setThirdPerson(thirdPersonFlag);
    if (bridgeCopy.applyCameraPose) {
        bridgeCopy.applyCameraPose(
            cameraToApply.x,
            cameraToApply.y,
            cameraToApply.z,
            cameraToApply.yaw,
            cameraToApply.pitch,
            cameraToApply.fov
        );
    }
}

} // namespace playback::platform::android
