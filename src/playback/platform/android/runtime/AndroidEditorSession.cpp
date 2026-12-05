#include "playback/platform/android/runtime/AndroidEditorSession.h"

#include "playback/core/i18n/I18n.h"
#include "playback/core/replay/ReplayTypes.h"
#include "playback/core/ui/TouchJoystickModel.h"
#include "playback/core/util/PathUtf8.h"
#include "playback/exporting/EncoderCatalog.h"
#include "playback/exporting/ExportPlanCompiler.h"
#include "playback/keyframe/CameraFollowMath.h"
#include "playback/keyframe/SpeedTimelineEvaluator.h"
#include "playback/platform/android/runtime/AndroidReplayWorld.h"
#include "playback/platform/common/StbImageCodec.h"
#include "playback/ports/PlatformHost.h"
#include "playback/state/editing/ClipOps.h"
#include "playback/state/editing/ProjectStore.h"
#include "playback/state/editing/commands/CommandFactory.h"
#include "playback/utils/PathUtils.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <iomanip>
#include <ranges>
#include <sstream>
#include <system_error>
#include <utility>

namespace playback::platform::android {

namespace {

using namespace playback::i18n::literals;

constexpr auto kAutosaveInterval = std::chrono::seconds(30);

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

[[nodiscard]] std::string replayPreferenceKey(std::filesystem::path const& path) {
    return core::util::normalizeForwardSlashes(core::util::pathToUtf8(path.lexically_normal()));
}

[[nodiscard]] float lerpAngleDeg(float a, float b, float t) noexcept {
    float diff = std::remainder(b - a, 360.0f);
    return keyframe::wrapFollowDegrees(a + diff * t);
}

[[nodiscard]] keyframe::CameraRenderState interpolateSamples(
    std::vector<AndroidRecordedSample> const& samples,
    double                                    tick
) noexcept {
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

    auto const& a = *std::prev(it);
    auto const& b = *it;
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
    AndroidReplayData const& replay,
    double                   tick,
    std::string_view         subject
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
    return std::nullopt;
}

[[nodiscard]] std::optional<state::editing::model::EditorStateExt>
resolveExportJobProject(state::editing::model::EditorStateExt const& project, state::QueuedExportJob const& job) {
    std::optional<state::editing::model::EditorStateExt> result;
    if (job.sceneId.empty()) {
        result = project;
    } else {
        auto const* scene = state::editing::ClipOps::findScene(project, job.sceneId);
        if (!scene) return std::nullopt;
        result = state::editing::ClipOps::buildProjectForScene(project, *scene);
    }
    if (job.settings.rangeMode == exporting::ExportRangeMode::SingleClip && job.settings.selectedClipIds.size() == 1) {
        if (auto const hit =
                state::editing::ClipOps::findClipWithCamera(*result, job.settings.selectedClipIds.front())) {
            state::editing::model::CameraEntity isolated = *hit.camera;
            isolated.enabled                             = true;
            for (auto& c : isolated.clips) {
                if (c.id == hit.clip->id) c.exportEnabled = true;
            }
            result->cameras = {std::move(isolated)};
        }
    }
    return result;
}

} // namespace

AndroidEditorSession& AndroidEditorSession::instance() {
    static AndroidEditorSession sInstance;
    return sInstance;
}

AndroidEditorSession::AndroidEditorSession()
: mActiveReplay(std::make_shared<AndroidReplayData>()),
  mBrowserSnapshot(std::make_shared<state::ReplayBrowserSnapshot>()) {
    rebuildStateLocked();
}

AndroidEditorSession::~AndroidEditorSession() {
    std::lock_guard lock(mMutex);
    flushProjectOnCloseLocked();
    keyframe::clearCameraTimeline(keyframe::CameraTimelineSource::Preview);
}

void AndroidEditorSession::initialize(AndroidGameBridge bridge) {
    std::lock_guard lock(mMutex);
    mBridge = std::move(bridge);
    refreshBrowserLocked();
    rebuildStateLocked();
}

std::filesystem::path AndroidEditorSession::replaysDir() const { return utils::PathUtils::getReplaysDir(); }

std::string AndroidEditorSession::runtimeGameVersionLocked() const {
    if (mBridge.currentGameVersion) {
        return mBridge.currentGameVersion();
    }
    return "1.26.20";
}

int AndroidEditorSession::runtimeProtocolVersionLocked() const {
    if (mBridge.currentProtocolVersion) {
        return mBridge.currentProtocolVersion();
    }
    return 0;
}

void AndroidEditorSession::refreshBrowserLocked() {
    auto snapshot = std::make_shared<state::ReplayBrowserSnapshot>(AndroidReplayStore::scanReplays(
        replaysDir(),
        runtimeGameVersionLocked(),
        runtimeProtocolVersionLocked(),
        ++mBrowserRevision
    ));
    mBrowserSnapshot = std::move(snapshot);
}

void AndroidEditorSession::openBrowser() {
    std::lock_guard lock(mMutex);
    mBrowserVisible = true;
    mBrowserError.clear();
    refreshBrowserLocked();
    rebuildStateLocked();
}

void AndroidEditorSession::closeBrowser() {
    std::lock_guard lock(mMutex);
    mBrowserVisible = false;
    mBrowserError.clear();
    rebuildStateLocked();
}

void AndroidEditorSession::toggleBrowser() {
    std::lock_guard lock(mMutex);
    mBrowserVisible = !mBrowserVisible;
    mBrowserError.clear();
    if (mBrowserVisible) {
        refreshBrowserLocked();
    }
    rebuildStateLocked();
}

void AndroidEditorSession::openLiveEditor() {
    if (isReplayWorldTransitioning()) {
        return;
    }

    AndroidGameBridge::LivePose            livePose;
    std::vector<state::ViewportEntityView> liveEntities;
    std::string                            gameVer;
    int                                    protoVer = 0;

    {
        std::lock_guard lock(mMutex);
        if (mBridge.readLivePose) livePose = mBridge.readLivePose();
        if (mBridge.queryWorldEntities) liveEntities = mBridge.queryWorldEntities();
        gameVer  = runtimeGameVersionLocked();
        protoVer = runtimeProtocolVersionLocked();

        if (!mHasActiveReplay) {
            auto liveReplay                    = std::make_shared<AndroidReplayData>();
            liveReplay->entry.replayId         = "live-session";
            liveReplay->entry.replayName       = "Live Session";
            liveReplay->entry.worldName        = "Live World";
            liveReplay->entry.gameVersion      = gameVer;
            liveReplay->entry.protocolVersion  = protoVer;
            liveReplay->entry.compatibilityMode = core::format::ReplayCompatibilityMode::SameProtocol;
            liveReplay->entry.totalTicks       = 600;
            liveReplay->entry.durationTicks    = 600;
            liveReplay->entry.canOpen          = true;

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

            mActiveReplay    = std::move(liveReplay);
            mHasActiveReplay = true;
            mActiveReplayPath.clear();
            mCurrentTick     = 0;
            mTotalTicks      = 600;
            mTickAccumulator = 0.0f;
            mPlaybackSpeed   = 1.0f;
            seedFreeCameraFromReplayLocked();
            ensureProjectLocked(mTotalTicks, {});
        } else if (livePose.valid) {
            mFreeX     = livePose.x;
            mFreeY     = livePose.y;
            mFreeZ     = livePose.z;
            mFreeYaw   = livePose.yaw;
            mFreePitch = std::clamp(livePose.pitch, -89.9f, 89.9f);
            mFreeFov   = livePose.fov > 1.0f ? livePose.fov : 70.0f;
        }

        mReplayVisible  = true;
        mEditorVisible  = true;
        mBrowserVisible = false;
        mHudVisible     = true;
        mPaused         = true;
        syncLiveEntitiesLocked(std::move(liveEntities));
        publishCameraTimelineLocked();
        rebuildStateLocked();
    }
}

void AndroidEditorSession::clearReplayEditorStateLocked() {
    clearExportLocked(false);
    flushProjectOnCloseLocked();

    mHasActiveReplay         = false;
    mActiveReplay            = std::make_shared<AndroidReplayData>();
    mActiveReplayPath.clear();
    mProject                 = {};
    mCommandStack.clear();
    mCommandStack.markSaved();
    mProjectFile.clear();
    mProjectError.clear();
    mLastHistoryEvent        = {};
    mPreviewCameraId.reset();
    mPreviewFreeView         = false;
    mFollowingRecordedPlayer = false;
    mFollowThirdPerson       = false;
    mReplaySubjectChoice.clear();
    mReplayVisible           = false;
    mEditorVisible           = false;
    mPaused                  = true;
    mCurrentTick             = 0;
    mTotalTicks              = 0;
    mTickAccumulator         = 0.0f;
    mPublishedTimeline.reset();
    keyframe::clearCameraTimeline(keyframe::CameraTimelineSource::Preview);
}

bool AndroidEditorSession::isReplayWorldTransitioning() const noexcept {
    ReplayWorldPhase const phase = mWorldPhase.load(std::memory_order_acquire);
    return phase == ReplayWorldPhase::LeavingExistingWorld || phase == ReplayWorldPhase::LaunchingWorld
        || phase == ReplayWorldPhase::LeavingReplayWorld;
}

std::string AndroidEditorSession::replayWorldStatusBanner() const {
    switch (mWorldPhase.load(std::memory_order_acquire)) {
    case ReplayWorldPhase::LeavingExistingWorld:
    case ReplayWorldPhase::LaunchingWorld:
        return "Opening replay world...";
    case ReplayWorldPhase::LeavingReplayWorld:
        return "Closing replay world...";
    case ReplayWorldPhase::Idle:
    case ReplayWorldPhase::ActiveInReplayWorld:
    default:
        return {};
    }
}

void AndroidEditorSession::closeEditor() {
    AndroidGameBridge bridgeCopy;
    bool              inWorld            = false;
    bool              shouldRequestLeave = false;

    {
        std::lock_guard lock(mMutex);
        bridgeCopy = mBridge;
        clearReplayEditorStateLocked();

        ReplayWorldPhase const phase = mWorldPhase.load(std::memory_order_acquire);
        if ((phase == ReplayWorldPhase::ActiveInReplayWorld || phase == ReplayWorldPhase::LaunchingWorld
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
        }
        rebuildStateLocked();
    }

    if (bridgeCopy.isInWorld) {
        inWorld = bridgeCopy.isInWorld();
    }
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

bool AndroidEditorSession::startRecording() {
    AndroidGameBridge::LivePose            livePose;
    std::vector<state::ViewportEntityView> liveEntities;

    {
        std::lock_guard lock(mMutex);
        if (mBridge.readLivePose) livePose = mBridge.readLivePose();
        if (mBridge.queryWorldEntities) liveEntities = mBridge.queryWorldEntities();

        mRecordedSamples.clear();
        mRecordedEntities.clear();
        mRecordedTicks.store(0, std::memory_order_release);
        mRecordedPacketCount.store(0, std::memory_order_release);
        mRecordedWorldName     = "Minecraft World";
        mRecordedGameVersion   = runtimeGameVersionLocked();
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
    }

    return true;
}

bool AndroidEditorSession::toggleRecordingPause() {
    if (!mRecording.load(std::memory_order_acquire)) return false;
    bool const next = !mRecordingPaused.load(std::memory_order_acquire);
    mRecordingPaused.store(next, std::memory_order_release);
    return true;
}

bool AndroidEditorSession::stopRecordingAndSave() {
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

    std::lock_guard lock(mMutex);
    mRecording.store(false, std::memory_order_release);
    mRecordingPaused.store(false, std::memory_order_release);

    AndroidReplayData data;
    data.entry.replayName      = makeRecordingName();
    data.entry.worldName       = mRecordedWorldName;
    data.entry.gameVersion     = mRecordedGameVersion;
    data.entry.protocolVersion = mRecordedProtocolVersion;
    data.entry.totalTicks      = std::max(1, mRecordedTicks.load(std::memory_order_acquire));
    data.entry.durationTicks   = data.entry.totalTicks;
    data.samples               = mRecordedSamples;
    data.entities              = mRecordedEntities;

    std::filesystem::path savedPath;
    std::string           error;
    bool const            ok =
        AndroidReplayStore::saveRecordedReplay(replaysDir(), data, thumbnailPng, savedPath, error);
    if (!ok) {
        ports::logError("Failed to save Android replay: {}", error);
        return false;
    }

    ports::logInfo("Saved Android replay to {}", core::util::pathToUtf8(savedPath));
    refreshBrowserLocked();
    rebuildStateLocked();
    return true;
}

bool AndroidEditorSession::isRecording() const noexcept { return mRecording.load(std::memory_order_acquire); }

bool AndroidEditorSession::isRecordingPaused() const noexcept {
    return mRecording.load(std::memory_order_acquire) && mRecordingPaused.load(std::memory_order_acquire);
}

int AndroidEditorSession::recordedTicks() const noexcept { return mRecordedTicks.load(std::memory_order_acquire); }

uint64_t AndroidEditorSession::recordedPacketCount() const noexcept {
    return mRecordedPacketCount.load(std::memory_order_acquire);
}

void AndroidEditorSession::onGameTick(int tickDelta, uint32_t packetsThisTick) {
    if (!mRecording.load(std::memory_order_acquire) || mRecordingPaused.load(std::memory_order_acquire)) {
        return;
    }

    int const      clampedDelta = std::max(0, tickDelta);
    int const      newTick      = mRecordedTicks.fetch_add(clampedDelta, std::memory_order_acq_rel) + clampedDelta;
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

void AndroidEditorSession::tickFrame(float dtSeconds) {
    float const dt = std::isfinite(dtSeconds) ? std::clamp(dtSeconds, 0.0f, 0.25f) : 0.0f;

    AndroidGameBridge bridgeCopy;
    bool              checkOrphanSweep = false;
    {
        std::lock_guard lock(mMutex);
        bridgeCopy       = mBridge;
        checkOrphanSweep = !mOrphanSweepDone && mWorldPhase.load(std::memory_order_acquire) == ReplayWorldPhase::Idle;
    }

    bool const                  inWorld    = bridgeCopy.isInWorld ? bridgeCopy.isInWorld() : false;
    bool const                  inServer   = bridgeCopy.isInServer ? bridgeCopy.isInServer() : false;
    bool const                  leaveDone  = bridgeCopy.isLeaveGameDone ? bridgeCopy.isLeaveGameDone() : true;
    std::filesystem::path const worldsRoot = bridgeCopy.worldsRootPath ? bridgeCopy.worldsRootPath() : std::filesystem::path{};

    if (checkOrphanSweep && !inWorld && !inServer && !worldsRoot.empty()) {
        auto const staleIds = findStaleReplayWorldIds(worldsRoot);
        for (auto const& staleId : staleIds) {
            ports::logInfo("AndroidEditorSession: sweeping stale replay world id={}", staleId);
            if (bridgeCopy.deleteWorldAsync) {
                bridgeCopy.deleteWorldAsync(staleId, worldsRoot);
            } else {
                std::error_code ec;
                std::filesystem::remove_all(worldsRoot / core::util::utf8ToPath(staleId), ec);
            }
        }
        std::lock_guard lock(mMutex);
        mOrphanSweepDone = true;
    }

    bool                                   handleExportStep = false;
    exporting::ExportFramePlan             exportFramePlan{};
    std::filesystem::path                  exportFramePath;
    bool                                   exportHideHud = false;
    keyframe::CameraRenderState            exportCameraPose{};
    std::vector<state::ViewportEntityView> liveEntities;

    std::vector<std::string> worldIdsToDelete;
    bool                     shouldRequestLeave = false;
    bool                     shouldLaunchWorld  = false;
    std::string              launchWorldId;
    std::string              launchLevelName;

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
                clearReplayEditorStateLocked();
                mBrowserVisible = true;
                mBrowserError   = "Timed out leaving current world";
                refreshBrowserLocked();
                mWorldPhase.store(ReplayWorldPhase::Idle, std::memory_order_release);
                mWorldPhaseElapsedSec = 0.0f;
                mLeaveSettleSec       = 0.0f;
                ports::logWarn("AndroidEditorSession: timed out leaving existing world");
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
                std::string errMsg = std::move(mLaunchResultError);
                mLaunchCallInFlight = false;
                mLaunchResultReady  = false;
                mLaunchResultError.clear();
                clearReplayEditorStateLocked();
                mBrowserVisible = true;
                mBrowserError   = errMsg.empty() ? "Failed to launch replay world" : std::move(errMsg);
                refreshBrowserLocked();
                mWorldPhase.store(ReplayWorldPhase::Idle, std::memory_order_release);
                mWorldPhaseElapsedSec = 0.0f;
                mLaunchSettleSec      = 0.0f;
                ports::logWarn("AndroidEditorSession: replay world launch failed: {}", mBrowserError);
            } else if (inWorld) {
                mLaunchSettleSec += dt;
                if (mLaunchSettleSec >= 0.5f) {
                    ports::logInfo(
                        "AndroidEditorSession: entered replay world id={} elapsed={:.1f}s",
                        mLaunchedReplayWorldId,
                        mWorldPhaseElapsedSec
                    );
                    mWorldPhase.store(ReplayWorldPhase::ActiveInReplayWorld, std::memory_order_release);
                    mWorldPhaseElapsedSec = 0.0f;
                    mLaunchSettleSec      = 0.0f;
                    mReplayVisible        = true;
                    mEditorVisible        = true;
                    mHudVisible           = true;
                    mPaused               = true;
                    seedFreeCameraFromReplayLocked();
                    publishCameraTimelineLocked();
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
                clearReplayEditorStateLocked();
                mBrowserVisible = true;
                mBrowserError   = "Timed out launching replay world";
                refreshBrowserLocked();
                ports::logWarn(
                    "AndroidEditorSession: timed out launching replay world id={} inWorld={} inServer={}",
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
                    mWorldPhase.store(ReplayWorldPhase::Idle, std::memory_order_release);
                    mWorldPhaseElapsedSec = 0.0f;
                    mLaunchSettleSec      = 0.0f;
                }
            }
            break;
        }
        case ReplayWorldPhase::ActiveInReplayWorld:
            if (!inWorld && !inServer) {
                ports::logInfo(
                    "AndroidEditorSession: left replay world externally id={}",
                    mLaunchedReplayWorldId
                );
                clearReplayEditorStateLocked();
                mPendingLaunchLevelName.clear();
                if (!mLaunchedReplayWorldId.empty()) {
                    mPendingDeleteWorldId = std::move(mLaunchedReplayWorldId);
                    mLaunchedReplayWorldId.clear();
                    mWorldPhase.store(ReplayWorldPhase::LeavingReplayWorld, std::memory_order_release);
                    mWorldPhaseElapsedSec = 0.0f;
                    mLeaveGraceSec        = 0.0f;
                } else {
                    mWorldPhase.store(ReplayWorldPhase::Idle, std::memory_order_release);
                    mWorldPhaseElapsedSec = 0.0f;
                }
            }
            break;
        case ReplayWorldPhase::LeavingReplayWorld: {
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
                        "AndroidEditorSession: scheduling cleanup of replay world id={}",
                        mPendingDeleteWorldId
                    );
                    worldIdsToDelete.push_back(std::move(mPendingDeleteWorldId));
                    mPendingDeleteWorldId.clear();
                }
                mWorldPhase.store(ReplayWorldPhase::Idle, std::memory_order_release);
                mWorldPhaseElapsedSec = 0.0f;
                mLeaveGraceSec        = 0.0f;
            } else if (mWorldPhaseElapsedSec >= 30.0f) {
                ports::logWarn(
                    "AndroidEditorSession: leaving replay world timed out id={} inWorld={} inServer={} leaveDone={}; deferring cleanup to orphan sweep",
                    mPendingDeleteWorldId,
                    inWorld,
                    inServer,
                    leaveDone
                );
                mPendingDeleteWorldId.clear();
                mOrphanSweepDone = false;
                mWorldPhase.store(ReplayWorldPhase::Idle, std::memory_order_release);
                mWorldPhaseElapsedSec = 0.0f;
                mLeaveGraceSec        = 0.0f;
            }
            break;
        }
        }

        if (mExport.active && !mExport.paused) {
            if (auto const frameOpt = mExport.plan.frame(mExport.frameIndex)) {
                handleExportStep = true;
                exportFramePlan  = *frameOpt;
                exportHideHud    = mExport.plan.settings.hideHud;

                auto const sampleTime = visuals::ReplaySampleTime::fromRational(
                    exportFramePlan.replayTickNumerator,
                    exportFramePlan.replayTickDenominator
                );
                if (sampleTime) {
                    mCurrentTick = std::clamp(static_cast<int>(sampleTime->floorTick()), 0, std::max(0, mTotalTicks));
                    if (mExport.timeline) {
                        if (auto const eval = mExport.timeline->sample(*sampleTime)) {
                            exportCameraPose = eval->state;
                        } else {
                            exportCameraPose = {mFreeX, mFreeY, mFreeZ, mFreeYaw, mFreePitch, 0.0f, mFreeFov};
                        }
                    } else {
                        exportCameraPose = {mFreeX, mFreeY, mFreeZ, mFreeYaw, mFreePitch, 0.0f, mFreeFov};
                    }
                }
                char fileBuf[32]{};
                std::snprintf(fileBuf, sizeof(fileBuf), "frame_%06llu.png", static_cast<unsigned long long>(mExport.frameIndex + 1));
                exportFramePath = mExport.plan.outputPath / fileBuf;
            } else {
                // Reached end of current export plan.
                if (!mExport.pendingBatch.empty()) {
                    auto nextJob = std::move(mExport.pendingBatch.front());
                    mExport.pendingBatch.pop_front();
                    ++mExport.batchIndex;
                    mExport.batchLabel = nextJob.label;
                    (void)startExportJobLocked(std::move(nextJob), mExport.preExportTick);
                } else {
                    mExportStatus.state = exporting::ExportState::Completed;
                    mExportStatus.message.clear();
                    clearExportLocked(true);
                }
            }
        } else if (mEditorVisible && !mPaused && mTotalTicks > 0) {
            long double const playhead =
                static_cast<long double>(mCurrentTick) + static_cast<long double>(mTickAccumulator);
            float const clipScale = static_cast<float>(keyframe::effectiveSpeedAt(mProject, playhead));
            float const effSpeed  = std::clamp(mPlaybackSpeed * clipScale, 0.01f, 32.0f);
            mTickAccumulator += dt * 20.0f * effSpeed;
            while (mTickAccumulator >= 1.0f) {
                mTickAccumulator -= 1.0f;
                ++mCurrentTick;
                if (mCurrentTick > mTotalTicks) {
                    mCurrentTick = 0;
                }
            }
        }

        if (mEditorVisible && !handleExportStep) {
            autosaveIfDueLocked();
        }
    }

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
        bridgeCopy.launchReplayWorldAsync(
            launchWorldId,
            launchLevelName,
            [this, launchWorldId](bool ok, std::string error) {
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
        liveEntities = bridgeCopy.queryWorldEntities();
    }

    if (handleExportStep) {
        if (inWorld) {
            if (bridgeCopy.setHudHidden) bridgeCopy.setHudHidden(exportHideHud);
            if (bridgeCopy.setThirdPerson) bridgeCopy.setThirdPerson(false);
            if (bridgeCopy.setSimPaused) bridgeCopy.setSimPaused(true);
            if (bridgeCopy.applyCameraPose) {
                bridgeCopy.applyCameraPose(
                    exportCameraPose.x,
                    exportCameraPose.y,
                    exportCameraPose.z,
                    exportCameraPose.yaw,
                    exportCameraPose.pitch,
                    exportCameraPose.fov
                );
            }
        }

        bool                 frameOk = false;
        std::vector<uint8_t> rgba;
        int                  w = 0;
        int                  h = 0;
        if (bridgeCopy.captureFrameRgba && bridgeCopy.captureFrameRgba(rgba, w, h) && w > 0 && h > 0
            && rgba.size() >= static_cast<size_t>(w) * static_cast<size_t>(h) * 4u) {
            frameOk = common::encodeRgbaPngToFile(
                exportFramePath,
                static_cast<uint32_t>(w),
                static_cast<uint32_t>(h),
                rgba.data(),
                static_cast<uint32_t>(w) * 4u,
                true
            );
        }

        std::lock_guard lock(mMutex);
        syncLiveEntitiesLocked(std::move(liveEntities));
        if (mExport.active) {
            ++mExportStatus.submittedFrames;
            if (frameOk) {
                ++mExportStatus.writtenFrames;
                mExportStatus.latestFramePath = exportFramePath;
                ++mExport.frameIndex;
                if (mExport.frameIndex >= mExport.plan.frameCount) {
                    if (!mExport.pendingBatch.empty()) {
                        auto nextJob = std::move(mExport.pendingBatch.front());
                        mExport.pendingBatch.pop_front();
                        ++mExport.batchIndex;
                        mExport.batchLabel = nextJob.label;
                        (void)startExportJobLocked(std::move(nextJob), mExport.preExportTick);
                    } else {
                        mExportStatus.state = exporting::ExportState::Completed;
                        clearExportLocked(true);
                        if (inWorld && bridgeCopy.setHudHidden) {
                            bridgeCopy.setHudHidden(false);
                        }
                    }
                }
            } else {
                mExportStatus.state   = exporting::ExportState::Faulted;
                mExportStatus.error   = exporting::ExportError::CaptureFailed;
                mExportStatus.message = "Unable to capture or write export frame";
                clearExportLocked(true);
                if (inWorld && bridgeCopy.setHudHidden) {
                    bridgeCopy.setHudHidden(false);
                }
            }
        }
        rebuildStateLocked();
        return;
    }

    bool                        shouldApplyCamera = false;
    bool                        thirdPersonFlag   = false;
    keyframe::CameraRenderState cameraToApply{};
    bool                        editorActive    = false;
    bool                        pausedSnapshot  = true;
    float                       speedSnapshot   = 1.0f;

    {
        std::lock_guard lock(mMutex);
        syncLiveEntitiesLocked(std::move(liveEntities));

        editorActive   = mEditorVisible;
        pausedSnapshot = mPaused;
        speedSnapshot  = mPlaybackSpeed;

        if (mEditorVisible && inWorld) {
            shouldApplyCamera = true;
            auto const sampleTime =
                visuals::ReplaySampleTime::fromPreview(mCurrentTick, std::clamp(mTickAccumulator, 0.0f, 0.999f))
                    .value_or(visuals::ReplaySampleTime{std::max(0, mCurrentTick), 1});

            if (mFollowingRecordedPlayer) {
                thirdPersonFlag = mFollowThirdPerson;
                auto const eye  = sampleReplayPoseLocked(static_cast<double>(sampleTime.value()), mReplaySubjectChoice);
                if (eye) {
                    if (mFollowThirdPerson) {
                        auto const res = keyframe::computeCustomThirdPersonPose(
                            *eye,
                            mOrbitOffset,
                            mOrbitDist,
                            mOrbitYaw,
                            mOrbitPitch,
                            0.0f,
                            eye->fov,
                            false
                        );
                        cameraToApply = res.camera;
                    } else {
                        cameraToApply = *eye;
                    }
                } else {
                    cameraToApply = {mFreeX, mFreeY, mFreeZ, mFreeYaw, mFreePitch, 0.0f, mFreeFov};
                }
            } else if (!mPreviewFreeView && mPublishedTimeline) {
                auto const shot = mPublishedTimeline->shotAt(mCurrentTick);
                if (shot) {
                    if (shot.isEvaluatorDriven()) {
                        if (auto const eval = mPublishedTimeline->sample(sampleTime)) {
                            cameraToApply = eval->state;
                        } else {
                            cameraToApply = {mFreeX, mFreeY, mFreeZ, mFreeYaw, mFreePitch, 0.0f, mFreeFov};
                        }
                    } else {
                        thirdPersonFlag = (shot.mode == state::editing::model::CameraKeyframeMode::ThirdPerson);
                        if (auto const eye =
                                sampleReplayPoseLocked(static_cast<double>(sampleTime.value()), shot.subject)) {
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
                        } else {
                            cameraToApply = {mFreeX, mFreeY, mFreeZ, mFreeYaw, mFreePitch, 0.0f, mFreeFov};
                        }
                    }
                } else {
                    cameraToApply = {mFreeX, mFreeY, mFreeZ, mFreeYaw, mFreePitch, 0.0f, mFreeFov};
                }
            } else {
                cameraToApply = {mFreeX, mFreeY, mFreeZ, mFreeYaw, mFreePitch, 0.0f, mFreeFov};
            }
        }

        rebuildStateLocked();
    }

    if (editorActive && inWorld) {
        if (bridgeCopy.setSimPaused) bridgeCopy.setSimPaused(pausedSnapshot);
        if (bridgeCopy.setSimTimeScale) bridgeCopy.setSimTimeScale(speedSnapshot);
        if (bridgeCopy.setThirdPerson) bridgeCopy.setThirdPerson(thirdPersonFlag);
        if (shouldApplyCamera && bridgeCopy.applyCameraPose) {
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
}

void AndroidEditorSession::submitAction(state::EditorAction action) {
    bool                  shouldCloseEditor         = false;
    bool                  currentInWorld            = false;
    bool                  currentInServer           = false;
    std::filesystem::path currentWorldsRoot;
    AndroidGameBridge     bridgeForAction;
    bool                  pendingLeaveExistingWorld = false;
    bool                  pendingLaunchWorld        = false;
    std::string           pendingLaunchWorldId;
    std::string           pendingLaunchLevelName;

    if (action.type == state::EditorActionType::OpenReplay) {
        AndroidGameBridge bridgeSnap;
        {
            std::lock_guard lock(mMutex);
            bridgeSnap = mBridge;
        }
        if (bridgeSnap.isInWorld) {
            currentInWorld = bridgeSnap.isInWorld();
        }
        if (bridgeSnap.isInServer) {
            currentInServer = bridgeSnap.isInServer();
        }
        if (bridgeSnap.worldsRootPath) {
            currentWorldsRoot = bridgeSnap.worldsRootPath();
        }
    }

    {
        std::lock_guard lock(mMutex);
        bridgeForAction = mBridge;

        if (mExport.active && action.type != state::EditorActionType::CancelExport
            && action.type != state::EditorActionType::PauseExport
            && action.type != state::EditorActionType::ResumeExport
            && action.type != state::EditorActionType::StopReplay) {
            return;
        }

        if (action.type >= state::EditorActionType::UndoEditorEdit) {
            if (action.type == state::EditorActionType::SetDisableServerResourcePacks) {
                ports::platformHost().config().replay.disableServerResourcePacks = action.value;
            } else if (action.type == state::EditorActionType::ReloadReplayAtCurrentTick) {
                if (mHasActiveReplay && !mActiveReplay->entry.path.empty()) {
                    int const         keepTick = mCurrentTick;
                    AndroidReplayData reloaded;
                    std::string       err;
                    if (AndroidReplayStore::loadReplay(
                            mActiveReplay->entry.path,
                            reloaded,
                            err,
                            runtimeGameVersionLocked(),
                            runtimeProtocolVersionLocked()
                        )) {
                        *mActiveReplay = std::move(reloaded);
                        mTotalTicks    = std::max(0, mActiveReplay->entry.totalTicks);
                        mCurrentTick   = std::clamp(keepTick, 0, mTotalTicks);
                        ensureProjectLocked(mTotalTicks, mActiveReplayPath);
                        publishCameraTimelineLocked();
                    }
                }
            } else {
                applyProjectCommandActionLocked(action);
            }
            rebuildStateLocked();
            return;
        }

        switch (action.type) {
        case state::EditorActionType::TogglePause:
            if (mPaused && mPreviewFreeView) {
                mPreviewFreeView = false;
                publishCameraTimelineLocked();
            }
            mPaused = !mPaused;
            break;
        case state::EditorActionType::Seek:
            mCurrentTick     = std::clamp(action.tick, 0, std::max(0, mTotalTicks));
            mTickAccumulator = 0.0f;
            break;
        case state::EditorActionType::DecreaseSpeed:
        case state::EditorActionType::IncreaseSpeed: {
            int const   dir     = (action.type == state::EditorActionType::DecreaseSpeed) ? -1 : 1;
            auto const& speeds  = core::replay::PlaybackSpeeds;
            size_t      nearest = 0;
            for (size_t i = 1; i < speeds.size(); ++i) {
                if (std::abs(speeds[i] - mPlaybackSpeed) < std::abs(speeds[nearest] - mPlaybackSpeed)) {
                    nearest = i;
                }
            }
            size_t const next = static_cast<size_t>(
                std::clamp(static_cast<int>(nearest) + dir, 0, static_cast<int>(speeds.size() - 1))
            );
            mPlaybackSpeed = speeds[next];
            break;
        }
        case state::EditorActionType::SetPlaybackSpeed:
            if (std::isfinite(action.speed)) {
                auto const& speeds  = core::replay::PlaybackSpeeds;
                size_t      nearest = 0;
                for (size_t i = 1; i < speeds.size(); ++i) {
                    if (std::abs(speeds[i] - action.speed) < std::abs(speeds[nearest] - action.speed)) {
                        nearest = i;
                    }
                }
                mPlaybackSpeed = speeds[nearest];
            }
            break;
        case state::EditorActionType::StopReplay:
            shouldCloseEditor = true;
            break;
        case state::EditorActionType::StartExport: {
            clearExportLocked(false);
            state::editing::ClipOps::syncActiveSceneFromWorking(mProject);
            std::vector<state::QueuedExportJob> jobs = action.exportJobs;
            if (jobs.empty()) {
                auto settings = action.exportSettings.value_or(exporting::ExportSettings{});
                if (!action.exportSettings) {
                    exporting::applyLegacyExportFormat(settings, exporting::ExportFormat::PngSequence);
                    settings.rangeMode = exporting::ExportRangeMode::SequenceInOut;
                    settings.startTick = 0;
                    settings.endTick   = std::max<int64_t>(0, mTotalTicks);
                }
                jobs.push_back(state::QueuedExportJob{std::move(settings), {}, {}});
            }
            mExport.batchTotal = static_cast<uint32_t>(jobs.size());
            mExport.batchIndex = 1;
            mExport.batchLabel = jobs.front().label;
            for (size_t i = 1; i < jobs.size(); ++i) {
                mExport.pendingBatch.push_back(std::move(jobs[i]));
            }
            if (!startExportJobLocked(std::move(jobs.front()), mCurrentTick)) {
                mExport.pendingBatch.clear();
                mExport.batchIndex = 0;
                mExport.batchTotal = 0;
                mExport.batchLabel.clear();
            }
            break;
        }
        case state::EditorActionType::CancelExport:
            mExportStatus.state = exporting::ExportState::Cancelled;
            mExportStatus.error = exporting::ExportError::Cancelled;
            clearExportLocked(true);
            break;
        case state::EditorActionType::PauseExport:
            if (mExport.active && !mExport.paused) {
                mExport.paused      = true;
                mExportStatus.state = exporting::ExportState::Paused;
            }
            break;
        case state::EditorActionType::ResumeExport:
            if (mExport.active && mExport.paused) {
                mExport.paused      = false;
                mExportStatus.state = exporting::ExportState::Running;
            }
            break;
        case state::EditorActionType::OpenReplayBrowser:
            mBrowserVisible   = true;
            mBrowserOperation = state::ReplayBrowserOperation::Refreshing;
            mBrowserError.clear();
            refreshBrowserLocked();
            mBrowserOperation = state::ReplayBrowserOperation::None;
            break;
        case state::EditorActionType::CloseReplayBrowser:
            mBrowserVisible = false;
            mBrowserError.clear();
            break;
        case state::EditorActionType::RefreshReplayBrowser:
            mBrowserOperation = state::ReplayBrowserOperation::Refreshing;
            mBrowserError.clear();
            refreshBrowserLocked();
            mBrowserOperation = state::ReplayBrowserOperation::None;
            break;
        case state::EditorActionType::OpenReplay: {
            mBrowserOperation = state::ReplayBrowserOperation::OpeningReplay;
            if (isReplayWorldTransitioning()) {
                mBrowserError     = "Please wait for replay world transition to finish";
                mBrowserOperation = state::ReplayBrowserOperation::None;
                break;
            }

            std::filesystem::path targetPath = action.path;
            if (targetPath.empty() && mBrowserSnapshot) {
                for (auto const& entry : mBrowserSnapshot->replays) {
                    if (entry.replayId == action.replayId
                        || core::util::pathToUtf8(entry.path.stem()) == action.replayId) {
                        targetPath = entry.path;
                        break;
                    }
                }
            }
            if (targetPath.empty() && !action.replayId.empty()) {
                targetPath = replaysDir() / core::util::utf8ToPath(action.replayId);
            }

            AndroidReplayData loaded;
            std::string       err;
            if (targetPath.empty() || !std::filesystem::exists(targetPath)) {
                mBrowserError = "playback.replayBrowser.error.fileNotFound"_tr();
            } else if (!AndroidReplayStore::loadReplay(
                           targetPath,
                           loaded,
                           err,
                           runtimeGameVersionLocked(),
                           runtimeProtocolVersionLocked()
                       )) {
                mBrowserError = err.empty() ? "playback.replayBrowser.error.openFailed"_tr() : err;
            } else {
                flushProjectOnCloseLocked();
                *mActiveReplay           = std::move(loaded);
                mHasActiveReplay         = true;
                mActiveReplayPath        = replayPreferenceKey(targetPath);
                mTotalTicks              = std::max(0, mActiveReplay->entry.totalTicks);
                mCurrentTick             = 0;
                mTickAccumulator         = 0.0f;
                mPlaybackSpeed           = 1.0f;
                mPaused                  = true;
                mFollowingRecordedPlayer = false;
                mFollowThirdPerson       = false;
                mPreviewFreeView         = false;
                mPreviewCameraId.reset();
                mReplaySubjectChoice.clear();
                mBrowserVisible = false;
                mBrowserError.clear();
                seedFreeCameraFromReplayLocked();
                ensureProjectLocked(mTotalTicks, mActiveReplayPath);
                publishCameraTimelineLocked();

                bool const hasWorldBridge =
                    static_cast<bool>(mBridge.launchReplayWorldAsync) && static_cast<bool>(mBridge.worldsRootPath);
                bool const canLaunchNow = !mBridge.canLaunchReplayWorld || mBridge.canLaunchReplayWorld();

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
                        clearReplayEditorStateLocked();
                        mBrowserVisible = true;
                        mBrowserError   = worldErr.empty() ? "Failed to prepare replay world" : std::move(worldErr);
                    } else {
                        if (mWorldPhase.load(std::memory_order_acquire) == ReplayWorldPhase::ActiveInReplayWorld
                            && !mLaunchedReplayWorldId.empty()) {
                            mPendingDeleteWorldId = std::move(mLaunchedReplayWorldId);
                        }
                        mLaunchedReplayWorldId  = newWorldId;
                        mPendingLaunchLevelName = spec.levelName;
                        mReplayVisible          = false;
                        mEditorVisible          = false;
                        mHudVisible             = true;
                        if (currentInWorld || currentInServer) {
                            mWorldPhase.store(ReplayWorldPhase::LeavingExistingWorld, std::memory_order_release);
                            mWorldPhaseElapsedSec     = 0.0f;
                            mLeaveSettleSec           = 0.0f;
                            pendingLeaveExistingWorld = currentInWorld;
                        } else {
                            mWorldPhase.store(ReplayWorldPhase::LaunchingWorld, std::memory_order_release);
                            mWorldPhaseElapsedSec = 0.0f;
                            mLaunchSettleSec      = 0.0f;
                            mLaunchCallInFlight   = true;
                            mLaunchResultReady    = false;
                            mLaunchResultOk       = false;
                            mLaunchResultError.clear();
                            pendingLaunchWorldId   = newWorldId;
                            pendingLaunchLevelName = spec.levelName;
                            pendingLaunchWorld     = true;
                        }
                    }
                } else if (currentInWorld) {
                    mReplayVisible = true;
                    mEditorVisible = true;
                    mHudVisible    = true;
                } else {
                    clearReplayEditorStateLocked();
                    mBrowserVisible = true;
                    mBrowserError   = "Replay world launcher not ready yet";
                }
            }
            mBrowserOperation = state::ReplayBrowserOperation::None;
            break;
        }
        case state::EditorActionType::ImportReplay: {
            mBrowserOperation = state::ReplayBrowserOperation::ImportingReplay;
            std::error_code ec;
            if (action.path.empty() || !std::filesystem::is_regular_file(action.path, ec)) {
                mBrowserError = "playback.replayBrowser.error.invalidImportFile"_tr();
            } else {
                auto const dir = replaysDir();
                std::filesystem::create_directories(dir, ec);
                auto dest   = dir / action.path.filename();
                int  suffix = 1;
                while (std::filesystem::exists(dest, ec)) {
                    dest = dir
                         / core::util::utf8ToPath(
                               core::util::pathToUtf8(action.path.stem()) + " (" + std::to_string(suffix++) + ")"
                               + core::util::pathToUtf8(action.path.extension())
                         );
                }
                std::filesystem::copy_file(action.path, dest, std::filesystem::copy_options::none, ec);
                if (ec) {
                    mBrowserError = ec.message();
                } else {
                    mBrowserError.clear();
                    refreshBrowserLocked();
                }
            }
            mBrowserOperation = state::ReplayBrowserOperation::None;
            break;
        }
        case state::EditorActionType::DeleteReplays: {
            mBrowserOperation = state::ReplayBrowserOperation::DeletingReplay;
            mBrowserError.clear();
            std::vector<std::filesystem::path> paths;
            if (mBrowserSnapshot) {
                for (auto const& id : action.replayIds) {
                    for (auto const& entry : mBrowserSnapshot->replays) {
                        if (entry.replayId == id) {
                            paths.push_back(entry.path);
                            break;
                        }
                    }
                }
            }
            if (paths.empty()) {
                mBrowserError = "playback.replayBrowser.error.fileNotFound"_tr();
            } else if (AndroidReplayStore::deleteReplays(paths, mBrowserError)) {
                refreshBrowserLocked();
            }
            mBrowserOperation = state::ReplayBrowserOperation::None;
            break;
        }
        case state::EditorActionType::RenameReplay: {
            mBrowserOperation = state::ReplayBrowserOperation::RenamingReplay;
            std::filesystem::path targetPath;
            if (mBrowserSnapshot) {
                for (auto const& entry : mBrowserSnapshot->replays) {
                    if (entry.replayId == action.replayId) {
                        targetPath = entry.path;
                        break;
                    }
                }
            }
            if (targetPath.empty()) {
                mBrowserError = "playback.replayBrowser.error.fileNotFound"_tr();
            } else if (AndroidReplayStore::renameReplay(targetPath, action.name, mBrowserError)) {
                mBrowserError.clear();
                refreshBrowserLocked();
            }
            mBrowserOperation = state::ReplayBrowserOperation::None;
            break;
        }
        case state::EditorActionType::ShowReplayInFolder: {
            mBrowserOperation = state::ReplayBrowserOperation::ShowingInFolder;
            std::filesystem::path targetPath;
            if (mBrowserSnapshot) {
                for (auto const& entry : mBrowserSnapshot->replays) {
                    if (entry.replayId == action.replayId) {
                        targetPath = entry.path;
                        break;
                    }
                }
            }
            if (targetPath.empty()) {
                mBrowserError = "playback.replayBrowser.error.fileNotFound"_tr();
            } else if (!ports::platformHost().revealPath(targetPath)) {
                mBrowserError = "playback.replayBrowser.error.showInFolderFailed"_tr();
            } else {
                mBrowserError.clear();
            }
            mBrowserOperation = state::ReplayBrowserOperation::None;
            break;
        }
        case state::EditorActionType::ClearReplayBrowserError:
            mBrowserError.clear();
            break;
        case state::EditorActionType::SaveProject: {
            auto target = action.path.empty() ? mProjectFile : action.path;
            if (target.empty() && !mProject.projectPath.empty()) {
                target = state::editing::ProjectStore::defaultProjectPath(mProject.projectPath);
            }
            if (!target.empty()) {
                (void)saveProjectLocked(target);
            }
            break;
        }
        case state::EditorActionType::LoadProject: {
            auto const target = action.path.empty() ? mProjectFile : action.path;
            if (target.empty()) break;
            state::editing::model::EditorStateExt loaded;
            std::string                           error;
            if (!state::editing::ProjectStore::load(target, loaded, error)) {
                mProjectError = error;
                break;
            }
            int const loadedTotalTicks = loaded.totalTicks;
            loaded.projectPath         = mProject.projectPath;
            loaded.totalTicks          = mProject.totalTicks;
            state::editing::ClipOps::ensureDefaultScene(loaded);
            state::editing::ClipOps::syncTotalTicks(loaded, loadedTotalTicks);
            mProject          = std::move(loaded);
            mProjectFile      = target;
            mProjectError.clear();
            mCommandStack.clear();
            mCommandStack.markSaved();
            mLastHistoryEvent = {};
            mPreviewCameraId.reset();
            mPreviewFreeView = false;
            publishCameraTimelineLocked();
            break;
        }
        case state::EditorActionType::TeleportToRecordedPlayer: {
            double const tick = static_cast<double>(mCurrentTick) + static_cast<double>(mTickAccumulator);
            if (auto const eye = sampleReplayPoseLocked(tick, {})) {
                mFollowingRecordedPlayer = false;
                mPreviewCameraId.reset();
                mPreviewFreeView = true;
                auto const placed = keyframe::placeBesideEntity(*eye);
                mFreeX            = placed.x;
                mFreeY            = placed.y;
                mFreeZ            = placed.z;
                mFreeYaw          = placed.yaw;
                mFreePitch        = std::clamp(placed.pitch, -89.9f, 89.9f);
                mFreeFov          = placed.fov;
                publishCameraTimelineLocked();
            }
            break;
        }
        case state::EditorActionType::TeleportToEntity: {
            double const tick = static_cast<double>(mCurrentTick) + static_cast<double>(mTickAccumulator);
            auto         eye  = sampleReplayPoseLocked(tick, action.id);
            if (!eye) {
                for (auto const& ent : mCachedLiveEntities) {
                    if (ent.choice != action.id) continue;
                    float const eyeH = ent.player ? std::min(1.62f, ent.height) : ent.height * 0.85f;
                    eye = keyframe::CameraRenderState{ent.x, ent.y + eyeH, ent.z, 0.0f, 0.0f, 0.0f, 70.0f};
                    break;
                }
            }
            if (eye) {
                mFollowingRecordedPlayer = false;
                mPreviewCameraId.reset();
                mPreviewFreeView = true;
                auto const placed = keyframe::placeBesideEntity(*eye);
                mFreeX            = placed.x;
                mFreeY            = placed.y;
                mFreeZ            = placed.z;
                mFreeYaw          = placed.yaw;
                mFreePitch        = std::clamp(placed.pitch, -89.9f, 89.9f);
                mFreeFov          = placed.fov;
                publishCameraTimelineLocked();
            }
            break;
        }
        case state::EditorActionType::SetFollowRecordedPlayer:
            if (action.value) {
                if (mPreviewCameraId.has_value()) {
                    mPreviewCameraId.reset();
                    publishCameraTimelineLocked();
                }
                mReplaySubjectChoice = action.id;
            }
            mFollowingRecordedPlayer = action.value;
            break;
        case state::EditorActionType::SetFollowThirdPerson:
            mFollowThirdPerson = action.value;
            break;
        case state::EditorActionType::AdjustThirdPersonOrbit: {
            float const dYaw   = std::isfinite(action.orbitDeltaYaw) ? action.orbitDeltaYaw : 0.0f;
            float const dPitch = std::isfinite(action.orbitDeltaPitch) ? action.orbitDeltaPitch : 0.0f;
            float const dDist  = std::isfinite(action.orbitDeltaDistance) ? action.orbitDeltaDistance : 0.0f;
            mOrbitYaw          = keyframe::wrapFollowDegrees(mOrbitYaw + dYaw);
            mOrbitPitch        = std::clamp(mOrbitPitch + dPitch, -89.0f, 89.0f);
            if (dDist != 0.0f) {
                float const scaled = dDist * std::clamp(mOrbitDist * 0.25f, 0.35f, 3.0f);
                mOrbitDist         = std::clamp(mOrbitDist + scaled, 1.0f, 32.0f);
            }
            break;
        }
        case state::EditorActionType::ResetThirdPersonOrbit:
            mOrbitYaw    = 0.0f;
            mOrbitPitch  = 15.0f;
            mOrbitDist   = 4.0f;
            mOrbitOffset = {0.0f, 0.0f, 0.0f};
            break;
        case state::EditorActionType::AdjustFreeCamera:
            if (!mFollowingRecordedPlayer) {
                float const sanitizePitch = std::clamp(mFreePitch, -89.9f, 89.9f);
                auto const  next          = core::ui::applyFreeCameraStep(
                    {mFreeX, mFreeY, mFreeZ, mFreeYaw, sanitizePitch},
                    action.freeCamForward,
                    action.freeCamRight,
                    action.freeCamUp,
                    action.freeCamDeltaYaw,
                    action.freeCamDeltaPitch
                );
                mFreeX     = next.x;
                mFreeY     = next.y;
                mFreeZ     = next.z;
                mFreeYaw   = next.yawDeg;
                mFreePitch = std::clamp(next.pitchDeg, -89.9f, 89.9f);
            }
            break;
        case state::EditorActionType::SetReplaySubjectChoice:
            mReplaySubjectChoice = action.id;
            break;
        default:
            break;
        }

        rebuildStateLocked();
    }

    if (pendingLeaveExistingWorld && bridgeForAction.requestLeaveGameAsync) {
        bridgeForAction.requestLeaveGameAsync();
    }
    if (pendingLaunchWorld && bridgeForAction.launchReplayWorldAsync && !pendingLaunchWorldId.empty()) {
        bridgeForAction.launchReplayWorldAsync(
            pendingLaunchWorldId,
            pendingLaunchLevelName,
            [this, pendingLaunchWorldId](bool ok, std::string error) {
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

    if (shouldCloseEditor) {
        closeEditor();
    }
}

void AndroidEditorSession::applyProjectCommandActionLocked(state::EditorAction const& action) {
    using namespace state::editing::command;

    std::string const previousSceneId = mProject.activeSceneId;
    state::editing::ClipOps::syncActiveSceneFromWorking(mProject);

    switch (action.type) {
    case state::EditorActionType::UndoEditorEdit: {
        size_t const steps = std::max<size_t>(1, action.historySteps);
        size_t       performed{};
        std::string  lastLabel;
        for (size_t i = 0; i < steps; ++i) {
            std::string stepLabel;
            if (!mCommandStack.undo(mProject, &stepLabel)) break;
            ++performed;
            lastLabel = std::move(stepLabel);
        }
        if (performed > 0) {
            ++mLastHistoryEvent.seq;
            mLastHistoryEvent.kind  = state::EditorHistoryEventKind::Undo;
            mLastHistoryEvent.label = std::move(lastLabel);
            mLastHistoryEvent.steps = performed;
        }
        break;
    }
    case state::EditorActionType::RedoEditorEdit: {
        size_t const steps = std::max<size_t>(1, action.historySteps);
        size_t       performed{};
        std::string  lastLabel;
        for (size_t i = 0; i < steps; ++i) {
            std::string stepLabel;
            if (!mCommandStack.redo(mProject, &stepLabel)) break;
            ++performed;
            lastLabel = std::move(stepLabel);
        }
        if (performed > 0) {
            ++mLastHistoryEvent.seq;
            mLastHistoryEvent.kind  = state::EditorHistoryEventKind::Redo;
            mLastHistoryEvent.label = std::move(lastLabel);
            mLastHistoryEvent.steps = performed;
        }
        break;
    }
    case state::EditorActionType::AddFreeCamera:
        mCommandStack.push(CommandFactory::createAddFreeCamera(action.name), mProject);
        break;
    case state::EditorActionType::AddCameraKeyframe: {
        if (action.keyframe) {
            mCommandStack.push(
                CommandFactory::createAddCameraKeyframe(action.id, action.tick, action.keyframe),
                mProject
            );
            break;
        }
        int const clampedTick = std::clamp(action.tick, 0, mProject.totalTicks);
        state::editing::model::CameraEntity const*   targetCam   = nullptr;
        state::editing::model::CameraKeyframe const* existingKey = nullptr;
        state::editing::model::CameraKeyframe const* prevKey     = nullptr;
        if (auto const camIt = std::ranges::find(mProject.cameras, action.id, &state::editing::model::CameraEntity::id);
            camIt != mProject.cameras.end()) {
            targetCam = &*camIt;
            if (auto const exact = camIt->keysByTick.find(clampedTick); exact != camIt->keysByTick.end()) {
                existingKey = &exact->second;
            }
            if (!camIt->keysByTick.empty()) {
                auto const upper = camIt->keysByTick.upper_bound(action.tick);
                if (upper != camIt->keysByTick.begin()) prevKey = &std::prev(upper)->second;
            }
        }

        auto const resolvePersonSubject = [&]() -> std::string {
            if (targetCam) {
                auto upper = targetCam->keysByTick.lower_bound(clampedTick);
                while (upper != targetCam->keysByTick.begin()) {
                    --upper;
                    if (upper->second.mode != state::editing::model::CameraKeyframeMode::Interpolated
                        && !upper->second.subject.empty()) {
                        return upper->second.subject;
                    }
                }
            }
            return mReplaySubjectChoice;
        };

        auto const requestedMode = action.value
                                       ? std::optional<state::editing::model::CameraKeyframeMode>{static_cast<
                                             state::editing::model::CameraKeyframeMode>(action.kind)}
                                       : std::nullopt;
        if (requestedMode && *requestedMode != state::editing::model::CameraKeyframeMode::Interpolated) {
            state::editing::model::CameraKeyframe key;
            if (existingKey) key = *existingKey;
            else if (auto captured = captureCameraKeyframeLocked()) key = *captured;
            key.mode = *requestedMode;
            if (key.subject.empty()) key.subject = resolvePersonSubject();
            mCommandStack.push(
                CommandFactory::createAddCameraKeyframe(action.id, action.tick, std::move(key)),
                mProject
            );
            break;
        }

        if (!requestedMode && mFollowingRecordedPlayer) {
            state::editing::model::CameraKeyframe key;
            if (existingKey) key = *existingKey;
            else if (auto captured = captureCameraKeyframeLocked()) key = *captured;
            if (mFollowThirdPerson) {
                key.mode                      = state::editing::model::CameraKeyframeMode::ThirdPerson;
                key.subject                   = mReplaySubjectChoice;
                key.thirdPersonCustom         = true;
                key.thirdPersonFollowRotation = false;
                key.thirdPersonCollideBlocks  = existingKey ? existingKey->thirdPersonCollideBlocks : true;
                key.thirdPersonOffset         = mOrbitOffset;
                key.thirdPersonDistance       = mOrbitDist;
                key.thirdPersonYaw            = mOrbitYaw;
                key.thirdPersonPitch          = mOrbitPitch;
                key.thirdPersonRoll           = 0.0f;
                key.thirdPersonFov            = mFreeFov;
            } else {
                key.mode    = state::editing::model::CameraKeyframeMode::FirstPerson;
                key.subject = mReplaySubjectChoice;
            }
            mCommandStack.push(
                CommandFactory::createAddCameraKeyframe(action.id, clampedTick, std::move(key)),
                mProject
            );
            break;
        }

        if (!requestedMode && prevKey && prevKey->mode == state::editing::model::CameraKeyframeMode::ThirdPerson
            && prevKey->thirdPersonCustom) {
            state::editing::model::CameraKeyframe key = *prevKey;
            auto const freeCam                        = captureCameraKeyframeLocked();
            auto const subjectEye =
                sampleReplayPoseLocked(static_cast<double>(std::max(0, action.tick)), key.subject);
            if (freeCam) {
                key.position = freeCam->position;
                key.yaw      = freeCam->yaw;
                key.pitch    = freeCam->pitch;
                key.roll     = freeCam->roll;
                key.fov      = freeCam->fov;
            }
            if (freeCam && subjectEye) {
                keyframe::CameraRenderState const fc{
                    freeCam->position.x,
                    freeCam->position.y,
                    freeCam->position.z,
                    freeCam->yaw,
                    freeCam->pitch,
                    freeCam->roll,
                    freeCam->fov,
                };
                auto const params = keyframe::captureCustomThirdPersonFromFreeCamera(
                    fc,
                    *subjectEye,
                    key.thirdPersonFollowRotation
                );
                key.thirdPersonOffset   = params.offset;
                key.thirdPersonDistance = params.distance;
                key.thirdPersonYaw      = params.yaw;
                key.thirdPersonPitch    = params.pitch;
                if (std::abs(params.roll) > 1e-3f) key.thirdPersonRoll = params.roll;
                key.thirdPersonFov      = params.fov;
            }
            mCommandStack.push(
                CommandFactory::createAddCameraKeyframe(action.id, action.tick, std::move(key)),
                mProject
            );
            break;
        }

        if (auto captured = captureCameraKeyframeLocked()) {
            captured->subject =
                existingKey && !existingKey->subject.empty() ? existingKey->subject : mReplaySubjectChoice;
            if (existingKey && existingKey->mode == state::editing::model::CameraKeyframeMode::Interpolated) {
                captured->interpolationType = existingKey->interpolationType;
                captured->bezierCtrl1       = existingKey->bezierCtrl1;
                captured->bezierCtrl2       = existingKey->bezierCtrl2;
                captured->ignoreClipSpeed   = existingKey->ignoreClipSpeed;
            }
            if (prevKey && prevKey->mode == state::editing::model::CameraKeyframeMode::Interpolated
                && prevKey->lookAtEnabled) {
                captured->lookAtEnabled = true;
                captured->lookAtTarget  = prevKey->lookAtTarget;
                captured->lookAtOffsetY = prevKey->lookAtOffsetY;
            }
            mCommandStack.push(
                CommandFactory::createAddCameraKeyframe(action.id, action.tick, std::move(captured)),
                mProject
            );
        } else {
            mCommandStack.push(CommandFactory::createAddCameraKeyframe(action.id, action.tick), mProject);
        }
        break;
    }
    case state::EditorActionType::MoveCameraKeyframe:
        mCommandStack.push(
            CommandFactory::createMoveCameraKeyframe(action.id, action.tick, action.secondaryTick),
            mProject
        );
        break;
    case state::EditorActionType::DeleteCameraKeyframe:
        mCommandStack.push(CommandFactory::createDeleteCameraKeyframe(action.id, action.tick), mProject);
        break;
    case state::EditorActionType::SetKeyframeMode:
        mCommandStack.push(
            CommandFactory::createSetCameraKeyframeMode(
                action.id,
                action.tick,
                static_cast<state::editing::model::CameraKeyframeMode>(action.kind),
                mReplaySubjectChoice
            ),
            mProject
        );
        break;
    case state::EditorActionType::SetKeyframeInterpolation:
        mCommandStack.push(
            CommandFactory::createSetKeyframeInterpolation(
                action.id,
                action.tick,
                static_cast<state::editing::model::CameraInterpolationType>(action.kind)
            ),
            mProject
        );
        break;
    case state::EditorActionType::SetKeyframeBezierControls:
        mCommandStack.push(
            CommandFactory::createSetCameraKeyframeBezierControls(
                action.id,
                action.tick,
                action.bezierCtrl1,
                action.bezierCtrl2
            ),
            mProject
        );
        break;
    case state::EditorActionType::SetKeyframePosition:
        mCommandStack.push(
            CommandFactory::createSetCameraKeyframePosition(action.id, action.tick, action.position),
            mProject
        );
        break;
    case state::EditorActionType::SetKeyframeRotation:
        mCommandStack.push(
            CommandFactory::createSetCameraKeyframeRotation(action.id, action.tick, action.position),
            mProject
        );
        break;
    case state::EditorActionType::SetKeyframeFov:
        mCommandStack.push(CommandFactory::createSetCameraKeyframeFov(action.id, action.tick, action.speed), mProject);
        break;
    case state::EditorActionType::SetKeyframeSubject:
        mCommandStack.push(
            CommandFactory::createSetCameraKeyframeSubject(action.id, action.tick, action.secondaryId),
            mProject
        );
        break;
    case state::EditorActionType::SetCameraEnabled:
        mCommandStack.push(CommandFactory::createSetCameraEnabled(action.id, action.value), mProject);
        break;
    case state::EditorActionType::SetCameraLocked:
        mCommandStack.push(CommandFactory::createSetCameraLocked(action.id, action.value), mProject);
        break;
    case state::EditorActionType::SetCameraShake:
        mCommandStack.push(CommandFactory::createSetCameraShake(action.id, action.shake), mProject);
        break;
    case state::EditorActionType::RenameCamera:
        mCommandStack.push(CommandFactory::createRenameCamera(action.id, action.name), mProject);
        break;
    case state::EditorActionType::MoveCamera:
        mCommandStack.push(CommandFactory::createMoveCamera(action.id, action.kind), mProject);
        break;
    case state::EditorActionType::ClearCameraKeyframes:
        mCommandStack.push(CommandFactory::createClearCameraKeyframes(action.id), mProject);
        break;
    case state::EditorActionType::DeleteCamera:
        mCommandStack.push(CommandFactory::createDeleteCamera(action.id), mProject);
        break;
    case state::EditorActionType::MoveCameraKeyframes:
        mCommandStack.push(CommandFactory::createMoveCameraKeyframes(action.keyframeRefs, action.tick), mProject);
        break;
    case state::EditorActionType::DeleteCameraKeyframes:
        mCommandStack.push(CommandFactory::createDeleteCameraKeyframes(action.keyframeRefs), mProject);
        break;
    case state::EditorActionType::SetKeyframesMode:
        mCommandStack.push(
            CommandFactory::createSetKeyframesMode(
                action.keyframeRefs,
                static_cast<state::editing::model::CameraKeyframeMode>(action.kind),
                mReplaySubjectChoice
            ),
            mProject
        );
        break;
    case state::EditorActionType::SetKeyframesInterpolation:
        mCommandStack.push(
            CommandFactory::createSetKeyframesInterpolation(
                action.keyframeRefs,
                static_cast<state::editing::model::CameraInterpolationType>(action.kind)
            ),
            mProject
        );
        break;
    case state::EditorActionType::SetKeyframesSubject:
        mCommandStack.push(
            CommandFactory::createSetKeyframesSubject(action.keyframeRefs, action.secondaryId),
            mProject
        );
        break;
    case state::EditorActionType::AddCameraKeyframes:
        mCommandStack.push(CommandFactory::createAddCameraKeyframes(action.keyframeRefs), mProject);
        break;
    case state::EditorActionType::AddMarker:
        mCommandStack.push(CommandFactory::createAddMarker(action.id, action.tick, action.name), mProject);
        break;
    case state::EditorActionType::DeleteMarker:
        mCommandStack.push(CommandFactory::createDeleteMarker(action.id), mProject);
        break;
    case state::EditorActionType::MoveMarker:
        mCommandStack.push(CommandFactory::createMoveMarker(action.id, action.tick), mProject);
        break;
    case state::EditorActionType::RenameMarker:
        mCommandStack.push(CommandFactory::createRenameMarker(action.id, action.name), mProject);
        break;
    case state::EditorActionType::SetKeyframeIgnoreClipSpeed:
        mCommandStack.push(
            CommandFactory::createSetCameraKeyframeIgnoreClipSpeed(action.id, action.tick, action.value),
            mProject
        );
        break;
    case state::EditorActionType::SetKeyframesIgnoreClipSpeed:
        mCommandStack.push(
            CommandFactory::createSetKeyframesIgnoreClipSpeed(action.keyframeRefs, action.value),
            mProject
        );
        break;
    case state::EditorActionType::SetKeyframeThirdPersonSettings: {
        if (!action.keyframe) break;
        auto settings = *action.keyframe;
        if (auto const camIt = std::ranges::find(mProject.cameras, action.id, &state::editing::model::CameraEntity::id);
            camIt != mProject.cameras.end()) {
            if (auto const keyIt = camIt->keysByTick.find(std::clamp(action.tick, 0, mProject.totalTicks));
                keyIt != camIt->keysByTick.end()) {
                auto const& existing = keyIt->second;
                if (existing.mode == state::editing::model::CameraKeyframeMode::ThirdPerson
                    && existing.thirdPersonCustom && settings.thirdPersonCustom
                    && settings.thirdPersonFollowRotation != existing.thirdPersonFollowRotation) {
                    if (auto const subjectEye =
                            sampleReplayPoseLocked(static_cast<double>(std::max(0, action.tick)), existing.subject)) {
                        auto const converted = keyframe::convertThirdPersonFollowRotation(
                            *subjectEye,
                            existing.thirdPersonOffset,
                            existing.thirdPersonYaw,
                            existing.thirdPersonPitch,
                            existing.thirdPersonFollowRotation,
                            settings.thirdPersonFollowRotation
                        );
                        settings.thirdPersonOffset = converted.offset;
                        settings.thirdPersonYaw    = converted.yaw;
                        settings.thirdPersonPitch  = converted.pitch;
                    }
                }
            }
        }
        mCommandStack.push(
            CommandFactory::createSetCameraKeyframeThirdPersonSettings(action.id, action.tick, std::move(settings)),
            mProject
        );
        break;
    }
    case state::EditorActionType::SetKeyframesThirdPersonCustom:
        mCommandStack.push(
            CommandFactory::createSetKeyframesThirdPersonCustom(action.keyframeRefs, action.value),
            mProject
        );
        break;
    case state::EditorActionType::SetKeyframeLookAt:
        mCommandStack.push(
            CommandFactory::createSetCameraKeyframeLookAt(
                action.id,
                action.tick,
                action.value,
                action.secondaryId,
                action.speed
            ),
            mProject
        );
        break;
    case state::EditorActionType::SetKeyframesLookAt: {
        std::optional<float> const offsetY =
            (action.secondaryTick == 0 && std::isfinite(action.speed)) ? std::optional<float>{action.speed}
                                                                       : std::nullopt;
        mCommandStack.push(
            CommandFactory::createSetKeyframesLookAt(action.keyframeRefs, action.value, action.secondaryId, offsetY),
            mProject
        );
        break;
    }
    case state::EditorActionType::CaptureKeyframeFromView: {
        auto const camIt = std::ranges::find(mProject.cameras, action.id, &state::editing::model::CameraEntity::id);
        if (camIt == mProject.cameras.end()) break;
        auto const keyIt = camIt->keysByTick.find(std::clamp(action.tick, 0, mProject.totalTicks));
        if (keyIt == camIt->keysByTick.end()) break;

        auto updated = keyIt->second;
        if (updated.mode == state::editing::model::CameraKeyframeMode::Interpolated) {
            updated.position = {mFreeX, mFreeY, mFreeZ};
            updated.yaw      = mFreeYaw;
            updated.pitch    = mFreePitch;
            updated.fov      = mFreeFov;
            mCommandStack.push(
                CommandFactory::createUpdateCameraKeyframePose(action.id, action.tick, std::move(updated)),
                mProject
            );
        } else if (updated.mode == state::editing::model::CameraKeyframeMode::ThirdPerson
                   && updated.thirdPersonCustom) {
            if (mFollowingRecordedPlayer && mFollowThirdPerson && !updated.thirdPersonFollowRotation) {
                updated.thirdPersonOffset   = mOrbitOffset;
                updated.thirdPersonDistance = mOrbitDist;
                updated.thirdPersonYaw      = mOrbitYaw;
                updated.thirdPersonPitch    = mOrbitPitch;
                updated.thirdPersonFov      = mFreeFov;
                updated.position            = {mFreeX, mFreeY, mFreeZ};
                updated.yaw                 = mFreeYaw;
                updated.pitch               = mFreePitch;
                updated.fov                 = mFreeFov;
            } else if (auto const subjectEye =
                           sampleReplayPoseLocked(static_cast<double>(std::max(0, action.tick)), updated.subject)) {
                keyframe::CameraRenderState const fc{mFreeX, mFreeY, mFreeZ, mFreeYaw, mFreePitch, 0.0f, mFreeFov};
                auto const params = keyframe::captureCustomThirdPersonFromFreeCamera(
                    fc,
                    *subjectEye,
                    updated.thirdPersonFollowRotation
                );
                updated.thirdPersonOffset   = params.offset;
                updated.thirdPersonDistance = params.distance;
                updated.thirdPersonYaw      = params.yaw;
                updated.thirdPersonPitch    = params.pitch;
                if (std::abs(params.roll) > 1e-3f) updated.thirdPersonRoll = params.roll;
                updated.thirdPersonFov = params.fov;
            }
            mCommandStack.push(
                CommandFactory::createUpdateCameraKeyframePose(action.id, action.tick, std::move(updated)),
                mProject
            );
        }
        break;
    }
    case state::EditorActionType::AddClip:
        mCommandStack.push(
            CommandFactory::createAddClip(action.id, action.tick, action.secondaryTick, action.name),
            mProject
        );
        break;
    case state::EditorActionType::SplitClip:
        mCommandStack.push(CommandFactory::createSplitClip(action.id, action.tick, action.name), mProject);
        break;
    case state::EditorActionType::MoveAndTrimClip:
        mCommandStack.push(
            CommandFactory::createMoveAndTrimClip(action.id, action.tick, action.secondaryTick),
            mProject
        );
        break;
    case state::EditorActionType::RenameClip:
        mCommandStack.push(CommandFactory::createRenameClip(action.id, action.name), mProject);
        break;
    case state::EditorActionType::SetClipLocked:
        mCommandStack.push(CommandFactory::createSetClipLocked(action.id, action.value), mProject);
        break;
    case state::EditorActionType::SetClipExportEnabled:
        mCommandStack.push(CommandFactory::createSetClipExportEnabled(action.id, action.value), mProject);
        break;
    case state::EditorActionType::SetAllClipsExportEnabled:
        mCommandStack.push(CommandFactory::createSetAllClipsExportEnabled(action.value, action.id), mProject);
        break;
    case state::EditorActionType::ResetClipsToFullRange:
        mCommandStack.push(CommandFactory::createResetClipsToFullRange(action.id, action.name), mProject);
        break;
    case state::EditorActionType::DeleteClip:
        mCommandStack.push(CommandFactory::createDeleteClip(action.id), mProject);
        break;
    case state::EditorActionType::HealClipCuts:
        mCommandStack.push(CommandFactory::createHealClipCuts(action.clipCuts, action.keyframeRefs), mProject);
        break;
    case state::EditorActionType::AddScene:
        mCommandStack.push(CommandFactory::createAddScene(action.name), mProject);
        break;
    case state::EditorActionType::DuplicateScene:
        mCommandStack.push(CommandFactory::createDuplicateScene(action.id, action.name), mProject);
        break;
    case state::EditorActionType::RenameScene:
        mCommandStack.push(CommandFactory::createRenameScene(action.id, action.name), mProject);
        break;
    case state::EditorActionType::MoveScene:
        mCommandStack.push(CommandFactory::createMoveScene(action.id, action.kind), mProject);
        break;
    case state::EditorActionType::DeleteScene:
        mCommandStack.push(CommandFactory::createDeleteScene(action.id), mProject);
        break;
    case state::EditorActionType::SwitchScene:
        if (!action.id.empty() && action.id != mProject.activeSceneId
            && state::editing::ClipOps::findScene(mProject, action.id) != nullptr) {
            state::editing::ClipOps::syncActiveSceneFromWorking(mProject);
            mProject.activeSceneId = action.id;
            state::editing::ClipOps::loadWorkingFromActiveScene(mProject);
        }
        break;
    case state::EditorActionType::SetSceneExportRange:
        mCommandStack.push(CommandFactory::createSetSceneExportRange(action.tick, action.secondaryTick), mProject);
        break;
    case state::EditorActionType::AddSpeedTrack:
        mCommandStack.push(CommandFactory::createAddSpeedTrack(), mProject);
        break;
    case state::EditorActionType::RemoveSpeedTrack:
        mCommandStack.push(CommandFactory::createRemoveSpeedTrack(), mProject);
        break;
    case state::EditorActionType::AddSpeedKeyframe:
        mCommandStack.push(CommandFactory::createAddSpeedKeyframe(action.tick, action.speedValue), mProject);
        break;
    case state::EditorActionType::MoveSpeedKeyframe:
        mCommandStack.push(CommandFactory::createMoveSpeedKeyframe(action.tick, action.secondaryTick), mProject);
        break;
    case state::EditorActionType::DeleteSpeedKeyframe:
        mCommandStack.push(CommandFactory::createDeleteSpeedKeyframe(action.tick), mProject);
        break;
    case state::EditorActionType::SetSpeedKeyframeValue:
        mCommandStack.push(CommandFactory::createSetSpeedKeyframeValue(action.tick, action.speedValue), mProject);
        break;
    case state::EditorActionType::SetSpeedKeyframeInterpolation:
        mCommandStack.push(
            CommandFactory::createSetSpeedKeyframeInterpolation(
                action.tick,
                static_cast<state::editing::model::CameraInterpolationType>(action.kind)
            ),
            mProject
        );
        break;
    case state::EditorActionType::SetSpeedKeyframeBezierControls:
        mCommandStack.push(
            CommandFactory::createSetSpeedKeyframeBezierControls(action.tick, action.bezierCtrl1, action.bezierCtrl2),
            mProject
        );
        break;
    case state::EditorActionType::SetSpeedTrackEnabled:
        mCommandStack.push(CommandFactory::createSetSpeedTrackEnabled(action.value), mProject);
        break;
    case state::EditorActionType::SetSpeedTrackLocked:
        mCommandStack.push(CommandFactory::createSetSpeedTrackLocked(action.value), mProject);
        break;
    case state::EditorActionType::ClearSpeedKeyframes:
        mCommandStack.push(CommandFactory::createClearSpeedKeyframes(), mProject);
        break;
    case state::EditorActionType::AddFreezeTrack:
        mCommandStack.push(CommandFactory::createAddFreezeTrack(), mProject);
        break;
    case state::EditorActionType::RemoveFreezeTrack:
        mCommandStack.push(CommandFactory::createRemoveFreezeTrack(), mProject);
        break;
    case state::EditorActionType::AddFreezeKeyframe:
        mCommandStack.push(CommandFactory::createAddFreezeKeyframe(action.tick, action.value, action.kind), mProject);
        break;
    case state::EditorActionType::MoveFreezeKeyframe:
        mCommandStack.push(CommandFactory::createMoveFreezeKeyframe(action.tick, action.secondaryTick), mProject);
        break;
    case state::EditorActionType::DeleteFreezeKeyframe:
        mCommandStack.push(CommandFactory::createDeleteFreezeKeyframe(action.tick), mProject);
        break;
    case state::EditorActionType::SetFreezeKeyframe:
        mCommandStack.push(CommandFactory::createSetFreezeKeyframe(action.tick, action.value, action.kind), mProject);
        break;
    case state::EditorActionType::SetFreezeTrackEnabled:
        mCommandStack.push(CommandFactory::createSetFreezeTrackEnabled(action.value), mProject);
        break;
    case state::EditorActionType::SetFreezeTrackLocked:
        mCommandStack.push(CommandFactory::createSetFreezeTrackLocked(action.value), mProject);
        break;
    case state::EditorActionType::ClearFreezeKeyframes:
        mCommandStack.push(CommandFactory::createClearFreezeKeyframes(), mProject);
        break;
    case state::EditorActionType::AddTimelapseTrack:
        mCommandStack.push(CommandFactory::createAddTimelapseTrack(), mProject);
        break;
    case state::EditorActionType::RemoveTimelapseTrack:
        mCommandStack.push(CommandFactory::createRemoveTimelapseTrack(), mProject);
        break;
    case state::EditorActionType::AddTimelapseKeyframe:
        mCommandStack.push(CommandFactory::createAddTimelapseKeyframe(action.tick, action.secondaryTick), mProject);
        break;
    case state::EditorActionType::MoveTimelapseKeyframe:
        mCommandStack.push(CommandFactory::createMoveTimelapseKeyframe(action.tick, action.secondaryTick), mProject);
        break;
    case state::EditorActionType::DeleteTimelapseKeyframe:
        mCommandStack.push(CommandFactory::createDeleteTimelapseKeyframe(action.tick), mProject);
        break;
    case state::EditorActionType::SetTimelapseKeyframeOutputTicks:
        mCommandStack.push(
            CommandFactory::createSetTimelapseKeyframeOutputTicks(action.tick, action.secondaryTick),
            mProject
        );
        break;
    case state::EditorActionType::SetTimelapseTrackEnabled:
        mCommandStack.push(CommandFactory::createSetTimelapseTrackEnabled(action.value), mProject);
        break;
    case state::EditorActionType::SetTimelapseTrackLocked:
        mCommandStack.push(CommandFactory::createSetTimelapseTrackLocked(action.value), mProject);
        break;
    case state::EditorActionType::ClearTimelapseKeyframes:
        mCommandStack.push(CommandFactory::createClearTimelapseKeyframes(), mProject);
        break;
    case state::EditorActionType::AddTimeOfDayTrack:
        mCommandStack.push(CommandFactory::createAddTimeOfDayTrack(), mProject);
        break;
    case state::EditorActionType::RemoveTimeOfDayTrack:
        mCommandStack.push(CommandFactory::createRemoveTimeOfDayTrack(), mProject);
        break;
    case state::EditorActionType::AddTimeOfDayKeyframe:
        mCommandStack.push(
            CommandFactory::createAddTimeOfDayKeyframe(
                action.tick,
                action.secondaryTick,
                static_cast<state::editing::model::CameraInterpolationType>(action.kind)
            ),
            mProject
        );
        break;
    case state::EditorActionType::MoveTimeOfDayKeyframe:
        mCommandStack.push(CommandFactory::createMoveTimeOfDayKeyframe(action.tick, action.secondaryTick), mProject);
        break;
    case state::EditorActionType::MoveTimeOfDayKeyframes:
        mCommandStack.push(CommandFactory::createMoveTimeOfDayKeyframes(action.ticks, action.secondaryTick), mProject);
        break;
    case state::EditorActionType::RemoveTimeOfDayKeyframe:
        mCommandStack.push(CommandFactory::createRemoveTimeOfDayKeyframe(action.tick), mProject);
        break;
    case state::EditorActionType::RemoveTimeOfDayKeyframes:
        mCommandStack.push(CommandFactory::createRemoveTimeOfDayKeyframes(action.ticks), mProject);
        break;
    case state::EditorActionType::SetTimeOfDayKeyframeValue:
        mCommandStack.push(
            CommandFactory::createSetTimeOfDayKeyframeValue(action.tick, action.secondaryTick),
            mProject
        );
        break;
    case state::EditorActionType::SetTimeOfDayKeyframeInterpolation:
        mCommandStack.push(
            CommandFactory::createSetTimeOfDayKeyframeInterpolation(
                action.tick,
                static_cast<state::editing::model::CameraInterpolationType>(action.kind)
            ),
            mProject
        );
        break;
    case state::EditorActionType::SetTimeOfDayKeyframesInterpolation:
        mCommandStack.push(
            CommandFactory::createSetTimeOfDayKeyframesInterpolation(
                action.ticks,
                static_cast<state::editing::model::CameraInterpolationType>(action.kind)
            ),
            mProject
        );
        break;
    case state::EditorActionType::SetTimeOfDayKeyframeBezier:
        mCommandStack.push(
            CommandFactory::createSetTimeOfDayKeyframeBezier(action.tick, action.bezierCtrl1, action.bezierCtrl2),
            mProject
        );
        break;
    case state::EditorActionType::SetTimeOfDayTrackEnabled:
        mCommandStack.push(CommandFactory::createSetTimeOfDayTrackEnabled(action.value), mProject);
        break;
    case state::EditorActionType::SetTimeOfDayTrackLocked:
        mCommandStack.push(CommandFactory::createSetTimeOfDayTrackLocked(action.value), mProject);
        break;
    case state::EditorActionType::ClearTimeOfDayKeyframes:
        mCommandStack.push(CommandFactory::createClearTimeOfDayKeyframes(), mProject);
        break;
    case state::EditorActionType::SetDaytimeOverride:
        mCommandStack.push(CommandFactory::createSetSceneDaytimeOverride(action.value, action.tick), mProject);
        break;
    case state::EditorActionType::SetSkyOverride:
        mCommandStack.push(
            CommandFactory::createSetSceneSky(static_cast<state::editing::model::SkyMode>(action.kind), action.tick),
            mProject
        );
        break;
    case state::EditorActionType::SetWeatherOverride:
        mCommandStack.push(
            CommandFactory::createSetSceneWeatherOverride(
                static_cast<state::editing::model::WeatherOverride>(action.kind)
            ),
            mProject
        );
        break;
    case state::EditorActionType::AddWeatherTrack:
        mCommandStack.push(CommandFactory::createAddWeatherTrack(), mProject);
        break;
    case state::EditorActionType::RemoveWeatherTrack:
        mCommandStack.push(CommandFactory::createRemoveWeatherTrack(), mProject);
        break;
    case state::EditorActionType::SetWeatherTrackEnabled:
        mCommandStack.push(CommandFactory::createSetWeatherTrackEnabled(action.value), mProject);
        break;
    case state::EditorActionType::SetWeatherTrackLocked:
        mCommandStack.push(CommandFactory::createSetWeatherTrackLocked(action.value), mProject);
        break;
    case state::EditorActionType::AddWeatherKeyframe:
        mCommandStack.push(
            CommandFactory::createAddWeatherKeyframe(
                action.tick,
                static_cast<state::editing::model::WeatherOverride>(action.kind)
            ),
            mProject
        );
        break;
    case state::EditorActionType::RemoveWeatherKeyframe:
        mCommandStack.push(CommandFactory::createRemoveWeatherKeyframe(action.tick), mProject);
        break;
    case state::EditorActionType::RemoveWeatherKeyframes:
        mCommandStack.push(CommandFactory::createRemoveWeatherKeyframes(action.ticks), mProject);
        break;
    case state::EditorActionType::MoveWeatherKeyframe:
        mCommandStack.push(CommandFactory::createMoveWeatherKeyframe(action.tick, action.secondaryTick), mProject);
        break;
    case state::EditorActionType::MoveWeatherKeyframes:
        mCommandStack.push(CommandFactory::createMoveWeatherKeyframes(action.ticks, action.secondaryTick), mProject);
        break;
    case state::EditorActionType::SetWeatherKeyframeValue:
        mCommandStack.push(
            CommandFactory::createSetWeatherKeyframeValue(
                action.tick,
                static_cast<state::editing::model::WeatherOverride>(action.kind)
            ),
            mProject
        );
        break;
    case state::EditorActionType::SetWeatherKeyframesValue:
        mCommandStack.push(
            CommandFactory::createSetWeatherKeyframesValue(
                action.ticks,
                static_cast<state::editing::model::WeatherOverride>(action.kind)
            ),
            mProject
        );
        break;
    case state::EditorActionType::SetEntityHidden:
        mCommandStack.push(CommandFactory::createSetEntityHidden(action.entityKeys, action.value), mProject);
        break;
    case state::EditorActionType::SetVisibilityFilter:
        if (action.visibility) {
            mCommandStack.push(CommandFactory::createSetVisibilityFilter(*action.visibility), mProject);
        }
        break;
    case state::EditorActionType::ShowAllEntities:
        mCommandStack.push(CommandFactory::createShowAllEntities(), mProject);
        break;
    case state::EditorActionType::AddAudioTrack:
        mCommandStack.push(CommandFactory::createAddAudioTrack(action.name), mProject);
        break;
    case state::EditorActionType::RemoveAudioTrack:
        mCommandStack.push(CommandFactory::createRemoveAudioTrack(action.id), mProject);
        break;
    case state::EditorActionType::RenameAudioTrack:
        mCommandStack.push(CommandFactory::createRenameAudioTrack(action.id, action.name), mProject);
        break;
    case state::EditorActionType::SetAudioTrackEnabled:
        mCommandStack.push(CommandFactory::createSetAudioTrackEnabled(action.id, action.value), mProject);
        break;
    case state::EditorActionType::SetAudioTrackMuted:
        mCommandStack.push(CommandFactory::createSetAudioTrackMuted(action.id, action.value), mProject);
        break;
    case state::EditorActionType::SetAudioTrackLocked:
        mCommandStack.push(CommandFactory::createSetAudioTrackLocked(action.id, action.value), mProject);
        break;
    case state::EditorActionType::SetAudioTrackVolume:
        mCommandStack.push(CommandFactory::createSetAudioTrackVolume(action.id, action.volume), mProject);
        break;
    case state::EditorActionType::AddAudioClip:
        mCommandStack.push(
            CommandFactory::createAddAudioClip(
                action.id,
                core::util::pathToUtf8(action.path),
                action.tick,
                action.name
            ),
            mProject
        );
        break;
    case state::EditorActionType::RemoveAudioClip:
        mCommandStack.push(CommandFactory::createRemoveAudioClip(action.id, action.secondaryId), mProject);
        break;
    case state::EditorActionType::MoveAudioClip:
        mCommandStack.push(CommandFactory::createMoveAudioClip(action.id, action.secondaryId, action.tick), mProject);
        break;
    case state::EditorActionType::SetAudioClipProps:
        mCommandStack.push(
            CommandFactory::createSetAudioClipProps(
                action.id,
                action.secondaryId,
                core::util::pathToUtf8(action.path),
                action.trimStartSeconds,
                action.durationSeconds,
                action.volume,
                action.muted
            ),
            mProject
        );
        break;
    case state::EditorActionType::SetPreviewCamera:
        mFollowingRecordedPlayer = false;
        mPreviewCameraId.reset();
        mPreviewFreeView = false;
        if (std::ranges::any_of(mProject.cameras, [&](auto const& camera) {
                return camera.id == action.id && state::editing::model::isCameraRenderable(camera);
            })) {
            mPreviewCameraId = action.id;
        }
        break;
    case state::EditorActionType::ClearPreviewCamera:
        mFollowingRecordedPlayer = false;
        mPreviewCameraId.reset();
        mPreviewFreeView = false;
        break;
    case state::EditorActionType::MoveViewToKeyframe: {
        auto const camera = std::ranges::find(mProject.cameras, action.id, &state::editing::model::CameraEntity::id);
        if (camera == mProject.cameras.end()) break;
        auto const key = camera->keysByTick.find(action.tick);
        if (key == camera->keysByTick.end()) break;

        mFollowingRecordedPlayer = false;
        mPreviewCameraId.reset();
        mPreviewFreeView = true;

        auto const& pose = key->second;
        double const tick = static_cast<double>(std::max(0, action.tick));
        if (pose.mode == state::editing::model::CameraKeyframeMode::ThirdPerson && pose.thirdPersonCustom) {
            if (auto const subjectEye = sampleReplayPoseLocked(tick, pose.subject)) {
                auto const result = keyframe::computeCustomThirdPersonPose(
                    *subjectEye,
                    pose.thirdPersonOffset,
                    pose.thirdPersonDistance,
                    pose.thirdPersonYaw,
                    pose.thirdPersonPitch,
                    pose.thirdPersonRoll,
                    pose.thirdPersonFov,
                    pose.thirdPersonFollowRotation
                );
                mFreeX     = result.camera.x;
                mFreeY     = result.camera.y;
                mFreeZ     = result.camera.z;
                mFreeYaw   = result.camera.yaw;
                mFreePitch = std::clamp(result.camera.pitch, -89.9f, 89.9f);
                mFreeFov   = result.camera.fov;
            }
            break;
        }

        mFreeX     = pose.position.x;
        mFreeY     = pose.position.y;
        mFreeZ     = pose.position.z;
        mFreeYaw   = pose.yaw;
        mFreePitch = std::clamp(pose.pitch, -89.9f, 89.9f);
        mFreeFov   = pose.fov;
        if (pose.mode == state::editing::model::CameraKeyframeMode::Interpolated && pose.lookAtEnabled) {
            if (auto const subjectEye = sampleReplayPoseLocked(tick, pose.lookAtTarget)) {
                if (auto const aim = keyframe::aimAngles(
                        pose.position,
                        {subjectEye->x, subjectEye->y + pose.lookAtOffsetY, subjectEye->z}
                    )) {
                    mFreeYaw   = aim->first;
                    mFreePitch = std::clamp(aim->second, -89.9f, 89.9f);
                }
            }
        }
        break;
    }
    default:
        break;
    }

    state::editing::ClipOps::syncActiveSceneFromWorking(mProject);
    if (mProject.activeSceneId != previousSceneId) {
        mPreviewCameraId.reset();
    }
    if (mPreviewCameraId
        && !std::ranges::any_of(mProject.cameras, [&](auto const& camera) {
               return camera.id == *mPreviewCameraId && state::editing::model::isCameraRenderable(camera);
           })) {
        mPreviewCameraId.reset();
    }
    publishCameraTimelineLocked();
}

void AndroidEditorSession::ensureProjectLocked(int totalTicks, std::string_view replayPath) {
    int const sanitizedTicks = std::max(0, totalTicks);
    mProject                 = {};
    mProject.projectPath     = std::string(replayPath);
    mProject.totalTicks      = sanitizedTicks;
    state::editing::ClipOps::ensureDefaultScene(mProject);
    mCommandStack.clear();
    mLastHistoryEvent = {};
    mProjectFile.clear();
    mProjectError.clear();
    mLastSavedAt = {};
    loadProjectForReplayLocked(replayPath);
    mCommandStack.markSaved();
    mLastAutosave = std::chrono::steady_clock::now();
}

void AndroidEditorSession::loadProjectForReplayLocked(std::string_view replayPath) {
    mProjectFile.clear();
    mProjectError.clear();
    if (replayPath.empty()) return;

    mProjectFile = state::editing::ProjectStore::defaultProjectPath(replayPath);
    if (!state::editing::ProjectStore::exists(mProjectFile)) return;

    state::editing::model::EditorStateExt loaded;
    std::string                           error;
    if (!state::editing::ProjectStore::load(mProjectFile, loaded, error)) {
        mProjectError = error;
        ports::logWarn("Unable to load Android editor project {}: {}", core::util::pathToUtf8(mProjectFile), error);
        return;
    }

    int const loadedTotalTicks = loaded.totalTicks;
    loaded.projectPath         = mProject.projectPath;
    loaded.totalTicks          = mProject.totalTicks;
    state::editing::ClipOps::ensureDefaultScene(loaded);
    state::editing::ClipOps::syncTotalTicks(loaded, loadedTotalTicks);
    mProject = std::move(loaded);
}

bool AndroidEditorSession::saveProjectLocked(std::filesystem::path const& path) {
    if (path.empty()) return false;

    state::editing::ClipOps::syncActiveSceneFromWorking(mProject);
    std::string error;
    if (!state::editing::ProjectStore::save(mProject, path, error)) {
        mProjectError = error;
        ports::logError("Unable to save Android editor project {}: {}", core::util::pathToUtf8(path), error);
        return false;
    }
    mProjectFile = path;
    mProjectError.clear();
    mCommandStack.markSaved();
    mLastAutosave = std::chrono::steady_clock::now();
    mLastSavedAt  = std::chrono::system_clock::now();
    return true;
}

void AndroidEditorSession::autosaveIfDueLocked() {
    if (mProjectFile.empty() || mCommandStack.isAtSavedState() || mExport.active) return;
    auto const now = std::chrono::steady_clock::now();
    if (now - mLastAutosave < kAutosaveInterval) return;
    mLastAutosave = now;
    (void)saveProjectLocked(mProjectFile);
}

void AndroidEditorSession::flushProjectOnCloseLocked() {
    if (mProjectFile.empty() || mCommandStack.isAtSavedState()) return;
    (void)saveProjectLocked(mProjectFile);
}

void AndroidEditorSession::publishCameraTimelineLocked() {
    if (mProject.cameras.empty()) {
        mPublishedTimeline.reset();
        keyframe::clearCameraTimeline(keyframe::CameraTimelineSource::Preview);
        return;
    }

    std::shared_ptr<AndroidReplayData const> replaySnap = std::make_shared<AndroidReplayData const>(*mActiveReplay);
    auto entitySampler = [replaySnap](visuals::ReplaySampleTime const& time, std::string const& subject)
        -> std::optional<keyframe::CameraRenderState> {
        return sampleReplayEntityAnchor(*replaySnap, static_cast<double>(time.value()), subject);
    };

    auto evaluator = std::make_shared<keyframe::CameraTimelineEvaluator>(
        mProject,
        mPreviewCameraId,
        false,
        std::vector<int>{},
        keyframe::SubjectViewSampler{},
        std::move(entitySampler),
        keyframe::CameraRayClipper{}
    );
    if (mPreviewFreeView) {
        evaluator->forceFreeView();
    }
    mPublishedTimeline = evaluator;
    keyframe::publishCameraTimeline(keyframe::CameraTimelineSource::Preview, std::move(evaluator));
}

void AndroidEditorSession::seedFreeCameraFromReplayLocked() {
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
}

void AndroidEditorSession::syncLiveEntitiesLocked(std::vector<state::ViewportEntityView> liveEntities) {
    mCachedLiveEntities = std::move(liveEntities);
}

bool AndroidEditorSession::startExportJobLocked(state::QueuedExportJob job, std::optional<int> preExportTick) {
    auto jobProject = resolveExportJobProject(mProject, job);
    if (!jobProject) {
        mExportStatus.state   = exporting::ExportState::Faulted;
        mExportStatus.error   = exporting::ExportError::InvalidTimeline;
        mExportStatus.message = "The selected scene no longer exists";
        return false;
    }

    // Android supports PNG sequence export; desktop FFmpeg video containers are unavailable.
    exporting::applyLegacyExportFormat(job.settings, exporting::ExportFormat::PngSequence);
    if (job.settings.outputDirectory.empty() || job.settings.outputDirectory == "mods/playback/exports") {
        job.settings.outputDirectory = ports::platformHost().dataDir() / "exports";
    }
    if (job.settings.resolutionX == 0 || job.settings.resolutionY == 0) {
        job.settings.resolutionX = 1280;
        job.settings.resolutionY = 720;
    }

    auto compiled = exporting::ExportPlanCompiler::compile(job.settings, *jobProject);
    if (!compiled) {
        mExportStatus.state   = exporting::ExportState::Faulted;
        mExportStatus.error   = compiled.error;
        mExportStatus.message = std::move(compiled.message);
        return false;
    }

    compiled.plan->outputPath = exporting::findAvailableExportPath(compiled.plan->outputPath);
    std::error_code ec;
    std::filesystem::create_directories(compiled.plan->outputPath, ec);
    if (ec && !std::filesystem::is_directory(compiled.plan->outputPath)) {
        mExportStatus.state   = exporting::ExportState::Faulted;
        mExportStatus.error   = exporting::ExportError::DirectoryCreateFailed;
        mExportStatus.message = ec.message();
        return false;
    }

    std::shared_ptr<AndroidReplayData const> replaySnap = std::make_shared<AndroidReplayData const>(*mActiveReplay);
    auto entitySampler = [replaySnap](visuals::ReplaySampleTime const& time, std::string const& subject)
        -> std::optional<keyframe::CameraRenderState> {
        return sampleReplayEntityAnchor(*replaySnap, static_cast<double>(time.value()), subject);
    };
    auto const cameraFallback = (job.sceneId.empty() || job.sceneId == mProject.activeSceneId)
                                    ? mPreviewCameraId
                                    : std::nullopt;
    auto timeline = std::make_shared<keyframe::CameraTimelineEvaluator>(
        *jobProject,
        cameraFallback,
        true,
        std::vector<int>{},
        keyframe::SubjectViewSampler{},
        std::move(entitySampler),
        keyframe::CameraRayClipper{}
    );

    mExport.active        = true;
    mExport.paused        = false;
    mExport.plan          = std::move(*compiled.plan);
    mExport.project       = std::move(*jobProject);
    mExport.timeline      = std::move(timeline);
    mExport.frameIndex    = 0;
    mExport.preExportTick = preExportTick;

    mExportStatus                 = {};
    mExportStatus.state           = exporting::ExportState::Running;
    mExportStatus.format          = exporting::ExportFormat::PngSequence;
    mExportStatus.outputPath      = mExport.plan.outputPath;
    mExportStatus.totalFrames     = mExport.plan.frameCount;
    mExportStatus.batchIndex      = mExport.batchIndex;
    mExportStatus.batchTotal      = mExport.batchTotal;
    mExportStatus.batchLabel      = mExport.batchLabel;
    return true;
}

void AndroidEditorSession::clearExportLocked(bool restoreState) {
    auto const restoreTick = mExport.preExportTick;
    mExport.active         = false;
    mExport.paused         = false;
    mExport.frameIndex     = 0;
    mExport.preExportTick.reset();
    mExport.pendingBatch.clear();
    mExport.batchIndex = 0;
    mExport.batchTotal = 0;
    mExport.batchLabel.clear();
    mExport.timeline.reset();
    if (restoreState && restoreTick.has_value()) {
        mCurrentTick     = std::clamp(*restoreTick, 0, std::max(0, mTotalTicks));
        mTickAccumulator = 0.0f;
    }
}

std::optional<keyframe::CameraRenderState>
AndroidEditorSession::sampleReplayPoseLocked(double tick, std::string_view subject) const {
    if (!mActiveReplay) return std::nullopt;
    return sampleReplayEntityAnchor(*mActiveReplay, tick, subject);
}

std::optional<state::editing::model::CameraKeyframe> AndroidEditorSession::captureCameraKeyframeLocked() const {
    state::editing::model::CameraKeyframe key;
    key.position = {mFreeX, mFreeY, mFreeZ};
    key.yaw      = mFreeYaw;
    key.pitch    = mFreePitch;
    key.roll     = 0.0f;
    key.fov      = mFreeFov;
    return key;
}

void AndroidEditorSession::rebuildStateLocked() {
    mProject.currentTick   = mCurrentTick;
    mProject.playing       = !mPaused;
    mProject.playbackSpeed = mPlaybackSpeed;

    state::EditorState s;
    s.replayVisible                          = mReplayVisible;
    s.editorVisible                          = mEditorVisible;
    s.hudVisible                             = mHudVisible;
    s.paused                                 = mPaused;
    s.seekPending                            = false;
    s.followingRecordedPlayer                = mFollowingRecordedPlayer;
    s.followThirdPerson                      = mFollowThirdPerson;
    s.replayHasServerResourcePacks           = false;
    s.loadedWithServerResourcePacksDisabled  = false;
    s.disableServerResourcePacks             = ports::platformHost().config().replay.disableServerResourcePacks;
    s.replaySubjectChoice                    = mReplaySubjectChoice;
    s.playbackSpeed                          = mPlaybackSpeed;
    s.currentTick                            = mCurrentTick;
    s.totalTicks                             = mTotalTicks;
    s.previewFreeView                        = mPreviewFreeView;

    if (mHasActiveReplay && mActiveReplay) {
        s.recordedGameVersion      = mActiveReplay->entry.gameVersion;
        s.compatibilityReport.mode = mActiveReplay->entry.compatibilityMode;
        s.activeReplayWorldName    = mActiveReplay->entry.worldName;

        for (auto const& ent : mActiveReplay->entities) {
            if (ent.isPlayer) {
                s.replayPlayers.push_back({ent.id, ent.name, ent.isRecorder, true});
            } else {
                s.replayEntities.push_back({ent.id, ent.name, 0.0f, true, 0});
            }
            s.viewportEntities.push_back({
                ent.id,
                ent.name,
                ent.x,
                ent.y,
                ent.z,
                ent.isPlayer ? 1.8f : 1.5f,
                0.0f,
                ent.isRecorder,
                ent.isPlayer,
                !ent.isPlayer,
                0,
            });
        }
    }

    for (auto const& live : mCachedLiveEntities) {
        bool const alreadyPresent = std::ranges::any_of(s.viewportEntities, [&](auto const& existing) {
            return existing.choice == live.choice;
        });
        if (!alreadyPresent) {
            s.viewportEntities.push_back(live);
            if (live.player) {
                s.replayPlayers.push_back({live.choice, live.label, live.recorder, true});
            } else {
                s.replayEntities.push_back({live.choice, live.label, live.distance, live.mob, live.filter});
            }
        }
    }

    s.project       = std::make_shared<state::editing::model::EditorStateExt const>(mProject);
    s.cameraTimeline = mPublishedTimeline;
    s.activeCameraId =
        keyframe::resolveActiveCameraId(s.followingRecordedPlayer, s.cameraTimeline.get(), s.currentTick);

    s.canUndo      = mCommandStack.canUndo();
    s.canRedo      = mCommandStack.canRedo();
    s.undoCount    = mCommandStack.undoCount();
    s.redoCount    = mCommandStack.redoCount();
    s.undoLabel    = mCommandStack.undoLabel();
    s.redoLabel    = mCommandStack.redoLabel();
    s.undoHistory  = mCommandStack.recentUndoLabels(20);
    s.redoHistory  = mCommandStack.recentRedoLabels(20);
    s.historyEvent = mLastHistoryEvent;

    s.persistence.dirty       = mEditorVisible && !mCommandStack.isAtSavedState();
    s.persistence.projectFile = mProjectFile.empty() ? std::string{} : core::util::pathToUtf8(mProjectFile.filename());
    s.persistence.error       = mProjectError;
    s.persistence.savedAt     = mLastSavedAt;
    s.persistence.autosaveInSeconds = -1;
    if (s.persistence.dirty && !mProjectFile.empty()) {
        auto const left = kAutosaveInterval - (std::chrono::steady_clock::now() - mLastAutosave);
        s.persistence.autosaveInSeconds =
            std::max(0, static_cast<int>(std::chrono::ceil<std::chrono::seconds>(left).count()));
    }

    s.capabilities.cameraEditing     = mEditorVisible;
    s.capabilities.videoEditing      = mEditorVisible;
    s.capabilities.videoExport       = mEditorVisible;
    s.capabilities.ffmpegVideoExport = false;

    s.exportStatus      = mExportStatus;
    s.browser.visible   = mBrowserVisible;
    s.browser.operation = mBrowserOperation;
    s.browser.error     = mBrowserError;
    s.browser.snapshot  = mBrowserSnapshot;

    mState = std::move(s);
}

state::EditorState AndroidEditorSession::snapshotState() const {
    std::lock_guard lock(mMutex);
    return mState;
}

} // namespace playback::platform::android
