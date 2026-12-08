#include "playback/core/recording/RecordingEngine.h"

#include "playback/CompatApi.h"
#include "playback/configuration/Config.h"
#include "playback/core/action/ActionRegistry.h"
#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/recording/GameRuntimeRecordingBackend.h"
#include "playback/core/recording/RecordingNaming.h"
#include "playback/core/recording/ReplayArchiveExporter.h"
#include "playback/core/util/PathUtf8.h"
#include "playback/packet/PacketLifecycle.h"
#include "playback/ports/PlatformHost.h"
#include "playback/utils/PathUtils.h"

#include <uuid.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iterator>
#include <random>
#include <ranges>
#include <system_error>
#include <utility>

namespace playback::core::recording {

namespace {

[[nodiscard]] float finiteOrZero(float value) noexcept { return std::isfinite(value) ? value : 0.0f; }

[[nodiscard]] std::string uuidReplayName() {
    static std::random_device randomDevice;
    static std::mt19937       generator(randomDevice());
    static std::mutex         rngMutex;

    std::lock_guard lock(rngMutex);
    auto const      id = uuids::uuid_random_generator(generator)();
    return uuids::to_string(id);
}

[[nodiscard]] std::string trimReplayName(std::string_view input) {
    auto const first = input.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) {
        return {};
    }
    auto const last = input.find_last_not_of(" \t\r\n");
    return std::string(input.substr(first, last - first + 1));
}

void setOptionalError(std::string* error, std::string message) {
    if (error != nullptr) {
        *error = std::move(message);
    }
}

[[nodiscard]] bool writePngBytesToFile(std::filesystem::path const& outPath, std::vector<uint8_t> const& bytes) {
    if (outPath.empty() || bytes.empty()) {
        return false;
    }
    std::error_code ec;
    if (auto const parent = outPath.parent_path(); !parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            return false;
        }
    }
    std::ofstream file(outPath, std::ios::binary | std::ios::trunc);
    if (!file.is_open()) {
        return false;
    }
    file.write(reinterpret_cast<char const*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    file.flush();
    return static_cast<bool>(file);
}

} // namespace

RecordingEngine::RecordingEngine(ports::IRecordingBackend& backend, std::filesystem::path replaysDirOverride)
: mOwnedRuntimeBackend(nullptr),
  mBackend(backend),
  mAlive(std::make_shared<std::atomic<bool>>(true)),
  mReplaysDirOverride(std::move(replaysDirOverride)) {}

RecordingEngine::RecordingEngine(ports::IGameRuntime& runtime, std::filesystem::path replaysDirOverride)
: mOwnedRuntimeBackend(std::make_unique<GameRuntimeRecordingBackend>(runtime)),
  mBackend(*mOwnedRuntimeBackend),
  mAlive(std::make_shared<std::atomic<bool>>(true)),
  mReplaysDirOverride(std::move(replaysDirOverride)) {}

RecordingEngine::~RecordingEngine() {
    mAlive->store(false, std::memory_order_release);
    if (mObserverAttached.load(std::memory_order_acquire)) {
        mBackend.setInboundPacketObserver({});
        mObserverAttached.store(false, std::memory_order_release);
    }
    waitForExport();

    std::unique_ptr<core::format::AsyncArchiveWriter> writerToCancel;
    bool                                              aborted = false;
    {
        std::lock_guard lock(mMutex);
        auto const      state = mState.load(std::memory_order_acquire);
        if (state != State::Idle || mArchiveWriter) {
            writerToCancel = std::move(mArchiveWriter);
            mState.store(State::Idle, std::memory_order_release);
            aborted = true;
        }
    }
    if (aborted) {
        mBackend.onRecordingAborted();
    }
    if (writerToCancel) {
        writerToCancel->cancel();
    }
}

void RecordingEngine::setThumbnailCaptureCallback(ThumbnailPngCaptureFn fn) {
    if (mOwnedRuntimeBackend) {
        mOwnedRuntimeBackend->setThumbnailCaptureCallback(fn);
    }
    std::lock_guard lock(mMutex);
    mHasThumbnailCallback.store(static_cast<bool>(fn), std::memory_order_release);
    mThumbnailCaptureFn = std::move(fn);
}

void RecordingEngine::setReplaysDirectory(std::filesystem::path dir) {
    std::lock_guard lock(mMutex);
    mReplaysDirOverride = std::move(dir);
}

void RecordingEngine::setChunkDurationTicks(int ticks) noexcept {
    mChunkDurationTicks.store(std::max(1, ticks), std::memory_order_release);
}

void RecordingEngine::attachPacketObserver() {
    auto alive = mAlive;
    mBackend.setInboundPacketObserver([this, alive = std::move(alive)](uint16_t packetId, std::string payload) {
        if (!alive->load(std::memory_order_acquire)) {
            return;
        }
        onObservedPacket(packetId, std::move(payload));
    });
    mObserverAttached.store(true, std::memory_order_release);

    bool const captureReady = mBackend.capabilities().packetCapture;
    bool const inWorld      = mBackend.isInWorld();
    bool const suppressed   = mSuppressPassiveCapture.load(std::memory_order_acquire);
    if (captureReady && inWorld && !suppressed) {
        applyPacketCaptureEnabled(true, true);
    }
}

void RecordingEngine::detachPacketObserver() {
    mObserverAttached.store(false, std::memory_order_release);
    mBackend.setInboundPacketObserver({});
    applyPacketCaptureEnabled(false);
}

bool RecordingEngine::startRecording(std::string* error) {
    std::lock_guard opLock(mOpMutex);

    if (mBackend.isReplayMode()) {
        setOptionalError(error, "Cannot start recording during replay mode");
        return false;
    }

    if (mHasPendingRecording.load(std::memory_order_acquire)) {
        std::string pendingErr;
        if (!savePendingRecordingImpl({}, nullptr, &pendingErr)) {
            ports::logError(
                "RecordingEngine: unable to save the finished recording before starting a new one: {}",
                pendingErr
            );
            setOptionalError(
                error,
                pendingErr.empty() ? "Unable to save pending recording before starting a new one" : pendingErr
            );
            return false;
        }
        ports::logInfo("RecordingEngine: saved unnamed finished recording before starting a new one");
    }

    auto const caps = mBackend.capabilities();
    if (!caps.liveWorldSnapshot && !caps.packetCapture) {
        setOptionalError(error, "Packet capture is not supported by backend");
        return false;
    }
    if (caps.liveWorldSnapshot && !mBackend.isInWorld()) {
        setOptionalError(error, "Recording requires a local player in world");
        return false;
    }

    if (mState.load(std::memory_order_acquire) != State::Idle || mSaving.load(std::memory_order_acquire)) {
        setOptionalError(error, "Recording is already active");
        return false;
    }

    std::string const displayName     = formatTimestampName();
    std::string       worldName       = mBackend.currentWorldName();
    std::string const gameVersion     = core::format::PlaybackMeta::currentGameVersion();
    int const         protocolVersion = core::format::PlaybackMeta::currentProtocolVersion();

    std::size_t seededConfigs = 0;
    std::size_t seededFull    = 0;
    std::size_t seededSub     = 0;

    {
        std::lock_guard lock(mMutex);
        if (mState.load(std::memory_order_acquire) != State::Idle || mSaving.load(std::memory_order_acquire)) {
            setOptionalError(error, "Recording is already active");
            return false;
        }

        mArchiveWriter = std::make_unique<core::format::AsyncArchiveWriter>();
        if (auto const writerErr = mArchiveWriter->error()) {
            std::string const errText = *writerErr;
            mArchiveWriter->cancel();
            mArchiveWriter.reset();
            setOptionalError(error, errText);
            return false;
        }

        mMetadata                 = core::format::PlaybackMeta{};
        mMetadata.schemaVersion   = core::format::PlaybackMeta::SchemaVersion;
        mMetadata.replayUuid      = uuidReplayName();
        mMetadata.name            = displayName;
        mMetadata.worldName       = worldName.empty() ? displayName : std::move(worldName);
        mMetadata.totalTicks      = 0;
        mMetadata.gameVersion     = gameVersion;
        mMetadata.protocolVersion = protocolVersion;
        mMetadata.storageVersion  = 1;

        resetActiveRecordingStateLocked();
        mCurrentDisplayName = displayName;
        clearMemorySounds();
        clearModData();
        mLocalView.clear();
        mLocalView.configureRate(configuration::clampLocalPlayerUpdatesPerSecond(mBackend.localViewSampleRate()));

        mBackend.onRecordingStarted(mArchiveWriter->recordPath());
        mState.store(State::Recording, std::memory_order_release);

        if (!caps.liveWorldSnapshot) {
            ports::LivePose const livePose      = mBackend.readLivePose();
            auto const&           startGame     = mPassiveCache.startGameIdentity();
            auto const&           localIdentity = mPassiveCache.localPlayerIdentity();

            bool  hasInitialPose = false;
            float poseX          = 0.0f;
            float poseY          = 72.0f;
            float poseZ          = 0.0f;
            float poseYaw        = 0.0f;
            float posePitch      = 0.0f;
            float poseFov        = 70.0f;

            if (livePose.valid) {
                mLastValidPose = livePose;
                hasInitialPose = true;
                poseX          = livePose.x;
                poseY          = livePose.y;
                poseZ          = livePose.z;
                poseYaw        = livePose.yaw;
                posePitch      = livePose.pitch;
                poseFov        = livePose.fov > 1.0f ? livePose.fov : 70.0f;
            } else if (mLastValidPose.valid) {
                hasInitialPose = true;
                poseX          = mLastValidPose.x;
                poseY          = mLastValidPose.y;
                poseZ          = mLastValidPose.z;
                poseYaw        = mLastValidPose.yaw;
                posePitch      = mLastValidPose.pitch;
                poseFov        = mLastValidPose.fov > 1.0f ? mLastValidPose.fov : 70.0f;
            } else if (startGame.has_value() && std::isfinite(startGame->x) && std::isfinite(startGame->y)
                       && std::isfinite(startGame->z)) {
                poseX     = startGame->x;
                poseY     = startGame->y;
                poseZ     = startGame->z;
                poseYaw   = std::isfinite(startGame->yaw) ? startGame->yaw : 0.0f;
                posePitch = std::isfinite(startGame->pitch) ? startGame->pitch : 0.0f;
            }

            mLatestSnapshotContext                    = core::format::PlaybackSnapshotContext{};
            mLatestSnapshotContext.dimensionId        = 0;
            mLatestSnapshotContext.dimensionMinHeight = -64;
            mLatestSnapshotContext.dimensionMaxHeight = 320;
            mLatestSnapshotContext.dimensionName      = "Overworld";
            mLatestSnapshotContext.x                  = poseX;
            mLatestSnapshotContext.y                  = poseY;
            mLatestSnapshotContext.z                  = poseZ;
            mLatestSnapshotContext.yaw                = poseYaw;
            mLatestSnapshotContext.pitch              = posePitch;
            mLatestSnapshotContext.fov                = poseFov;
            mLatestSnapshotContext.hasView            = hasInitialPose;
            mLatestSnapshotContext.viewX              = poseX;
            mLatestSnapshotContext.viewY              = poseY;
            mLatestSnapshotContext.viewZ              = poseZ;
            mLatestSnapshotContext.viewYaw            = poseYaw;
            mLatestSnapshotContext.viewPitch          = posePitch;

            if (startGame.has_value()) {
                mLocalSourceUniqueId = startGame->entityUniqueId;
            } else if (localIdentity.has_value()) {
                mLocalSourceUniqueId = localIdentity->uniqueId;
            } else {
                mLocalSourceUniqueId.reset();
            }
            mLocalSourceUuid =
                localIdentity.has_value() ? std::optional<std::array<uint8_t, 16>>{localIdentity->uuid} : std::nullopt;

            core::protocol::MinimalAddPlayerSpec spec;
            spec.uuid = core::protocol::kSyntheticRecordedPlayerUuid;
            spec.name = (localIdentity.has_value() && !localIdentity->name.empty()) ? localIdentity->name : "Player";
            spec.runtimeId                       = core::protocol::kRecordedPlayerRuntimeId;
            spec.uniqueId                        = core::protocol::kRecordedPlayerUniqueId;
            spec.x                               = poseX;
            spec.y                               = poseY - core::camera::kPlayerEyeHeight;
            spec.z                               = poseZ;
            spec.pitch                           = posePitch;
            spec.yaw                             = poseYaw;
            spec.headYaw                         = poseYaw;
            spec.gameType                        = startGame.has_value() ? startGame->gameType : 0;
            spec.includePassengerOfBlockOptional = core::protocol::isGameVersionAtLeast(gameVersion, 60);
            mLocalPlayerSpec                     = spec;
            mPendingLocalPlayerPoseRefresh       = !livePose.valid;
            mLocalPlayerPayload                  = core::protocol::encodeMinimalAddPlayer(spec);

            PassiveWorldSnapshot const passiveSnap = mPassiveCache.collectSnapshot();
            seededConfigs                          = passiveSnap.configurationPackets.size();
            seededFull                             = passiveSnap.fullChunkCount;
            seededSub                              = passiveSnap.subChunkCount;

            if (!writePassiveSnapshotLocked()) {
                std::string const errText = mLastError.empty() ? "Failed to seed initial replay snapshot" : mLastError;
                setOptionalError(error, errText);
                return false;
            }
        }
    }

    if (caps.packetCapture) {
        applyPacketCaptureEnabled(true, true);
    }

    ports::logInfo(
        "RecordingEngine: started recording name={} live_world_snapshot={} seeded_configs={} seeded_full={} "
        "seeded_sub={}",
        displayName,
        caps.liveWorldSnapshot,
        seededConfigs,
        seededFull,
        seededSub
    );
    return true;
}

bool RecordingEngine::pause() {
    std::lock_guard opLock(mOpMutex);
    {
        std::lock_guard lock(mMutex);
        if (mState.load(std::memory_order_acquire) != State::Recording) {
            return false;
        }
        mState.store(State::Paused, std::memory_order_release);
    }
    if (!mBackend.capabilities().liveWorldSnapshot) {
        applyPacketCaptureEnabled(false, true);
    }
    return true;
}

bool RecordingEngine::resume() {
    std::lock_guard opLock(mOpMutex);
    {
        std::lock_guard lock(mMutex);
        if (mState.load(std::memory_order_acquire) != State::Paused) {
            return false;
        }
        mState.store(State::Recording, std::memory_order_release);
    }
    if (!mBackend.capabilities().liveWorldSnapshot) {
        applyPacketCaptureEnabled(true, true);
    }
    return true;
}

bool RecordingEngine::togglePause() {
    std::lock_guard opLock(mOpMutex);
    bool            nextPaused = false;
    {
        std::lock_guard lock(mMutex);
        auto const      current = mState.load(std::memory_order_acquire);
        if (current == State::Recording) {
            nextPaused = true;
            mState.store(State::Paused, std::memory_order_release);
        } else if (current == State::Paused) {
            nextPaused = false;
            mState.store(State::Recording, std::memory_order_release);
        } else {
            return false;
        }
    }
    if (!mBackend.capabilities().liveWorldSnapshot) {
        applyPacketCaptureEnabled(!nextPaused, true);
    }
    return true;
}

bool RecordingEngine::stopAndSave(std::filesystem::path* outSavedPath, std::string* error) {
    std::lock_guard opLock(mOpMutex);

    if (mHasPendingRecording.load(std::memory_order_acquire)) {
        std::string pendingErr;
        bool const  savedPending = savePendingRecordingImpl({}, outSavedPath, &pendingErr);
        if (!savedPending) {
            std::filesystem::path pendingPath;
            {
                std::lock_guard lock(mMutex);
                pendingPath = mPendingRecordPath;
                clearPendingStateLocked();
            }
            ports::logError(
                "RecordingEngine: unsaved replay data left at {}: {}",
                core::util::pathToUtf8(pendingPath),
                pendingErr
            );
        }
        if (mState.load(std::memory_order_acquire) == State::Idle) {
            if (!savedPending) {
                setOptionalError(error, pendingErr.empty() ? "Failed to save pending recording" : pendingErr);
            }
            return savedPending;
        }
    }

    if (!closeRecording(error)) {
        return false;
    }

    std::string displayName;
    {
        std::lock_guard lock(mMutex);
        displayName = mCurrentDisplayName;
    }

    auto const stagingDir = finishSaver(error);
    if (stagingDir.empty()) {
        return false;
    }

    std::string const baseName = displayName.empty() ? formatTimestampName() : displayName;
    return exportRecording(stagingDir, baseName, baseName, outSavedPath, error);
}

bool RecordingEngine::finishToPending(std::string* error) {
    std::lock_guard opLock(mOpMutex);

    if (mHasPendingRecording.load(std::memory_order_acquire)) {
        setOptionalError(error, "A pending recording is already waiting");
        return false;
    }

    if (!closeRecording(error)) {
        return false;
    }

    std::string displayName;
    {
        std::lock_guard lock(mMutex);
        displayName = mCurrentDisplayName;
    }

    auto stagingDir = finishSaver(error);
    if (stagingDir.empty()) {
        return false;
    }

    std::string const resolvedName = displayName.empty() ? formatTimestampName() : displayName;
    {
        std::lock_guard lock(mMutex);
        mPendingRecordPath    = std::move(stagingDir);
        mPendingRecordingName = resolvedName;
        mHasPendingRecording.store(true, std::memory_order_release);
    }

    ports::logInfo("RecordingEngine: staged pending recording name={}", resolvedName);
    return true;
}

void RecordingEngine::discard() {
    std::lock_guard opLock(mOpMutex);
    int             ticks = 0;
    {
        std::lock_guard lock(mMutex);
        auto const      state = mState.load(std::memory_order_acquire);
        if ((state != State::Recording && state != State::Paused) || mSaving.load(std::memory_order_acquire)) {
            return;
        }
        ticks = mRecordedTicks.load(std::memory_order_acquire);
        abortRecordingLocked();
    }
    restorePassiveCaptureState();
    ports::logInfo("RecordingEngine: discarded recording (ticks={})", ticks);
}

bool RecordingEngine::savePendingRecording(std::string_view name) {
    return savePendingRecording(name, nullptr, nullptr);
}

bool RecordingEngine::savePendingRecording(
    std::string_view       customName,
    std::filesystem::path* outSavedPath,
    std::string*           error
) {
    std::lock_guard opLock(mOpMutex);
    return savePendingRecordingImpl(customName, outSavedPath, error);
}

void RecordingEngine::discardPendingRecording() {
    std::lock_guard       opLock(mOpMutex);
    std::filesystem::path pendingPath;
    {
        std::lock_guard lock(mMutex);
        if (!mHasPendingRecording.load(std::memory_order_acquire) || mPendingRecordPath.empty()) {
            clearPendingStateLocked();
            return;
        }
        pendingPath = mPendingRecordPath;
        clearPendingStateLocked();
    }

    mBackend.onPendingRecordingDiscarded();

    std::error_code ec;
    std::filesystem::remove_all(pendingPath, ec);
    if (ec) {
        ports::logError(
            "RecordingEngine: failed to delete discarded pending recording {}: {}",
            core::util::pathToUtf8(pendingPath),
            ec.message()
        );
    } else {
        ports::logInfo("RecordingEngine: deleted discarded pending recording {}", core::util::pathToUtf8(pendingPath));
    }
}

void RecordingEngine::onWorldExited() {
    std::lock_guard opLock(mOpMutex);
    if (mHasPendingRecording.load(std::memory_order_acquire)) {
        std::string saveErr;
        if (!savePendingRecordingImpl({}, nullptr, &saveErr)) {
            std::filesystem::path pendingPath;
            {
                std::lock_guard lock(mMutex);
                pendingPath = mPendingRecordPath;
                clearPendingStateLocked();
            }
            ports::logError(
                "RecordingEngine: failed to auto-save pending recording on world exit (kept at {}): {}",
                core::util::pathToUtf8(pendingPath),
                saveErr
            );
        }
    }

    if (isRecording()) {
        std::string stopErr;
        if (closeRecording(&stopErr)) {
            std::string displayName;
            {
                std::lock_guard lock(mMutex);
                displayName = mCurrentDisplayName;
            }
            auto const stagingDir = finishSaver(&stopErr);
            if (!stagingDir.empty()) {
                std::string const baseName = displayName.empty() ? formatTimestampName() : displayName;
                (void)exportRecording(stagingDir, baseName, baseName, nullptr, &stopErr);
            }
        }
    }

    {
        std::lock_guard lock(mMutex);
        mPassiveCache.clear();
        mLastValidPose = {};
        mPassiveCacheNonEmpty.store(false, std::memory_order_release);
    }
    restorePassiveCaptureState();
}

void RecordingEngine::waitForExport() {
    if (mExportThread.joinable()) {
        mExportThread.join();
    }
}

void RecordingEngine::releaseWorkerPool() { mBackend.releaseWorkerPool(); }

void RecordingEngine::notifyDimensionTransitionPending(int32_t targetDimensionId) {
    mDimensionTransitionTargetId.store(targetDimensionId, std::memory_order_release);
    mDimensionTransitionPending.store(true, std::memory_order_release);
}

void RecordingEngine::onObservedPacket(uint16_t packetId, std::string payload) {
    auto const state = mState.load(std::memory_order_acquire);
    if (state == State::Idle) {
        if (mSuppressPassiveCapture.load(std::memory_order_acquire) || mBackend.capabilities().liveWorldSnapshot) {
            return;
        }

        bool const isFullChunk  = (packetId == core::protocol::PacketIds::FullChunkData);
        bool const isSubChunk   = (packetId == core::protocol::PacketIds::SubChunkPacket);
        bool const isSetTime    = (packetId == core::protocol::PacketIds::SetTime);
        bool const isPlayerList = (packetId == core::protocol::PacketIds::PlayerList);
        bool const isPlayerSkin = (packetId == core::protocol::PacketIds::PlayerSkin);
        auto const semantics    = packet::describePacketLifecycle(packetId);
        bool const isConfig     = semantics.isConfiguration();
        if (!isFullChunk && !isSubChunk && !isSetTime && !isPlayerList && !isPlayerSkin && !isConfig) {
            return;
        }

        std::lock_guard lock(mMutex);
        if (mState.load(std::memory_order_acquire) != State::Idle || mSaving.load(std::memory_order_acquire)
            || mSuppressPassiveCapture.load(std::memory_order_acquire)) {
            return;
        }
        mPassiveCache.observePacket(packetId, std::move(payload));
        mPassiveCacheNonEmpty.store(!mPassiveCache.empty(), std::memory_order_release);
        return;
    }

    if (state == State::Paused) {
        return;
    }

    if (mBackend.capabilities().liveWorldSnapshot) {
        if (packetId == core::protocol::PacketIds::ChangeDimension) {
            if (auto const targetDim = mBackend.extractPacketDimension(packetId, payload)) {
                notifyDimensionTransitionPending(*targetDim);
            }
        }
        std::lock_guard lock(mMutex);
        auto const      cur = mState.load(std::memory_order_acquire);
        if (cur != State::Recording && cur != State::Closing) {
            return;
        }
        mPendingObservedPackets.push_back(core::format::SerializedPacket{packetId, std::move(payload)});
        return;
    }

    auto const semantics = packet::describePacketLifecycle(packetId);
    if (semantics.lifecycle == packet::PacketLifecycle::Ignore) {
        return;
    }

    std::lock_guard lock(mMutex);
    auto const      cur = mState.load(std::memory_order_acquire);
    if ((cur != State::Recording && cur != State::Closing) || !mArchiveWriter) {
        return;
    }

    if (semantics.isConfiguration()) {
        mPassiveCache.observePacket(packetId, payload);
        mPassiveCacheNonEmpty.store(!mPassiveCache.empty(), std::memory_order_release);
        if (mHasOpenChunk.load(std::memory_order_acquire)
            && semantics.lifecycle != packet::PacketLifecycle::PreWorldHandshake) {
            std::vector<core::format::SerializedPacket> single;
            single.push_back(core::format::SerializedPacket{packetId, std::move(payload)});
            if (mArchiveWriter->writeGamePackets(std::move(single))) {
                mRecordedPacketCount.fetch_add(1, std::memory_order_relaxed);
                ++mRecordedGamePacketCounts[static_cast<int32_t>(packetId)];
            }
        }
        return;
    }

    if (packetId == core::protocol::PacketIds::FullChunkData || packetId == core::protocol::PacketIds::SubChunkPacket) {
        mPassiveCache.observePacket(packetId, payload);
        mPassiveCacheNonEmpty.store(!mPassiveCache.empty(), std::memory_order_release);
        if (mHasOpenChunk.load(std::memory_order_acquire)) {
            std::vector<core::format::SerializedPacket> single;
            single.push_back(core::format::SerializedPacket{packetId, std::move(payload)});
            if (mArchiveWriter->writeGamePackets(std::move(single))) {
                mRecordedPacketCount.fetch_add(1, std::memory_order_relaxed);
                ++mRecordedGamePacketCounts[static_cast<int32_t>(packetId)];
            }
        }
        return;
    }

    if (packetId == core::protocol::PacketIds::SetTime || packetId == core::protocol::PacketIds::PlayerList
        || packetId == core::protocol::PacketIds::PlayerSkin) {
        mPassiveCache.observePacket(packetId, payload);
        mPassiveCacheNonEmpty.store(!mPassiveCache.empty(), std::memory_order_release);
    }

    if (packetId == core::protocol::PacketIds::PlayerList) {
        if (auto remapped = core::protocol::remapPlayerListFirstEntry(
                payload,
                mLocalSourceUniqueId,
                mLocalSourceUuid,
                core::protocol::kRecordedPlayerUniqueId,
                core::protocol::kSyntheticRecordedPlayerUuid
            )) {
            payload = std::move(*remapped);
        }
    }

    if (mHasOpenChunk.load(std::memory_order_acquire)) {
        std::vector<core::format::SerializedPacket> single;
        single.push_back(core::format::SerializedPacket{packetId, std::move(payload)});
        if (mArchiveWriter->writeGamePackets(std::move(single))) {
            mRecordedPacketCount.fetch_add(1, std::memory_order_relaxed);
            ++mRecordedGamePacketCounts[static_cast<int32_t>(packetId)];
        }
    }
}

void RecordingEngine::onGameTick(int tickDelta, uint32_t packetsThisTick) {
    (void)packetsThisTick;
    if (mState.load(std::memory_order_acquire) != State::Recording) {
        return;
    }

    if (mBackend.capabilities().liveWorldSnapshot) {
        endTick(false);
        return;
    }

    std::lock_guard lock(mMutex);
    if (mState.load(std::memory_order_acquire) != State::Recording || !mArchiveWriter) {
        return;
    }
    onPassiveTickLocked(tickDelta);
}

void RecordingEngine::endTick(bool close) {
    auto const state = mState.load(std::memory_order_acquire);
    if (state != State::Recording && state != State::Closing) {
        return;
    }

    std::lock_guard lock(mMutex);
    auto const      lockedState = mState.load(std::memory_order_acquire);
    if (lockedState != State::Recording && lockedState != State::Closing) {
        return;
    }

    if (mBackend.capabilities().liveWorldSnapshot) {
        endTickLocked(close);
    } else {
        if (!close) {
            onPassiveTickLocked(1);
        } else {
            (void)finishCurrentChunkLocked(true);
        }
    }
}

void RecordingEngine::syncPassiveCapture(bool inWorld, bool replayActive) {
    if (replayActive && (isRecording() || hasPendingRecording())) {
        onWorldExited();
    }

    mSuppressPassiveCapture.store(replayActive, std::memory_order_release);

    bool const captureReady = mBackend.capabilities().packetCapture;
    bool const recordingNow = isRecording();
    bool const pausedNow    = isPaused();
    bool const wantCapture  = !replayActive && captureReady && !pausedNow && (inWorld || recordingNow);
    bool const shouldClearPassiveCache =
        (replayActive && mPassiveCacheNonEmpty.load(std::memory_order_acquire))
        || (!replayActive && !recordingNow && !inWorld && mPassiveCacheNonEmpty.load(std::memory_order_acquire));

    if (shouldClearPassiveCache) {
        std::lock_guard lock(mMutex);
        mPassiveCache.clear();
        mLastValidPose = {};
        mPassiveCacheNonEmpty.store(false, std::memory_order_release);
    }

    applyPacketCaptureEnabled(wantCapture);
}

void RecordingEngine::recordMemorySound(
    std::string_view soundName,
    char const*      data,
    size_t           dataSize,
    bool             is3D,
    float            minDistance,
    float            maxDistance,
    float            volume,
    float            pitch,
    bool             useLegacyMaxDistance,
    bool             isTTS
) {
    if (mState.load(std::memory_order_acquire) != State::Recording) {
        return;
    }
    mMemorySounds
        .record(soundName, data, dataSize, is3D, minDistance, maxDistance, volume, pitch, useLegacyMaxDistance, isTTS);
}

bool RecordingEngine::recordModData(
    std::string_view         name,
    uint32_t                 kind,
    uint32_t                 version,
    int64_t                  actorRuntimeId,
    std::span<uint8_t const> payload
) {
    if (mState.load(std::memory_order_acquire) != State::Recording) {
        return false;
    }
    int64_t const localRuntimeId = (actorRuntimeId != 0) ? mBackend.currentLocalPlayerRuntimeId() : 0;
    return mModData.record(name, kind, version, actorRuntimeId, localRuntimeId, payload);
}

void RecordingEngine::recordLocalViewFrame(float alpha) {
    if (mLocalView.sampleRate() <= 20 || mState.load(std::memory_order_acquire) != State::Recording) {
        mLocalView.discardFrames();
        return;
    }

    auto const rotation = mBackend.readLocalViewRotation();
    if (!rotation.valid) {
        mLocalView.discardFrames();
        return;
    }
    mLocalView.recordFrame(alpha, rotation.pitch, rotation.yaw);
}

bool RecordingEngine::isReplayMode() const { return mBackend.isReplayMode(); }

bool RecordingEngine::isActive() const noexcept { return isRecording(); }

bool RecordingEngine::isRecording() const noexcept {
    auto const state = mState.load(std::memory_order_acquire);
    return state == State::Recording || state == State::Paused;
}

bool RecordingEngine::isPaused() const noexcept { return mState.load(std::memory_order_acquire) == State::Paused; }

bool RecordingEngine::isThumbnailPending() const noexcept {
    if (mState.load(std::memory_order_acquire) != State::Recording) {
        return false;
    }
    if (!mBackend.hasThumbnailProvider() && !mHasThumbnailCallback.load(std::memory_order_acquire)) {
        return false;
    }
    return !mThumbnailCaptureRequested.load(std::memory_order_acquire)
        || mRecordedTicks.load(std::memory_order_acquire)
               < mThumbnailRequestTick.load(std::memory_order_acquire) + THUMBNAIL_SETTLE_TICKS;
}

bool RecordingEngine::hasPendingRecording() const noexcept {
    return mHasPendingRecording.load(std::memory_order_acquire);
}

std::string RecordingEngine::pendingRecordingName() const {
    std::lock_guard lock(mMutex);
    return mPendingRecordingName;
}

int RecordingEngine::recordedTicks() const noexcept { return mRecordedTicks.load(std::memory_order_acquire); }

int64_t RecordingEngine::getCurrentTick() const noexcept {
    return static_cast<int64_t>(mRecordedTicks.load(std::memory_order_acquire));
}

uint64_t RecordingEngine::recordedPacketCount() const noexcept {
    return mRecordedPacketCount.load(std::memory_order_acquire);
}

std::filesystem::path RecordingEngine::lastSavedPath() const {
    std::lock_guard lock(mMutex);
    return mLastSavedPath;
}

bool RecordingEngine::closeRecording(std::string* error) {
    bool const liveSnapshotMode = mBackend.capabilities().liveWorldSnapshot;
    {
        std::lock_guard lock(mMutex);
        State           expected = mState.load(std::memory_order_acquire);
        if (expected == State::Idle || expected == State::Closing) {
            setOptionalError(error, "No active recording");
            return false;
        }
        mState.store(State::Closing, std::memory_order_release);

        if (liveSnapshotMode) {
            endTickLocked(true);
            if (mRotationInProgress) {
                mBackend.discardRotationSnapshot();
                mRotationInProgress = false;
            }
            if (mState.load(std::memory_order_acquire) != State::Closing) {
                setOptionalError(error, mLastError.empty() ? "Recording failed while closing" : mLastError);
                return false;
            }
            if (mNeedsInitialSnapshot.load(std::memory_order_acquire)
                && !(mPendingDimensionSnapshot && !mMetadata.chunks.empty())) {
                std::string const reason =
                    mSnapshotFailure.empty()
                        ? std::string("Recording stopped before the initial replay snapshot was ready")
                        : "Recording stopped without an initial replay snapshot: " + mSnapshotFailure;
                failRecordingLocked(reason);
                setOptionalError(error, reason);
                return false;
            }
        } else {
            if (!finishCurrentChunkLocked(true)) {
                setOptionalError(error, mLastError.empty() ? "Failed to finish replay chunk" : mLastError);
                return false;
            }
        }

        logRecordedGamePacketSummaryLocked();
        ports::logDebug(
            "RecordingEngine: local view samples rate={} ticks={}/{} samples={}",
            mLocalView.sampleRate(),
            mLocalView.recordedTicks(),
            mRecordedTicks.load(std::memory_order_relaxed),
            mLocalView.recordedSamples()
        );
    }

    if (liveSnapshotMode && mBackend.capabilities().packetCapture) {
        applyPacketCaptureEnabled(false);
    }
    return true;
}

std::filesystem::path RecordingEngine::finishSaver(std::string* error) {
    std::unique_ptr<core::format::AsyncArchiveWriter> writer;
    ThumbnailPngCaptureFn                             thumbnailFn;
    bool                                              thumbnailRequested = false;

    {
        std::lock_guard lock(mMutex);
        if (!mArchiveWriter) {
            mState.store(State::Idle, std::memory_order_release);
            setOptionalError(error, "Replay saver is not initialized");
            return {};
        }
        mSaving.store(true, std::memory_order_release);
        writer             = std::move(mArchiveWriter);
        thumbnailFn        = mThumbnailCaptureFn;
        thumbnailRequested = mThumbnailCaptureRequested.load(std::memory_order_acquire);
    }

    auto                       replayPath = writer->finish();
    std::optional<std::string> saverError = writer->error();
    writer.reset();

    clearMemorySounds();
    clearModData();

    {
        std::lock_guard lock(mMutex);
        mState.store(State::Idle, std::memory_order_release);
        mSaving.store(false, std::memory_order_release);
    }

    mBackend.onRecordingStopped();
    restorePassiveCaptureState();

    if (saverError.has_value() || replayPath.empty()) {
        mBackend.onPendingRecordingDiscarded();
        std::string const errText = saverError.value_or("The replay saver did not return a staging path");
        ports::logError("RecordingEngine: failed to finish staging archive: {}", errText);
        setOptionalError(error, errText);
        return {};
    }

    bool const liveMode = mBackend.capabilities().liveWorldSnapshot;
    if (!liveMode || thumbnailRequested) {
        std::filesystem::path const iconPath   = replayPath / "icon.png";
        bool                        savedThumb = false;
        if (mBackend.hasThumbnailProvider()) {
            savedThumb = mBackend.saveCapturedThumbnailPng(iconPath);
        } else if (thumbnailFn) {
            savedThumb = writePngBytesToFile(iconPath, thumbnailFn());
        }
        if (!savedThumb && thumbnailRequested) {
            ports::logWarn(
                "RecordingEngine: unable to save replay thumbnail for {}",
                core::util::pathToUtf8(replayPath)
            );
        }
    }

    return replayPath;
}

bool RecordingEngine::exportRecording(
    std::filesystem::path const& stagingDir,
    std::string const&           fileBaseName,
    std::string_view             metaName,
    std::filesystem::path*       outSavedPath,
    std::string*                 error
) {
    std::filesystem::path replayDir;
    {
        std::lock_guard lock(mMutex);
        replayDir = mReplaysDirOverride;
    }
    if (replayDir.empty()) {
        replayDir = utils::PathUtils::getReplaysDir();
    }

    std::error_code ec;
    std::filesystem::create_directories(replayDir, ec);
    if (ec) {
        std::string const errText = "Error while trying to create replay folder: " + ec.message();
        ports::logError("RecordingEngine: {}", errText);
        setOptionalError(error, errText);
        return false;
    }

    waitForExport();

    std::filesystem::path const   outputPath = resolveUniqueReplayPath(replayDir, fileBaseName);
    ports::RecordingPackExportJob packJob    = mBackend.takePackExportJob();

    bool const asyncExport = mBackend.capabilities().supportsAsyncExport && outSavedPath == nullptr && error == nullptr;
    if (asyncExport) {
        {
            std::lock_guard lock(mMutex);
            mLastSavedPath = outputPath;
        }
        mExportThread = std::thread([stagingDir,
                                     outputPath,
                                     name    = std::string(metaName),
                                     packJob = std::move(packJob)]() mutable {
            auto const startedAt = std::chrono::steady_clock::now();
            try {
                if (packJob.finalizeStagedPacks) {
                    packJob.finalizeStagedPacks(stagingDir);
                }
                if (!ReplayArchiveExporter::exportReplay(stagingDir, outputPath, name, packJob.writeResourcePacks)) {
                    ports::logError("RecordingEngine: failed to export replay {}", core::util::pathToUtf8(outputPath));
                    return;
                }
                ports::logInfo(
                    "Exported replay {} in {:.1f} ms",
                    core::util::pathToUtf8(outputPath.filename()),
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - startedAt).count()
                );
            } catch (std::exception const& exception) {
                ports::logError(
                    "RecordingEngine: failed to export replay {}: {}",
                    core::util::pathToUtf8(outputPath),
                    exception.what()
                );
            } catch (...) {
                ports::logError(
                    "RecordingEngine: failed to export replay {}: unknown error",
                    core::util::pathToUtf8(outputPath)
                );
            }
        });
        return true;
    }

    auto const startedAt = std::chrono::steady_clock::now();
    try {
        if (packJob.finalizeStagedPacks) {
            packJob.finalizeStagedPacks(stagingDir);
        }
        if (!ReplayArchiveExporter::exportReplay(stagingDir, outputPath, metaName, packJob.writeResourcePacks)) {
            setOptionalError(error, "Failed to export .playback archive");
            return false;
        }
    } catch (std::exception const& exception) {
        setOptionalError(error, exception.what());
        return false;
    } catch (...) {
        setOptionalError(error, "Unknown error while exporting .playback archive");
        return false;
    }

    {
        std::lock_guard lock(mMutex);
        mLastSavedPath = outputPath;
    }
    if (outSavedPath != nullptr) {
        *outSavedPath = outputPath;
    }

    ports::logInfo(
        "Exported replay {} in {:.1f} ms",
        core::util::pathToUtf8(outputPath.filename()),
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - startedAt).count()
    );
    return true;
}

bool RecordingEngine::savePendingRecordingImpl(
    std::string_view       customName,
    std::filesystem::path* outSavedPath,
    std::string*           error
) {
    std::filesystem::path pendingPath;
    std::string           defaultName;
    {
        std::lock_guard lock(mMutex);
        if (!mHasPendingRecording.load(std::memory_order_acquire) || mPendingRecordPath.empty()) {
            setOptionalError(error, "No pending recording");
            return false;
        }
        pendingPath = mPendingRecordPath;
        defaultName = mPendingRecordingName;
    }

    std::string const trimmed = trimReplayName(customName);
    std::string const baseName =
        trimmed.empty() ? (defaultName.empty() ? formatTimestampName() : defaultName) : trimmed;

    if (!exportRecording(pendingPath, baseName, trimmed, outSavedPath, error)) {
        ports::logError("RecordingEngine: failed to save finished recording");
        return false;
    }

    {
        std::lock_guard lock(mMutex);
        clearPendingStateLocked();
    }
    return true;
}

void RecordingEngine::endTickLocked(bool close) {
    if (mArchiveWriter) {
        if (auto const writerErr = mArchiveWriter->error()) {
            failRecordingLocked("Replay saver failed: " + *writerErr);
            return;
        }
    }

    if (close && !mHasOpenChunk.load(std::memory_order_acquire) && mPendingDimensionSnapshot
        && !mMetadata.chunks.empty()) {
        return;
    }

    bool                          dimensionChanged = false;
    ports::RecordingDimensionInfo currentDim{};
    if (mRecordingDimension.has_value()) {
        currentDim = mBackend.currentDimension();
        if (!currentDim.valid) {
            discardLocalViewFrames();
            if (!close && mDimensionTransitionPending.load(std::memory_order_acquire)) {
                if (mHasOpenChunk.load(std::memory_order_acquire)
                    && (!flushBackendDeltaLocked(true) || !flushMemorySoundsLocked() || !flushModDataLocked()
                        || !writeTickBoundaryLocked())) {
                    return;
                }
                return;
            }
            if (close && mHasOpenChunk.load(std::memory_order_acquire)) {
                if (!flushBackendDeltaLocked(true) || !flushMemorySoundsLocked() || !flushModDataLocked()
                    || !writeTickBoundaryLocked() || !finishCurrentChunkLocked(true)) {
                    return;
                }
                return;
            }
            if (!close && mPendingDimensionSnapshot) {
                return;
            }
            failRecordingLocked("The local player is unavailable while recording");
            return;
        }
        dimensionChanged = (currentDim.dimensionId != *mRecordingDimension);
    }

    if (dimensionChanged || (close && !mNeedsInitialSnapshot.load(std::memory_order_acquire))) {
        if (mRotationInProgress) {
            mBackend.discardRotationSnapshot();
            mRotationInProgress = false;
        }
    }

    if (dimensionChanged) {
        int32_t const currentDimensionId = currentDim.dimensionId;
        int32_t const previousDimension  = *mRecordingDimension;

        mBackend.partitionDimensionTransition(
            previousDimension,
            currentDimensionId,
            mHasOpenChunk.load(std::memory_order_acquire)
        );

        std::vector<core::format::SerializedPacket> newObservedPackets;
        if (!mPendingObservedPackets.empty()) {
            std::vector<core::format::SerializedPacket> oldObservedPackets;
            oldObservedPackets.reserve(mPendingObservedPackets.size());
            bool seenTargetChangeDimension = false;
            for (auto& pending : mPendingObservedPackets) {
                bool belongsToNewDimension = seenTargetChangeDimension;
                if (!seenTargetChangeDimension && pending.packetId == core::protocol::PacketIds::ChangeDimension) {
                    if (auto const dim = mBackend.extractPacketDimension(pending.packetId, pending.payload);
                        dim.has_value() && *dim == currentDimensionId) {
                        seenTargetChangeDimension = true;
                        belongsToNewDimension     = true;
                    }
                } else if (!belongsToNewDimension
                           && (pending.packetId == core::protocol::PacketIds::FullChunkData
                               || pending.packetId == core::protocol::PacketIds::SubChunkPacket)) {
                    if (auto const dim = mBackend.extractPacketDimension(pending.packetId, pending.payload);
                        dim.has_value() && *dim == currentDimensionId) {
                        belongsToNewDimension = true;
                    }
                }
                if (belongsToNewDimension) {
                    newObservedPackets.push_back(std::move(pending));
                } else {
                    oldObservedPackets.push_back(std::move(pending));
                }
            }
            mPendingObservedPackets = std::move(oldObservedPackets);
        }

        if (mHasOpenChunk.load(std::memory_order_acquire)) {
            discardLocalViewFrames();
            if (!flushBackendDeltaLocked(true) || !flushMemorySoundsLocked() || !flushModDataLocked()
                || !writeTickBoundaryLocked() || !finishCurrentChunkLocked(close)) {
                return;
            }
        } else {
            discardLocalViewFrames();
            mPendingObservedPackets.clear();
            (void)mMemorySounds.takePending();
            (void)mModData.takePendingBatch();
        }

        if (close) {
            return;
        }

        mBackend.commitDimensionTransition(currentDimensionId);
        mBackend.onDimensionChanged(previousDimension, currentDimensionId);

        if (!newObservedPackets.empty()) {
            newObservedPackets.insert(
                newObservedPackets.end(),
                std::make_move_iterator(mPendingObservedPackets.begin()),
                std::make_move_iterator(mPendingObservedPackets.end())
            );
            mPendingObservedPackets = std::move(newObservedPackets);
        }

        mRecordingDimension = currentDimensionId;
        mNeedsInitialSnapshot.store(true, std::memory_order_release);
        mPendingDimensionSnapshot = true;

        bool const reachedRequestedDimension =
            !mDimensionTransitionPending.load(std::memory_order_acquire)
            || currentDimensionId == mDimensionTransitionTargetId.load(std::memory_order_acquire);
        if (reachedRequestedDimension) {
            mDimensionTransitionPending.store(false, std::memory_order_release);
            mDimensionTransitionTargetId.store(0, std::memory_order_release);
        }
        return;
    }

    bool const rotationDue = !close && !mNeedsInitialSnapshot.load(std::memory_order_acquire)
                          && mHasOpenChunk.load(std::memory_order_acquire)
                          && (mTicksInCurrentChunk + 1 >= mChunkDurationTicks.load(std::memory_order_acquire));

    if (rotationDue && !mRotationInProgress) {
        std::string launchErr;
        if (mBackend.beginRotationSnapshot(&launchErr)) {
            mRotationInProgress = true;
        } else if (!launchErr.empty()) {
            ports::logError("RecordingEngine: replay snapshot launch failed: {}", launchErr);
            failRecordingLocked(launchErr);
            return;
        }
    } else if (rotationDue && mRotationInProgress) {
        ports::RecordingSnapshotBundle rotationBundle;
        std::string                    stepErr;
        auto const                     status = mBackend.stepRotationSnapshot(rotationBundle, false, &stepErr);
        if (status == ports::RecordingSnapshotStatus::Failed) {
            mRotationInProgress = false;
            std::string const reason =
                stepErr.empty() ? "Unable to prepare the replay chunk snapshot" : std::move(stepErr);
            ports::logError("RecordingEngine: replay snapshot capture failed: {}", reason);
            failRecordingLocked(reason);
            return;
        }
        if (status == ports::RecordingSnapshotStatus::Ready) {
            mRotationInProgress = false;
            if (!flushBackendDeltaLocked(false) || !flushMemorySoundsLocked() || !flushModDataLocked()
                || !writeLocalViewSamplesLocked() || !writeTickBoundaryLocked() || !finishCurrentChunkLocked(false)
                || !writeSnapshotBundleLocked(rotationBundle)) {
                return;
            }
            commitChunkSnapshotLocked(rotationBundle.dimensionId);
            return;
        }
    }

    if (!writeInitialSnapshotIfNeededLocked() || !flushBackendDeltaLocked(false) || !flushMemorySoundsLocked()
        || !flushModDataLocked() || !writeLocalViewSamplesLocked() || !writeTickBoundaryLocked()) {
        return;
    }

    if (close && !finishCurrentChunkLocked(true)) {
        return;
    }
}

void RecordingEngine::onPassiveTickLocked(int tickDelta) {
    if (!mArchiveWriter || !mHasOpenChunk.load(std::memory_order_acquire)) {
        return;
    }

    if (auto const writerErr = mArchiveWriter->error()) {
        failRecordingLocked("Replay saver failed: " + *writerErr);
        return;
    }

    ports::LivePose const pose = mBackend.readLivePose();
    if (pose.valid) {
        mLastValidPose                   = pose;
        float const fov                  = pose.fov > 1.0f ? pose.fov : 70.0f;
        mLatestSnapshotContext.x         = pose.x;
        mLatestSnapshotContext.y         = pose.y;
        mLatestSnapshotContext.z         = pose.z;
        mLatestSnapshotContext.yaw       = pose.yaw;
        mLatestSnapshotContext.pitch     = pose.pitch;
        mLatestSnapshotContext.fov       = fov;
        mLatestSnapshotContext.hasView   = true;
        mLatestSnapshotContext.viewX     = pose.x;
        mLatestSnapshotContext.viewY     = pose.y;
        mLatestSnapshotContext.viewZ     = pose.z;
        mLatestSnapshotContext.viewYaw   = pose.yaw;
        mLatestSnapshotContext.viewPitch = pose.pitch;

        if (mPendingLocalPlayerPoseRefresh) {
            mLocalPlayerSpec.x             = pose.x;
            mLocalPlayerSpec.y             = pose.y - core::camera::kPlayerEyeHeight;
            mLocalPlayerSpec.z             = pose.z;
            mLocalPlayerSpec.pitch         = pose.pitch;
            mLocalPlayerSpec.yaw           = pose.yaw;
            mLocalPlayerSpec.headYaw       = pose.yaw;
            mPendingLocalPlayerPoseRefresh = false;
            mLocalPlayerPayload            = core::protocol::encodeMinimalAddPlayer(mLocalPlayerSpec);
        }

        core::format::EntityMoveSample const sample{
            .actorUniqueId = core::protocol::kRecordedPlayerUniqueId,
            .x             = pose.x,
            .y             = pose.y,
            .z             = pose.z,
            .pitch         = pose.pitch,
            .yaw           = pose.yaw,
            .headYaw       = pose.yaw,
            .bodyYaw       = pose.yaw,
            .onGround      = true,
            .isPlayer      = true,
        };

        auto moves = mEntityMovements.filterChanged(std::span{&sample, 1});
        if (!moves.empty() || mTicksSinceLastRecordedMove >= 20) {
            if (moves.empty()) {
                moves.push_back(sample);
            }
            if (!mArchiveWriter->submit([moves = std::move(moves)](core::format::PlaybackChunkWriter& writer) {
                    writer.writeMoveEntities(moves);
                })) {
                failRecordingLocked(mArchiveWriter->error().value_or("Unable to queue passive entity movement"));
                return;
            }
            mTicksSinceLastRecordedMove = 0;
        } else {
            ++mTicksSinceLastRecordedMove;
        }

        EmittedCameraState const nextCam{
            .offsetX   = 0.0f,
            .offsetY   = 0.0f,
            .offsetZ   = 0.0f,
            .fov       = fov,
            .viewX     = pose.x,
            .viewY     = pose.y,
            .viewZ     = pose.z,
            .viewYaw   = pose.yaw,
            .viewPitch = pose.pitch,
        };
        if (!mHasEmittedCameraInChunk || mLastEmittedCamera != nextCam) {
            if (!mArchiveWriter->submit([nextCam](core::format::PlaybackChunkWriter& writer) {
                    writer.writeLocalCameraOffset(
                        nextCam.offsetX,
                        nextCam.offsetY,
                        nextCam.offsetZ,
                        nextCam.fov,
                        true,
                        nextCam.viewX,
                        nextCam.viewY,
                        nextCam.viewZ,
                        nextCam.viewYaw,
                        nextCam.viewPitch
                    );
                })) {
                failRecordingLocked(mArchiveWriter->error().value_or("Unable to queue passive camera offset"));
                return;
            }
            mLastEmittedCamera       = nextCam;
            mHasEmittedCameraInChunk = true;
        }
    }

    if (!flushMemorySoundsLocked() || !flushModDataLocked() || !writeLocalViewSamplesLocked()) {
        return;
    }

    int const clampedDelta = std::clamp(tickDelta, 1, 20);
    for (int i = 0; i < clampedDelta; ++i) {
        if (!writeTickBoundaryLocked()) {
            return;
        }
        if (mTicksInCurrentChunk >= mChunkDurationTicks.load(std::memory_order_acquire)) {
            if (!finishCurrentChunkLocked(false) || !writePassiveSnapshotLocked()) {
                return;
            }
        }
    }
}

bool RecordingEngine::writeInitialSnapshotIfNeededLocked() {
    if (!mNeedsInitialSnapshot.load(std::memory_order_acquire)) {
        return true;
    }

    bool const                     finishNow = (mState.load(std::memory_order_acquire) == State::Closing);
    ports::RecordingSnapshotBundle bundle;
    std::string                    stepErr;
    auto const status = mBackend.stepInitialSnapshot(bundle, finishNow, mPendingDimensionSnapshot, &stepErr);

    if (status == ports::RecordingSnapshotStatus::NotReady || status == ports::RecordingSnapshotStatus::Pending) {
        if (!stepErr.empty()) {
            mSnapshotFailure = std::move(stepErr);
        }
        return false;
    }

    if (status == ports::RecordingSnapshotStatus::Failed) {
        mSnapshotFailure = std::move(stepErr);
        std::string const reason =
            mSnapshotFailure.empty() ? "Unable to prepare the initial replay chunk snapshot" : mSnapshotFailure;
        ports::logError("RecordingEngine: initial snapshot capture failed: {}", reason);
        failRecordingLocked(reason);
        return false;
    }

    if (mPendingDimensionSnapshot) {
        mCurrentChunkForcePlaySnapshot = true;
        mPendingDimensionSnapshot      = false;
    }

    if (!writeSnapshotBundleLocked(bundle)) {
        return false;
    }
    commitChunkSnapshotLocked(bundle.dimensionId);
    return true;
}

bool RecordingEngine::writeSnapshotBundleLocked(ports::RecordingSnapshotBundle& bundle) {
    if (!mArchiveWriter) {
        failRecordingLocked("Replay saver is not initialized while writing a snapshot");
        return false;
    }

    core::format::PlaybackSnapshotContext context = bundle.context;
    context.cameraOffsetX                         = finiteOrZero(context.cameraOffsetX);
    context.cameraOffsetY                         = finiteOrZero(context.cameraOffsetY);
    context.cameraOffsetZ                         = finiteOrZero(context.cameraOffsetZ);
    context.fov                                   = finiteOrZero(context.fov);
    context.viewX                                 = finiteOrZero(context.viewX);
    context.viewY                                 = finiteOrZero(context.viewY);
    context.viewZ                                 = finiteOrZero(context.viewZ);
    context.viewYaw                               = finiteOrZero(context.viewYaw);
    context.viewPitch                             = finiteOrZero(context.viewPitch);

    if (!mArchiveWriter->submit([context](core::format::PlaybackChunkWriter& writer) {
            writer.startSnapshot();
            writer.writeSnapshotContext(context);
        })) {
        failRecordingLocked(mArchiveWriter->error().value_or("Unable to queue the replay snapshot context"));
        return false;
    }

    if (!bundle.configurationPackets.empty()) {
        mBackend.onSnapshotConfigurationPackets(bundle.configurationPackets);
        if (!mArchiveWriter->writeConfigurationPackets(std::move(bundle.configurationPackets))) {
            failRecordingLocked(
                mArchiveWriter->error().value_or("Unable to queue replay snapshot configuration packets")
            );
            return false;
        }
        bundle.configurationPackets.clear();
    }

    std::string createPlayerPayload;
    if (bundle.localPlayerPayload.has_value() && !bundle.localPlayerPayload->empty()) {
        createPlayerPayload = std::move(*bundle.localPlayerPayload);
    } else if (!mLocalPlayerPayload.empty()) {
        createPlayerPayload = mLocalPlayerPayload;
    } else {
        failRecordingLocked("Recorded local player snapshot data is unavailable");
        return false;
    }

    if (!mArchiveWriter->submit([payload = std::move(createPlayerPayload)](core::format::PlaybackChunkWriter& writer) {
            writer.writeCreateLocalPlayer(payload);
        })) {
        failRecordingLocked(mArchiveWriter->error().value_or("Unable to queue the recorded local player snapshot"));
        return false;
    }

    if (!bundle.persistentChunks.empty()) {
        bool const queued = mArchiveWriter->writePersistentChunks(std::move(bundle.persistentChunks));
        bundle.persistentChunks.clear();
        if (!queued) {
            failRecordingLocked(mArchiveWriter->error().value_or("Unable to queue replay snapshot persistent chunks"));
            return false;
        }
    }

    std::vector<core::format::SerializedPacket> gamePackets;
    gamePackets.reserve(bundle.levelChunkPackets.size() + bundle.subChunkPackets.size() + bundle.entityPackets.size());
    auto appendPackets = [&gamePackets](std::vector<core::format::SerializedPacket>& src) {
        for (auto& pkt : src) {
            gamePackets.push_back(std::move(pkt));
        }
        src.clear();
    };
    appendPackets(bundle.levelChunkPackets);
    appendPackets(bundle.subChunkPackets);
    appendPackets(bundle.entityPackets);

    if (!gamePackets.empty() && !mArchiveWriter->writeGamePackets(std::move(gamePackets))) {
        failRecordingLocked(mArchiveWriter->error().value_or("Unable to queue generated snapshot packets"));
        return false;
    }

    mModData.resetChunkDictionary();
    auto baselineBatch = mModData.buildSnapshotBaselines();
    if (!baselineBatch.dictEntries.empty()) {
        auto sharedDict =
            std::make_shared<std::vector<core::format::ModChannelDictEntry>>(std::move(baselineBatch.dictEntries));
        auto sharedBaseline =
            std::make_shared<std::vector<core::format::ModDataEntry>>(std::move(baselineBatch.entries));
        if (!mArchiveWriter->submit([dict     = std::move(sharedDict),
                                     baseline = std::move(sharedBaseline)](core::format::PlaybackChunkWriter& writer) {
                writer.startAction(core::action::ActionNames::ModChannelDict);
                core::format::writeModChannelDict(writer.stream(), *dict);
                writer.finishAction(core::action::ActionNames::ModChannelDict);
                if (!baseline->empty()) {
                    writer.startAction(core::action::ActionNames::ModStateBaseline);
                    core::format::writeModStateBaseline(writer.stream(), *baseline);
                    writer.finishAction(core::action::ActionNames::ModStateBaseline);
                }
            })) {
            failRecordingLocked(mArchiveWriter->error().value_or("Unable to queue replay snapshot mod data"));
            return false;
        }
    }

    if (!mArchiveWriter->submit([](core::format::PlaybackChunkWriter& writer) { writer.endSnapshot(); })) {
        failRecordingLocked(mArchiveWriter->error().value_or("Unable to queue the replay snapshot footer"));
        return false;
    }
    return true;
}

void RecordingEngine::commitChunkSnapshotLocked(int32_t dimensionId) {
    mNeedsInitialSnapshot.store(false, std::memory_order_release);
    mHasOpenChunk.store(true, std::memory_order_release);
    mOpenChunkHasData        = true;
    mHasEmittedCameraInChunk = false;
    mLastEmittedCamera       = {};
    mSnapshotFailure.clear();
    if (mBackend.capabilities().liveWorldSnapshot && !mRecordingDimension.has_value()) {
        mRecordingDimension = dimensionId;
    }
}

bool RecordingEngine::writePassiveSnapshotLocked() {
    PassiveWorldSnapshot           passiveSnap = mPassiveCache.collectSnapshot();
    ports::RecordingSnapshotBundle bundle;
    bundle.context              = mLatestSnapshotContext;
    bundle.configurationPackets = std::move(passiveSnap.configurationPackets);
    bundle.levelChunkPackets    = std::move(passiveSnap.chunkPackets);
    bundle.entityPackets        = std::move(passiveSnap.snapshotGamePackets);
    bundle.localPlayerPayload   = mLocalPlayerPayload;
    bundle.dimensionId          = mLatestSnapshotContext.dimensionId;

    if (!writeSnapshotBundleLocked(bundle)) {
        return false;
    }
    commitChunkSnapshotLocked(bundle.dimensionId);
    return true;
}

bool RecordingEngine::flushBackendDeltaLocked(bool packetsOnly) {
    if (!mArchiveWriter) {
        failRecordingLocked("Replay saver is not initialized while writing tick delta");
        return false;
    }

    ports::RecordingTickDelta delta;
    if (!mPendingObservedPackets.empty()) {
        delta.packets.swap(mPendingObservedPackets);
    }

    if (packetsOnly) {
        mBackend.collectPendingPacketsDelta(delta);
    } else {
        mBackend.flushDeferredTerrainBeforeTick(delta.packets, delta.persistentChunks);
        mBackend.collectTickStateDelta(delta);
    }

    if (!delta.persistentChunks.empty()) {
        if (!mArchiveWriter->writePersistentChunks(std::move(delta.persistentChunks))) {
            failRecordingLocked(mArchiveWriter->error().value_or("Unable to queue persistent chunks"));
            return false;
        }
    }

    if (!delta.packets.empty()) {
        size_t const packetCount = delta.packets.size();
        for (auto const& pkt : delta.packets) {
            ++mRecordedGamePacketCounts[static_cast<int32_t>(pkt.packetId)];
        }
        if (!mArchiveWriter->writeGamePackets(std::move(delta.packets))) {
            failRecordingLocked(mArchiveWriter->error().value_or("Unable to queue game packets"));
            return false;
        }
        mRecordedPacketCount.fetch_add(static_cast<uint64_t>(packetCount), std::memory_order_relaxed);
    }

    if (!delta.persistentBlockUpdates.empty() && delta.persistentBlockDimension.has_value()) {
        core::format::PersistentBlockUpdates blockUpdates;
        blockUpdates.dimensionId = *delta.persistentBlockDimension;
        blockUpdates.entries     = std::move(delta.persistentBlockUpdates);
        if (!mArchiveWriter->writePersistentBlockUpdates(std::move(blockUpdates))) {
            failRecordingLocked(mArchiveWriter->error().value_or("Unable to queue persistent block updates"));
            return false;
        }
    }

    if (!delta.persistentItemUpdates.empty()) {
        core::format::PersistentItemUpdates itemUpdates;
        itemUpdates.entries = std::move(delta.persistentItemUpdates);
        if (!mArchiveWriter->writePersistentItemUpdates(std::move(itemUpdates))) {
            failRecordingLocked(mArchiveWriter->error().value_or("Unable to queue persistent item updates"));
            return false;
        }
    }

    if (!packetsOnly) {
        if (!delta.entityMoves.empty()) {
            if (!mArchiveWriter->submit([moves =
                                             std::move(delta.entityMoves)](core::format::PlaybackChunkWriter& writer) {
                    writer.writeMoveEntities(moves);
                })) {
                failRecordingLocked(mArchiveWriter->error().value_or("Unable to queue entity movements"));
                return false;
            }
        }

        if (delta.cameraSample.has_value()) {
            auto const sample = *delta.cameraSample;
            if (!mArchiveWriter->submit([sample](core::format::PlaybackChunkWriter& writer) {
                    writer.writeLocalCameraOffset(
                        sample.offsetX,
                        sample.offsetY,
                        sample.offsetZ,
                        sample.fov,
                        sample.hasView,
                        sample.viewX,
                        sample.viewY,
                        sample.viewZ,
                        sample.viewYaw,
                        sample.viewPitch
                    );
                })) {
                failRecordingLocked(mArchiveWriter->error().value_or("Unable to queue the local camera offset"));
                return false;
            }
        }
    }

    if (auto const writerErr = mArchiveWriter->error()) {
        failRecordingLocked(*writerErr);
        return false;
    }
    return true;
}

bool RecordingEngine::flushMemorySoundsLocked() {
    if (!mArchiveWriter) {
        failRecordingLocked("Replay saver is not initialized while writing memory sounds");
        return false;
    }

    auto pending = mMemorySounds.takePending();
    if (pending.empty()) {
        return true;
    }

    if (mArchiveWriter->writeMemorySounds(std::move(pending))) {
        return true;
    }

    failRecordingLocked(mArchiveWriter->error().value_or("Unable to queue memory sounds"));
    return false;
}

void RecordingEngine::clearMemorySounds() { mMemorySounds.clear(); }

bool RecordingEngine::flushModDataLocked() {
    if (!mArchiveWriter) {
        failRecordingLocked("Replay saver is not initialized while writing mod data");
        return false;
    }

    auto batch = mModData.takePendingBatch();
    if (batch.dictEntries.empty() && batch.entries.empty()) {
        return true;
    }

    if (mArchiveWriter->writeModData(std::move(batch.dictEntries), std::move(batch.entries))) {
        return true;
    }

    failRecordingLocked(mArchiveWriter->error().value_or("Unable to queue mod data"));
    return false;
}

void RecordingEngine::clearModData() { mModData.clear(); }

bool RecordingEngine::writeLocalViewSamplesLocked() {
    if (!mArchiveWriter) {
        failRecordingLocked("Replay saver is not initialized while writing the local view samples");
        return false;
    }

    auto const rotation = mBackend.readLocalViewRotation();
    if (!rotation.valid || mLocalView.sampleRate() <= 20) {
        discardLocalViewFrames();
        return true;
    }

    auto frames = mLocalView.takeTickSamples(rotation.pitch, rotation.yaw);
    if (frames.empty()) {
        return true;
    }

    if (!mArchiveWriter->submit([frames = std::move(frames)](core::format::PlaybackChunkWriter& writer) {
            writer.startAction(core::action::ActionNames::LocalViewSamples);
            auto& stream = writer.stream();
            stream.writeVarInt(static_cast<int32_t>(frames.size()));
            for (auto const& frame : frames) {
                stream.writeFloat(frame.fraction);
                stream.writeFloat(frame.pitch);
                stream.writeFloat(frame.yaw);
            }
            writer.finishAction(core::action::ActionNames::LocalViewSamples);
        })) {
        failRecordingLocked(mArchiveWriter->error().value_or("Unable to queue the local view samples"));
        return false;
    }
    return true;
}

void RecordingEngine::discardLocalViewFrames() { mLocalView.discardFrames(); }

bool RecordingEngine::writeTickBoundaryLocked() {
    if (!mHasOpenChunk.load(std::memory_order_acquire)) {
        failRecordingLocked("Cannot write a replay tick before its snapshot");
        return false;
    }
    if (!mArchiveWriter) {
        failRecordingLocked("Replay saver is not initialized while writing a tick boundary");
        return false;
    }

    if (!mArchiveWriter->submit([](core::format::PlaybackChunkWriter& writer) { writer.writeNextTick(); })) {
        failRecordingLocked(mArchiveWriter->error().value_or("Unable to queue a replay tick boundary"));
        return false;
    }
    mOpenChunkHasData = true;

    ++mTicksInCurrentChunk;
    int const writtenTicks = mRecordedTicks.fetch_add(1, std::memory_order_acq_rel) + 1;

    if (!mThumbnailCaptureRequested.load(std::memory_order_acquire) && writtenTicks >= THUMBNAIL_CAPTURE_TICKS
        && mState.load(std::memory_order_acquire) == State::Recording && mBackend.isInWorldForThumbnail()
        && mBackend.hasThumbnailProvider()) {
        mBackend.requestThumbnailCapture();
        mThumbnailRequestTick.store(writtenTicks, std::memory_order_release);
        mThumbnailCaptureRequested.store(true, std::memory_order_release);
    }
    return true;
}

bool RecordingEngine::finishCurrentChunkLocked(bool close) {
    if (!mHasOpenChunk.load(std::memory_order_acquire) || !mOpenChunkHasData) {
        return true;
    }

    std::string const chunkName = "chunk_" + std::to_string(mChunkIndex) + ".bin";

    core::format::PlaybackChunkMeta chunkMeta;
    chunkMeta.duration          = mTicksInCurrentChunk;
    chunkMeta.forcePlaySnapshot = mCurrentChunkForcePlaySnapshot;
    mMetadata.chunks.insert_or_assign(chunkName, chunkMeta);
    mMetadata.totalTicks = mRecordedTicks.load(std::memory_order_acquire);

    if (!mArchiveWriter) {
        failRecordingLocked("Replay saver is not initialized while finishing a replay chunk");
        return false;
    }

    if (!mArchiveWriter->writeReplayChunk(chunkName, mMetadata.toJson())) {
        failRecordingLocked(mArchiveWriter->error().value_or("Unable to queue a replay chunk for writing"));
        return false;
    }

    ++mChunkIndex;
    mTicksInCurrentChunk           = 0;
    mOpenChunkHasData              = false;
    mCurrentChunkForcePlaySnapshot = false;
    mHasOpenChunk.store(false, std::memory_order_release);
    mHasEmittedCameraInChunk = false;
    mLastEmittedCamera       = {};

    if (!close) {
        mNeedsInitialSnapshot.store(true, std::memory_order_release);
    }
    return true;
}

void RecordingEngine::failRecordingLocked(std::string_view reason) {
    mLastError.assign(reason);
    ports::logError("RecordingEngine: recording cancelled: {}", reason);
    mBackend.onRecordingFailed(reason);
    abortRecordingLocked();
}

void RecordingEngine::abortRecordingLocked() {
    mBackend.onRecordingAborted();
    if (mArchiveWriter) {
        mArchiveWriter->cancel();
        mArchiveWriter.reset();
    }
    resetActiveRecordingStateLocked();
    clearMemorySounds();
    clearModData();
    mLocalView.clear();
}

void RecordingEngine::clearPendingStateLocked() {
    mPendingRecordPath.clear();
    mPendingRecordingName.clear();
    mHasPendingRecording.store(false, std::memory_order_release);
}

void RecordingEngine::resetActiveRecordingStateLocked() {
    mState.store(State::Idle, std::memory_order_release);
    mNeedsInitialSnapshot.store(true, std::memory_order_release);
    mHasOpenChunk.store(false, std::memory_order_release);
    mDimensionTransitionPending.store(false, std::memory_order_release);
    mDimensionTransitionTargetId.store(0, std::memory_order_release);
    mThumbnailCaptureRequested.store(false, std::memory_order_release);
    mThumbnailRequestTick.store(0, std::memory_order_release);
    mRecordedTicks.store(0, std::memory_order_release);
    mRecordedPacketCount.store(0, std::memory_order_release);

    mCurrentDisplayName.clear();
    mSnapshotFailure.clear();
    mChunkIndex                    = 0;
    mTicksInCurrentChunk           = 0;
    mOpenChunkHasData              = false;
    mCurrentChunkForcePlaySnapshot = false;
    mPendingDimensionSnapshot      = false;
    mRotationInProgress            = false;
    mRecordingDimension.reset();
    mLocalSourceUniqueId.reset();
    mLocalSourceUuid.reset();
    mLocalPlayerSpec = {};
    mLocalPlayerPayload.clear();
    mPendingLocalPlayerPoseRefresh = false;
    mLatestSnapshotContext         = {};
    mEntityMovements.clear();
    mTicksSinceLastRecordedMove = 0;
    mHasEmittedCameraInChunk    = false;
    mLastEmittedCamera          = {};
    mPendingObservedPackets.clear();
    mRecordedGamePacketCounts.clear();
}

void RecordingEngine::logRecordedGamePacketSummaryLocked() const {
    auto count = [this](uint16_t packetId) {
        auto const it = mRecordedGamePacketCounts.find(static_cast<int32_t>(packetId));
        return it == mRecordedGamePacketCounts.end() ? uint64_t{} : it->second;
    };
    ports::logDebug(
        "Recorded timeline packet summary: AddActor={}, AddItemActor={}, RemoveActor={}, TakeItemActor={}, "
        "ActorEvent={}, LevelEvent={}, MobEquipment={}, MobArmorEquipment={}, SetActorData={}, UpdateBlock={}, "
        "UpdateBlockSynced={}, UpdateSubChunkBlocks={}, ChangeDimension={}, LevelChunk={}, SubChunk={}",
        count(core::protocol::PacketIds::AddActor),
        count(core::protocol::PacketIds::AddItemActor),
        count(core::protocol::PacketIds::RemoveActor),
        count(core::protocol::PacketIds::TakeItemActor),
        count(core::protocol::PacketIds::ActorEvent),
        count(core::protocol::PacketIds::LevelEvent),
        count(core::protocol::PacketIds::PlayerEquipment),
        count(core::protocol::PacketIds::MobArmorEquipment),
        count(core::protocol::PacketIds::SetActorData),
        count(core::protocol::PacketIds::UpdateBlock),
        count(core::protocol::PacketIds::UpdateBlockSynced),
        count(core::protocol::PacketIds::UpdateSubChunkBlocks),
        count(core::protocol::PacketIds::ChangeDimension),
        count(core::protocol::PacketIds::FullChunkData),
        count(core::protocol::PacketIds::SubChunkPacket)
    );
}

void RecordingEngine::restorePassiveCaptureState() {
    bool const wantCapture = mBackend.capabilities().packetCapture && mBackend.isInWorld()
                          && !mSuppressPassiveCapture.load(std::memory_order_acquire);
    applyPacketCaptureEnabled(wantCapture);
}

void RecordingEngine::applyPacketCaptureEnabled(bool enabled, bool force) {
    std::lock_guard lock(mCaptureStateMutex);
    if (!force && mPacketCaptureEnabled.load(std::memory_order_acquire) == enabled) {
        return;
    }
    mBackend.setPacketCaptureEnabled(enabled);
    mPacketCaptureEnabled.store(enabled, std::memory_order_release);
}

} // namespace playback::core::recording
