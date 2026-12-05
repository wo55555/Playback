#include "playback/core/recording/RecordingEngine.h"

#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/util/PathUtf8.h"
#include "playback/packet/PacketLifecycle.h"
#include "playback/ports/PlatformHost.h"
#include "playback/ports/ZipArchive.h"
#include "playback/utils/PathUtils.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <iomanip>
#include <sstream>
#include <system_error>
#include <utility>

namespace playback::core::recording {

namespace {

[[nodiscard]] std::string makeRecordingName() {
    auto const now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm    tm{};
#if defined(_MSC_VER)
    localtime_s(&tm, &now);
#else
    localtime_r(&now, &tm);
#endif
    std::ostringstream oss;
    oss << "Replay " << std::put_time(&tm, "%Y-%m-%d %H-%M-%S");
    return oss.str();
}

[[nodiscard]] std::filesystem::path
makeUniquePlaybackPath(std::filesystem::path const& dir, std::string const& baseName) {
    std::string const safeBase = baseName.empty() ? makeRecordingName() : baseName;
    std::error_code   ec;
    auto              candidate = dir / core::util::utf8ToPath(safeBase + ".playback");
    if (!std::filesystem::exists(candidate, ec)) {
        return candidate;
    }
    for (int suffix = 2; suffix < 1000; ++suffix) {
        candidate = dir / core::util::utf8ToPath(safeBase + " (" + std::to_string(suffix) + ").playback");
        ec.clear();
        if (!std::filesystem::exists(candidate, ec)) {
            return candidate;
        }
    }
    return dir / core::util::utf8ToPath(safeBase + ".playback");
}

void setOptionalError(std::string* error, std::string message) {
    if (error != nullptr) {
        *error = std::move(message);
    }
}

} // namespace

RecordingEngine::RecordingEngine(ports::IGameRuntime& runtime, std::filesystem::path replaysDirOverride)
: mRuntime(runtime),
  mAlive(std::make_shared<std::atomic<bool>>(true)),
  mReplaysDirOverride(std::move(replaysDirOverride)) {}

RecordingEngine::~RecordingEngine() {
    mAlive->store(false, std::memory_order_release);
}

void RecordingEngine::setThumbnailCaptureCallback(ThumbnailPngCaptureFn fn) {
    std::lock_guard lock(mMutex);
    mThumbnailCaptureFn = std::move(fn);
}

void RecordingEngine::setReplaysDirectory(std::filesystem::path dir) {
    std::lock_guard lock(mMutex);
    mReplaysDirOverride = std::move(dir);
}

void RecordingEngine::attachPacketObserver() {
    auto alive = mAlive;
    mRuntime.setInboundPacketObserver([this, alive = std::move(alive)](uint16_t packetId, std::string payload) {
        if (!alive->load(std::memory_order_acquire)) {
            return;
        }
        onObservedPacket(packetId, std::move(payload));
    });

    bool const captureReady = mRuntime.capabilities().packetCapture;
    bool const inWorld      = mRuntime.isInWorld() || mRuntime.isInServer();
    bool const suppressed   = mSuppressPassiveCapture.load(std::memory_order_acquire);
    if (captureReady && inWorld && !suppressed) {
        mRuntime.setPacketCaptureEnabled(true);
        mPacketCaptureEnabled.store(true, std::memory_order_release);
    }
}

void RecordingEngine::detachPacketObserver() {
    mRuntime.setInboundPacketObserver({});
    if (mPacketCaptureEnabled.exchange(false, std::memory_order_acq_rel)) {
        mRuntime.setPacketCaptureEnabled(false);
    }
}

bool RecordingEngine::startRecording(std::string* error) {
    if (!mRuntime.capabilities().packetCapture) {
        setOptionalError(error, "Packet capture is not supported by runtime");
        return false;
    }
    if (mRecording.load(std::memory_order_acquire) || mSaving.load(std::memory_order_acquire)) {
        setOptionalError(error, "Recording is already active");
        return false;
    }

    ports::LivePose const livePose        = mRuntime.readLivePose();
    std::string const     displayName     = makeRecordingName();
    std::string const     gameVersion     = ports::platformHost().currentGameVersion();
    int const             protocolVersion = ports::platformHost().currentProtocolVersion();

    core::format::PlaybackArchiveWriteOptions opts;
    opts.displayName     = displayName;
    opts.gameVersion     = gameVersion;
    opts.protocolVersion = static_cast<uint32_t>(std::max(0, protocolVersion));

    float const poseX     = livePose.valid ? livePose.x : 0.0f;
    float const poseY     = livePose.valid ? livePose.y : 72.0f;
    float const poseZ     = livePose.valid ? livePose.z : 0.0f;
    float const poseYaw   = livePose.valid ? livePose.yaw : 0.0f;
    float const posePitch = livePose.valid ? livePose.pitch : 0.0f;
    float const poseFov   = (livePose.valid && livePose.fov > 1.0f) ? livePose.fov : 70.0f;

    core::format::PlaybackSnapshotContext initialCtx{};
    initialCtx.dimensionId        = 0;
    initialCtx.dimensionMinHeight = -64;
    initialCtx.dimensionMaxHeight = 320;
    initialCtx.dimensionName      = "Overworld";
    initialCtx.x                  = poseX;
    initialCtx.y                  = poseY;
    initialCtx.z                  = poseZ;
    initialCtx.yaw                = poseYaw;
    initialCtx.pitch              = posePitch;
    initialCtx.fov                = poseFov;
    initialCtx.hasView            = livePose.valid;
    initialCtx.viewX              = poseX;
    initialCtx.viewY              = poseY;
    initialCtx.viewZ              = poseZ;
    initialCtx.viewYaw            = poseYaw;
    initialCtx.viewPitch          = posePitch;

    std::size_t seededConfigs = 0;
    std::size_t seededFull    = 0;
    std::size_t seededSub     = 0;
    {
        std::lock_guard lock(mMutex);
        if (mRecording.load(std::memory_order_acquire) || mSaving.load(std::memory_order_acquire)) {
            setOptionalError(error, "Recording is already active");
            return false;
        }

        mArchiveWriter.begin(std::move(opts), initialCtx);
        mPassiveCache.seedWriter(mArchiveWriter, &seededConfigs, &seededFull, &seededSub);
        mArchiveWriter.updatePlayerPose(poseX, poseY, poseZ, poseYaw, posePitch, poseFov);
        mCurrentDisplayName = displayName;
        mRecordedTicks.store(0, std::memory_order_release);
        mRecordedPacketCount.store(
            static_cast<uint64_t>(mArchiveWriter.recordedPacketCount()),
            std::memory_order_release
        );
        mPaused.store(false, std::memory_order_release);
        mRecording.store(true, std::memory_order_release);
    }

    mRuntime.setPacketCaptureEnabled(true);
    mPacketCaptureEnabled.store(true, std::memory_order_release);

    ports::logInfo(
        "RecordingEngine: started recording name={} seeded_configs={} seeded_full={} seeded_sub={}",
        displayName,
        seededConfigs,
        seededFull,
        seededSub
    );
    return true;
}

bool RecordingEngine::togglePause() {
    bool nextPaused = false;
    {
        std::lock_guard lock(mMutex);
        if (!mRecording.load(std::memory_order_acquire)) {
            return false;
        }
        nextPaused = !mPaused.load(std::memory_order_acquire);
        mPaused.store(nextPaused, std::memory_order_release);
    }

    mRuntime.setPacketCaptureEnabled(!nextPaused);
    mPacketCaptureEnabled.store(!nextPaused, std::memory_order_release);
    return true;
}

bool RecordingEngine::stopAndSave(std::filesystem::path* outSavedPath, std::string* error) {
    ThumbnailPngCaptureFn thumbnailFn;
    std::string           displayName;
    std::filesystem::path outDir;
    {
        std::lock_guard lock(mMutex);
        if (!mRecording.load(std::memory_order_acquire) || mSaving.load(std::memory_order_acquire)) {
            setOptionalError(error, "No active recording");
            return false;
        }
        mRecording.store(false, std::memory_order_release);
        mPaused.store(false, std::memory_order_release);
        mSaving.store(true, std::memory_order_release);
        thumbnailFn = mThumbnailCaptureFn;
        displayName = mCurrentDisplayName;
        outDir      = mReplaysDirOverride;
    }

    std::vector<uint8_t> thumbnailPng;
    if (thumbnailFn) {
        thumbnailPng = thumbnailFn();
    }

    if (outDir.empty()) {
        outDir = utils::PathUtils::getReplaysDir();
    }
    std::error_code ec;
    std::filesystem::create_directories(outDir, ec);
    std::filesystem::path const outputPath = makeUniquePlaybackPath(outDir, displayName);

    std::string saveErr;
    bool        saved       = false;
    int         ticks       = 0;
    uint64_t    packets     = 0;
    std::size_t levelChunks = 0;
    std::size_t subChunks   = 0;
    {
        std::lock_guard lock(mMutex);
        if (!thumbnailPng.empty()) {
            mArchiveWriter.setThumbnailPng(std::move(thumbnailPng));
        }
        saved       = mArchiveWriter.finishAndSave(ports::zipArchive(), outputPath, &saveErr);
        ticks       = mArchiveWriter.totalTicks();
        packets     = static_cast<uint64_t>(mArchiveWriter.recordedPacketCount());
        levelChunks = mArchiveWriter.levelChunkCacheCount();
        subChunks   = mArchiveWriter.subChunkCacheCount();

        mArchiveWriter = core::format::PlaybackArchiveWriter{};
        mCurrentDisplayName.clear();
        mRecordedTicks.store(0, std::memory_order_release);
        mRecordedPacketCount.store(0, std::memory_order_release);
        if (saved) {
            mLastSavedPath = outputPath;
        }
        mSaving.store(false, std::memory_order_release);
    }

    bool const wantCapture = mRuntime.capabilities().packetCapture
                          && (mRuntime.isInWorld() || mRuntime.isInServer())
                          && !mSuppressPassiveCapture.load(std::memory_order_acquire);
    if (wantCapture != mPacketCaptureEnabled.load(std::memory_order_acquire)) {
        mRuntime.setPacketCaptureEnabled(wantCapture);
        mPacketCaptureEnabled.store(wantCapture, std::memory_order_release);
    }

    if (!saved) {
        std::string const errText = saveErr.empty() ? "Failed to save .playback archive" : std::move(saveErr);
        ports::logError(
            "RecordingEngine: failed to save .playback path={}: {}",
            core::util::pathToUtf8(outputPath),
            errText
        );
        setOptionalError(error, errText);
        return false;
    }

    ports::logInfo(
        "RecordingEngine: saved .playback path={} ticks={} packets={} levelChunks={} subChunks={}",
        core::util::pathToUtf8(outputPath),
        ticks,
        static_cast<unsigned long long>(packets),
        levelChunks,
        subChunks
    );
    if (outSavedPath != nullptr) {
        *outSavedPath = outputPath;
    }
    return true;
}

bool RecordingEngine::discard() {
    int ticks = 0;
    {
        std::lock_guard lock(mMutex);
        if (!mRecording.load(std::memory_order_acquire) || mSaving.load(std::memory_order_acquire)) {
            return false;
        }
        ticks = mRecordedTicks.load(std::memory_order_acquire);
        mRecording.store(false, std::memory_order_release);
        mPaused.store(false, std::memory_order_release);
        mArchiveWriter = core::format::PlaybackArchiveWriter{};
        mCurrentDisplayName.clear();
        mRecordedTicks.store(0, std::memory_order_release);
        mRecordedPacketCount.store(0, std::memory_order_release);
    }

    bool const wantCapture = mRuntime.capabilities().packetCapture
                          && (mRuntime.isInWorld() || mRuntime.isInServer())
                          && !mSuppressPassiveCapture.load(std::memory_order_acquire);
    if (wantCapture != mPacketCaptureEnabled.load(std::memory_order_acquire)) {
        mRuntime.setPacketCaptureEnabled(wantCapture);
        mPacketCaptureEnabled.store(wantCapture, std::memory_order_release);
    }

    ports::logInfo("RecordingEngine: discarded recording (ticks={})", ticks);
    return true;
}

void RecordingEngine::onObservedPacket(uint16_t packetId, std::string payload) {
    bool const recording = mRecording.load(std::memory_order_acquire);
    if (!recording) {
        if (mSuppressPassiveCapture.load(std::memory_order_acquire)) {
            return;
        }

        bool const isFullChunk = (packetId == core::protocol::PacketIds::FullChunkData);
        bool const isSubChunk  = (packetId == core::protocol::PacketIds::SubChunkPacket);
        bool const isSetTime   = (packetId == core::protocol::PacketIds::SetTime);
        auto const semantics   = packet::describePacketLifecycle(packetId);
        bool const isConfig    = semantics.isConfiguration();
        if (!isFullChunk && !isSubChunk && !isSetTime && !isConfig) {
            return;
        }

        std::lock_guard lock(mMutex);
        if (mRecording.load(std::memory_order_acquire) || mSaving.load(std::memory_order_acquire)
            || mSuppressPassiveCapture.load(std::memory_order_acquire)) {
            return;
        }
        mPassiveCache.observePacket(packetId, std::move(payload));
        mPassiveCacheNonEmpty.store(!mPassiveCache.empty(), std::memory_order_release);
        return;
    }

    if (mPaused.load(std::memory_order_acquire)) {
        return;
    }

    std::lock_guard lock(mMutex);
    if (!mRecording.load(std::memory_order_acquire) || mPaused.load(std::memory_order_acquire)
        || !mArchiveWriter.isActive()) {
        return;
    }
    mArchiveWriter.recordPacket(packetId, std::move(payload));
    mRecordedPacketCount.store(static_cast<uint64_t>(mArchiveWriter.recordedPacketCount()), std::memory_order_release);
}

void RecordingEngine::onGameTick(int tickDelta, uint32_t packetsThisTick) {
    (void)packetsThisTick;
    if (!mRecording.load(std::memory_order_acquire) || mPaused.load(std::memory_order_acquire)) {
        return;
    }

    ports::LivePose const pose = mRuntime.readLivePose();

    std::lock_guard lock(mMutex);
    if (!mRecording.load(std::memory_order_acquire) || mPaused.load(std::memory_order_acquire)
        || !mArchiveWriter.isActive()) {
        return;
    }

    if (pose.valid) {
        float const fov = pose.fov > 1.0f ? pose.fov : 70.0f;
        mArchiveWriter.updatePlayerPose(pose.x, pose.y, pose.z, pose.yaw, pose.pitch, fov);
    }

    int const clampedDelta = std::clamp(tickDelta, 1, 20);
    for (int i = 0; i < clampedDelta; ++i) {
        mArchiveWriter.recordTick();
    }

    mRecordedTicks.store(mArchiveWriter.totalTicks(), std::memory_order_release);
    mRecordedPacketCount.store(static_cast<uint64_t>(mArchiveWriter.recordedPacketCount()), std::memory_order_release);
}

void RecordingEngine::syncPassiveCapture(bool inWorld, bool replayActive) {
    mSuppressPassiveCapture.store(replayActive, std::memory_order_release);

    bool const captureReady               = mRuntime.capabilities().packetCapture;
    bool const recordingNow               = mRecording.load(std::memory_order_acquire);
    bool       shouldUpdatePacketCapture  = false;
    bool       desiredPacketCaptureActive = false;
    bool       shouldClearPassiveCache    = false;

    if (replayActive) {
        if (mPacketCaptureEnabled.load(std::memory_order_acquire)) {
            shouldUpdatePacketCapture  = true;
            desiredPacketCaptureActive = false;
        }
        if (mPassiveCacheNonEmpty.load(std::memory_order_acquire)) {
            shouldClearPassiveCache = true;
        }
    } else {
        bool const pausedNow   = recordingNow && mPaused.load(std::memory_order_acquire);
        bool const wantCapture = captureReady && !pausedNow && (inWorld || recordingNow);
        if (wantCapture != mPacketCaptureEnabled.load(std::memory_order_acquire)) {
            shouldUpdatePacketCapture  = true;
            desiredPacketCaptureActive = wantCapture;
        }
        if (!recordingNow && !inWorld && mPassiveCacheNonEmpty.load(std::memory_order_acquire)) {
            shouldClearPassiveCache = true;
        }
    }

    if (shouldClearPassiveCache) {
        std::lock_guard lock(mMutex);
        mPassiveCache.clear();
        mPassiveCacheNonEmpty.store(false, std::memory_order_release);
    }

    if (shouldUpdatePacketCapture) {
        mRuntime.setPacketCaptureEnabled(desiredPacketCaptureActive);
        mPacketCaptureEnabled.store(desiredPacketCaptureActive, std::memory_order_release);
    }
}

bool RecordingEngine::isRecording() const noexcept { return mRecording.load(std::memory_order_acquire); }

bool RecordingEngine::isPaused() const noexcept {
    return mRecording.load(std::memory_order_acquire) && mPaused.load(std::memory_order_acquire);
}

int RecordingEngine::recordedTicks() const noexcept { return mRecordedTicks.load(std::memory_order_acquire); }

uint64_t RecordingEngine::recordedPacketCount() const noexcept {
    return mRecordedPacketCount.load(std::memory_order_acquire);
}

std::filesystem::path RecordingEngine::lastSavedPath() const {
    std::lock_guard lock(mMutex);
    return mLastSavedPath;
}

std::string RecordingEngine::currentDisplayName() const {
    std::lock_guard lock(mMutex);
    return mCurrentDisplayName;
}

} // namespace playback::core::recording
