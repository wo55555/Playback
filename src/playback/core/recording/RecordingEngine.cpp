#include "playback/core/recording/RecordingEngine.h"

#include "playback/configuration/Config.h"
#include "playback/core/action/ActionRegistry.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/recording/RecordingNaming.h"
#include "playback/core/recording/ReplayArchiveExporter.h"
#include "playback/core/util/PathUtf8.h"
#include "playback/game/System.h"

#include <uuid.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <exception>
#include <format>
#include <iterator>
#include <limits>
#include <random>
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

[[nodiscard]] std::array<uint8_t, 16> generateTargetUuid(RecordingEngine::TargetUuidGeneratorFn const& fn) noexcept {
    try {
        std::array<uint8_t, 16> uuid{};
        if (fn) {
            uuid = fn();
        } else {
            static std::mutex      rngMutex;
            std::lock_guard        lock(rngMutex);
            static std::mt19937_64 generator(std::random_device{}());
            for (auto& byte : uuid) {
                byte = static_cast<uint8_t>(generator());
            }
        }
        if (uuid == std::array<uint8_t, 16>{}) {
            return core::protocol::kSyntheticRecordedPlayerUuid;
        }
        if (!fn) {
            uuid[6] = (uuid[6] & 0x0f) | 0x40;
            uuid[8] = (uuid[8] & 0x3f) | 0x80;
        }
        return uuid;
    } catch (...) {
        return core::protocol::kSyntheticRecordedPlayerUuid;
    }
}

} // namespace

struct RecordingEngine::CallbackGate {
    std::mutex              mutex;
    std::condition_variable cv;
    bool                    accepting = false;
    uint64_t                epoch     = 0;
    std::size_t             inFlight  = 0;
};

class RecordingEngine::InFlightLease {
public:
    [[nodiscard]] static InFlightLease tryAcquire(
        std::shared_ptr<CallbackGate> const& gate,
        RecordingEngine*                     engine,
        std::optional<uint64_t>              epoch = std::nullopt
    ) {
        std::lock_guard lock(gate->mutex);
        if (!gate->accepting || (epoch && *epoch != gate->epoch)) {
            return InFlightLease(nullptr, 0);
        }
        // A callback may survive destruction or an ingress restart. Only read the engine after admission.
        auto const generation = engine->sessionGeneration();
        ++gate->inFlight;
        return InFlightLease(gate, generation);
    }

    InFlightLease(InFlightLease const&)            = delete;
    InFlightLease& operator=(InFlightLease const&) = delete;

    ~InFlightLease() {
        if (!mGate) {
            return;
        }
        std::lock_guard lock(mGate->mutex);
        if (--mGate->inFlight == 0) {
            mGate->cv.notify_all();
        }
    }

    explicit               operator bool() const noexcept { return static_cast<bool>(mGate); }
    [[nodiscard]] uint64_t generation() const noexcept { return mGeneration; }

private:
    InFlightLease(std::shared_ptr<CallbackGate> gate, uint64_t generation) noexcept
    : mGate(std::move(gate)),
      mGeneration(generation) {}

    std::shared_ptr<CallbackGate> mGate;
    uint64_t                      mGeneration;
};

RecordingEngine::RecordingEngine(game::Context& context, std::filesystem::path replaysDirOverride)
: mContext(context),
  mCapture(context),
  mAlive(std::make_shared<std::atomic<bool>>(true)),
  mReplaysDirOverride(std::move(replaysDirOverride)),
  mCallbackGate(std::make_shared<CallbackGate>()) {}

RecordingEngine::~RecordingEngine() {
    mAlive->store(false, std::memory_order_release);
    closeIngress();
    waitForExport();

    std::unique_ptr<core::format::AsyncArchiveWriter> writerToCancel;
    bool                                              aborted = false;
    {
        std::lock_guard lock(mMutex);
        auto const      state = mState.load(std::memory_order_acquire);
        if (state != State::Idle || mArchiveWriter) {
            writerToCancel = std::move(mArchiveWriter);
            transitionSessionLocked(State::Idle);
            aborted = true;
        }
    }
    if (aborted) {
        mCapture.cancelThumbnailCapture(activeSessionIdentity().sessionId);
        mCapture.onRecordingAborted();
    }
    // The worker may have failed since the last tick. Its destructor joins without deleting staging.
    if (writerToCancel && !writerToCancel->hasError()) {
        writerToCancel->cancel();
    }
}

void RecordingEngine::setTargetUuidGenerator(TargetUuidGeneratorFn fn) {
    std::lock_guard lock(mMutex);
    mTargetUuidGenerator = std::move(fn);
}

void RecordingEngine::setReplaysDirectory(std::filesystem::path dir) {
    std::lock_guard lock(mMutex);
    mReplaysDirOverride = std::move(dir);
}

void RecordingEngine::setChunkDurationTicks(int ticks) noexcept {
    mChunkDurationTicks.store(std::max(1, ticks), std::memory_order_release);
}

void RecordingEngine::setDimensionTransitionTimeoutTicks(int ticks) noexcept {
    std::lock_guard lock(mMutex);
    mDimensionTransitionStaging.setTimeoutTicks(ticks);
}

void RecordingEngine::setReplayModeProvider(std::function<bool()> fn) { mCapture.setReplayModeProvider(std::move(fn)); }

RecordingWorldCapture&       RecordingEngine::capture() noexcept { return mCapture; }
RecordingWorldCapture const& RecordingEngine::capture() const noexcept { return mCapture; }

void RecordingEngine::openIngress() {
    std::lock_guard lifecycle(mIngressMutex);
    std::lock_guard lock(mCallbackGate->mutex);
    mCallbackGate->accepting = true;
}

void RecordingEngine::closeIngress() {
    std::lock_guard  lifecycle(mIngressMutex);
    std::unique_lock lock(mCallbackGate->mutex);
    mCallbackGate->accepting = false;
    ++mCallbackGate->epoch;
    mCallbackGate->cv.wait(lock, [this] { return mCallbackGate->inFlight == 0; });
}

game::IngressCallbacks RecordingEngine::makeIngressCallbacks() {
    auto const      gate = mCallbackGate;
    std::lock_guard lock(gate->mutex);
    auto            bind = [this, gate, epoch = gate->epoch](auto handler) {
        return [this, gate, epoch, handler](auto const& value) {
            if (auto lease = InFlightLease::tryAcquire(gate, this, epoch)) {
                (this->*handler)(lease.generation(), value);
            }
        };
    };
    game::IngressCallbacks callbacks{};
    callbacks.onClientTick                 = bind(&RecordingEngine::handleClientTick);
    callbacks.onPacket                     = bind(&RecordingEngine::handlePacket);
    callbacks.onSessionChanged             = bind(&RecordingEngine::handleSessionChanged);
    callbacks.onDimensionTransitionPending = bind(&RecordingEngine::notifyDimensionForSession);
    callbacks.onLocalViewFrame             = bind(&RecordingEngine::recordLocalViewForSession);
    callbacks.onMemorySound                = bind(&RecordingEngine::handleMemorySound);
    return callbacks;
}

void RecordingEngine::onClientTick(game::TickSample const& sample) {
    if (auto lease = InFlightLease::tryAcquire(mCallbackGate, this)) handleClientTick(lease.generation(), sample);
}

void RecordingEngine::onPacket(game::PacketView const& packet) {
    if (auto lease = InFlightLease::tryAcquire(mCallbackGate, this)) handlePacket(lease.generation(), packet);
}

void RecordingEngine::onSessionChanged(game::SessionState const& session) {
    if (auto lease = InFlightLease::tryAcquire(mCallbackGate, this)) handleSessionChanged(lease.generation(), session);
}

void RecordingEngine::onDimensionTransitionPending(std::int32_t targetDimensionId) {
    if (auto lease = InFlightLease::tryAcquire(mCallbackGate, this))
        notifyDimensionForSession(lease.generation(), targetDimensionId);
}

void RecordingEngine::onLocalViewFrame(float alpha) {
    if (auto lease = InFlightLease::tryAcquire(mCallbackGate, this))
        recordLocalViewForSession(lease.generation(), alpha);
}

void RecordingEngine::onMemorySound(game::MemorySoundEvent const& event) {
    if (auto lease = InFlightLease::tryAcquire(mCallbackGate, this)) handleMemorySound(lease.generation(), event);
}

void RecordingEngine::handleClientTick(uint64_t generation, game::TickSample const&) { tickForSession(generation, 1); }

void RecordingEngine::handlePacket(uint64_t generation, game::PacketView const& packet) {
    if (packet.synthetic || packet.direction != game::PacketDirection::Inbound || !packet.data || !packet.size
        || packet.packetId > std::numeric_limits<uint16_t>::max())
        return;
    observePacketForSession(
        generation,
        static_cast<uint16_t>(packet.packetId),
        std::string(reinterpret_cast<char const*>(packet.data), packet.size),
        packet.serializationMode
    );
}

void RecordingEngine::handleSessionChanged(uint64_t, game::SessionState const& session) {
    mCapture.onWorldSessionChanged(session.guard.sessionId);
    if (!session.inWorld && !session.inServer) onWorldExited();
}

void RecordingEngine::handleMemorySound(uint64_t generation, game::MemorySoundEvent const& event) {
    recordSoundForSession(
        generation,
        event.soundName,
        event.data,
        event.size,
        event.is3D,
        event.minDistance,
        event.maxDistance,
        event.volume,
        event.pitch,
        event.useLegacyMaxDistance,
        event.isTTS
    );
}

uint64_t RecordingEngine::sessionGeneration() const noexcept {
    return mSessionGeneration.load(std::memory_order_acquire);
}

bool RecordingEngine::isRecordingSession(uint64_t generation) const noexcept {
    return mState.load(std::memory_order_acquire) == State::Recording && sessionGeneration() == generation;
}

void RecordingEngine::transitionSessionLocked(State state) {
    // Never drain leases here: stop may run inside a callback, or another lease may be waiting for mMutex.
    std::lock_guard lock(mSessionCommitMutex);
    mSessionGeneration.fetch_add(1, std::memory_order_acq_rel);
    mState.store(state, std::memory_order_release);
}

bool RecordingEngine::startRecording(std::string* error) {
    std::lock_guard opLock(mOpMutex);

    if (mState.load(std::memory_order_acquire) != State::Idle || mSaving.load(std::memory_order_acquire)) {
        setOptionalError(error, "Recording is already active");
        return false;
    }
    auto const snapshot = game::client::capabilitySnapshot(mContext);
    bool       ready    = true;
    for (auto const* capability : {&snapshot.clientTick, &snapshot.packetCapture, &snapshot.packetCodec}) {
        if (capability->available) continue;
        auto message = std::format(
            "RecordingEngine: version={} primitive={} reason={}",
            capability->version,
            capability->primitive,
            capability->reason
        );
        game::system::log(mContext, game::LogLevel::Error, message);
        if (ready) setOptionalError(error, std::move(message));
        ready = false;
    }
    if (!ready) return false;
    mCapture.cancelThumbnailCapture(0);

    if (mCapture.isReplayMode()) {
        setOptionalError(error, "Cannot start recording during replay mode");
        return false;
    }

    if (hasPendingRecording()) {
        waitForExport();
    }
    if (mHasPendingRecording.load(std::memory_order_acquire)) {
        std::string pendingErr;
        if (!savePendingRecordingImpl({}, nullptr, &pendingErr)) {
            game::system::log(
                mContext,
                game::LogLevel::Error,
                std::format(
                    "RecordingEngine: unable to save the finished recording before starting a new one: {}",
                    pendingErr
                )
            );
            setOptionalError(
                error,
                pendingErr.empty() ? "Unable to save pending recording before starting a new one" : pendingErr
            );
            return false;
        }
        game::system::log(
            mContext,
            game::LogLevel::Info,
            "RecordingEngine: saved unnamed finished recording before starting a new one"
        );
    }

    auto const caps = RecordingWorldCapture::capabilitiesFrom(snapshot);
    if (caps.requireInWorldToStart && !mCapture.isInWorld()) {
        setOptionalError(error, "Recording requires a local player in world");
        return false;
    }

    std::string const displayName     = formatTimestampName();
    std::string       worldName       = mCapture.currentWorldName();
    std::string const gameVersion     = game::system::gameVersion(mContext);
    int               protocolVersion = game::system::protocolVersion(mContext);
    if (protocolVersion == 0) protocolVersion = core::format::PlaybackMeta::currentProtocolVersion();

    {
        std::lock_guard lock(mMutex);
        if (mState.load(std::memory_order_acquire) != State::Idle || mSaving.load(std::memory_order_acquire)) {
            setOptionalError(error, "Recording is already active");
            return false;
        }

        mArchiveWriter = std::make_unique<core::format::AsyncArchiveWriter>();
        if (auto const writerErr = mArchiveWriter->error()) {
            mArchiveWriter.reset();
            setOptionalError(error, *writerErr);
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
        mMetadata.storageVersion  = caps.supportsPersistentCrossVersion ? 1 : 0;

        resetActiveRecordingStateLocked();
        mDimensionTransitionStaging.reset();
        mCurrentDisplayName = displayName;
        clearMemorySounds();
        clearModData();
        mLocalView.clear();
        mLocalView.configureRate(configuration::clampLocalPlayerUpdatesPerSecond(mCapture.localViewSampleRate()));

        mActiveSessionIdentity.sessionId             = mNextSessionId.fetch_add(1, std::memory_order_relaxed) + 1;
        mActiveSessionIdentity.localPlayerTargetUuid = generateTargetUuid(mTargetUuidGenerator);
        mCapture.onRecordingStarted(mArchiveWriter->recordPath(), mActiveSessionIdentity);
        transitionSessionLocked(State::Recording);

        if (caps.passivePacketCache && tryWriteInitialSnapshotLocked() == RecordingSnapshotStatus::Failed) {
            std::string const errText = mLastError.empty() ? "Failed to seed initial replay snapshot" : mLastError;
            setOptionalError(error, errText);
            return false;
        }
    }

    if (caps.packetCapture) {
        applyPacketCaptureEnabled(true, true);
    }

    game::system::log(
        mContext,
        game::LogLevel::Info,
        std::format(
            "RecordingEngine: started recording name={} passive_packet_cache={}",
            displayName,
            caps.passivePacketCache
        )
    );
    return true;
}

void RecordingEngine::updateCaptureForPause(bool paused) {
    mCapture.onRecordingPaused(paused);
    auto const caps = mCapture.capabilities();
    if (caps.packetCapture) {
        bool const suppressed = mSuppressPassiveCapture.load(std::memory_order_acquire) || mCapture.isReplayMode();
        applyPacketCaptureEnabled(!suppressed && (!paused || caps.passivePacketCache), true);
    }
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
    updateCaptureForPause(true);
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
    updateCaptureForPause(false);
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
    updateCaptureForPause(nextPaused);
    return true;
}

bool RecordingEngine::stopAndSave(std::filesystem::path* outSavedPath, std::string* error) {
    std::lock_guard opLock(mOpMutex);

    if (hasPendingRecording()) {
        waitForExport();
        if (!hasPendingRecording()) {
            if (outSavedPath) {
                *outSavedPath = lastSavedPath();
            }
            return true;
        }
    }
    if (mHasPendingRecording.load(std::memory_order_acquire)) {
        std::string pendingErr;
        bool const  savedPending = savePendingRecordingImpl({}, outSavedPath, &pendingErr);
        if (!savedPending) {
            std::filesystem::path pendingPath;
            {
                std::lock_guard lock(mMutex);
                pendingPath = mPendingRecordPath;
            }
            game::system::log(
                mContext,
                game::LogLevel::Error,
                std::format(
                    "RecordingEngine: unsaved replay data left at {}: {}",
                    core::util::pathToUtf8(pendingPath),
                    pendingErr
                )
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

    game::system::log(
        mContext,
        game::LogLevel::Info,
        std::format("RecordingEngine: staged pending recording name={}", resolvedName)
    );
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
        abortRecordingLocked(/*discardStaging=*/true);
    }
    restorePassiveCaptureState();
    game::system::log(
        mContext,
        game::LogLevel::Info,
        std::format("RecordingEngine: discarded recording (ticks={})", ticks)
    );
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
    std::lock_guard opLock(mOpMutex);
    waitForExport();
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

    mCapture.onPendingRecordingDiscarded();

    std::error_code ec;
    std::filesystem::remove_all(pendingPath, ec);
    if (ec) {
        game::system::log(
            mContext,
            game::LogLevel::Error,
            std::format(
                "RecordingEngine: failed to delete discarded pending recording {}: {}",
                core::util::pathToUtf8(pendingPath),
                ec.message()
            )
        );
    } else {
        game::system::log(
            mContext,
            game::LogLevel::Info,
            std::format("RecordingEngine: deleted discarded pending recording {}", core::util::pathToUtf8(pendingPath))
        );
    }
}

void RecordingEngine::onWorldExited() {
    std::lock_guard opLock(mOpMutex);
    if (hasPendingRecording()) {
        waitForExport();
    }
    if (mHasPendingRecording.load(std::memory_order_acquire)) {
        std::string saveErr;
        if (!savePendingRecordingImpl({}, nullptr, &saveErr)) {
            std::filesystem::path pendingPath;
            {
                std::lock_guard lock(mMutex);
                pendingPath = mPendingRecordPath;
            }
            game::system::log(
                mContext,
                game::LogLevel::Error,
                std::format(
                    "RecordingEngine: failed to auto-save pending recording on world exit (kept at {}): {}",
                    core::util::pathToUtf8(pendingPath),
                    saveErr
                )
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

    if (mCapture.hasPassiveCacheData()) {
        std::lock_guard lock(mMutex);
        mCapture.clearPassiveCache();
    }
    restorePassiveCaptureState();
}

void RecordingEngine::waitForExport() {
    if (mExportThread.joinable()) {
        mExportThread.join();
    }
}

void RecordingEngine::releaseWorkerPool() { mCapture.releaseWorkerPool(); }

void RecordingEngine::notifyDimensionTransitionPending(int32_t targetDimensionId) {
    notifyDimensionForSession(sessionGeneration(), targetDimensionId);
}

void RecordingEngine::notifyDimensionForSession(uint64_t generation, int32_t targetDimensionId) {
    std::lock_guard lock(mMutex);
    if (!isRecordingSession(generation)) {
        return;
    }
    beginDimensionTransitionStagingLocked(targetDimensionId);
}

void RecordingEngine::onObservedPacket(
    uint16_t                packetId,
    std::string             payload,
    std::optional<uint32_t> serializationMode
) {
    observePacketForSession(sessionGeneration(), packetId, std::move(payload), serializationMode);
}

void RecordingEngine::observePacketForSession(
    uint64_t                generation,
    uint16_t                packetId,
    std::string             payload,
    std::optional<uint32_t> serializationMode
) {
    auto const state = mState.load(std::memory_order_acquire);
    if (state == State::Idle || state == State::Paused) {
        if (mSuppressPassiveCapture.load(std::memory_order_acquire) || !mCapture.capabilities().passivePacketCache) {
            return;
        }

        std::lock_guard lock(mMutex);
        if (sessionGeneration() != generation || mState.load(std::memory_order_acquire) != state
            || (state == State::Idle && mSaving.load(std::memory_order_acquire))
            || mSuppressPassiveCapture.load(std::memory_order_acquire)) {
            return;
        }
        if (state == State::Paused) {
            mCapture.onPausedObservedPacket(packetId, std::move(payload), serializationMode);
        } else {
            mCapture.onIdleObservedPacket(packetId, std::move(payload), serializationMode);
        }
        return;
    }

    // A platform reports an empty payload when the native packet object is gone. Drop it before it is queued,
    // counted, or given a chunk-cache index.
    if (payload.empty()) {
        return;
    }

    std::lock_guard lock(mMutex);
    if (!isRecordingSession(generation)) {
        return;
    }
    if (packetId == core::protocol::PacketIds::ChangeDimension) {
        if (auto const targetDim = mCapture.extractPacketDimension(packetId, payload)) {
            beginDimensionTransitionStagingLocked(*targetDim);
        }
    }
    if (!mCapture.filterObservedPacket(packetId, payload, serializationMode)) {
        return;
    }
    if (mDimensionTransitionStaging.active()) {
        auto const pktDim = mCapture.extractPacketDimension(packetId, payload);
        if (pktDim.has_value() && *pktDim != mDimensionTransitionStaging.targetDimensionId()) {
            mPendingObservedPackets.push_back(core::format::SerializedPacket{packetId, std::move(payload)});
        } else {
            (void)mDimensionTransitionStaging.stagePacket(core::format::SerializedPacket{packetId, std::move(payload)});
        }
        return;
    }
    mPendingObservedPackets.push_back(core::format::SerializedPacket{packetId, std::move(payload)});
}

void RecordingEngine::onGameTick(int tickDelta, uint32_t packetsThisTick) {
    (void)packetsThisTick;
    tickForSession(sessionGeneration(), tickDelta);
}

void RecordingEngine::tickForSession(uint64_t generation, int tickDelta) {
    if (mState.load(std::memory_order_acquire) != State::Recording) {
        return;
    }

    std::lock_guard lock(mMutex);
    if (!isRecordingSession(generation) || !mArchiveWriter) {
        return;
    }
    endTickLocked(false, tickDelta);
}

void RecordingEngine::endTick(bool close) {
    auto const generation = sessionGeneration();
    if (mState.load(std::memory_order_acquire) != State::Recording) {
        return;
    }

    std::lock_guard lock(mMutex);
    if (!isRecordingSession(generation)) {
        return;
    }
    endTickLocked(close, 1);
}

void RecordingEngine::syncPassiveCapture(bool inWorld, bool replayActive) {
    if (replayActive && (isRecording() || hasPendingRecording())) {
        onWorldExited();
    }

    mSuppressPassiveCapture.store(replayActive, std::memory_order_release);

    auto const caps         = mCapture.capabilities();
    bool const recordingNow = isRecording();
    bool const pausedNow    = isPaused();
    bool const wantCapture =
        !replayActive && caps.packetCapture && (pausedNow ? caps.passivePacketCache : (inWorld || recordingNow));
    bool const shouldClearPassiveCache =
        mCapture.hasPassiveCacheData() && (replayActive || (!replayActive && !recordingNow && !inWorld));

    if (shouldClearPassiveCache) {
        std::lock_guard lock(mMutex);
        mCapture.clearPassiveCache();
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
    recordSoundForSession(
        sessionGeneration(),
        soundName,
        data,
        dataSize,
        is3D,
        minDistance,
        maxDistance,
        volume,
        pitch,
        useLegacyMaxDistance,
        isTTS
    );
}

template <typename... Args>
void RecordingEngine::recordSoundForSession(uint64_t generation, Args... args) {
    if (!isRecordingSession(generation)) {
        return;
    }
    mMemorySounds.record(args..., [this, generation] { return isRecordingSession(generation); });
}

bool RecordingEngine::recordModData(
    std::string_view         name,
    uint32_t                 kind,
    uint32_t                 version,
    int64_t                  actorRuntimeId,
    std::span<uint8_t const> payload
) {
    auto const generation = sessionGeneration();
    if (!isRecordingSession(generation)) {
        return false;
    }
    int64_t const   localRuntimeId = (actorRuntimeId != 0) ? mCapture.currentLocalPlayerRuntimeId() : 0;
    std::lock_guard lock(mSessionCommitMutex);
    return isRecordingSession(generation)
        && mModData.record(name, kind, version, actorRuntimeId, localRuntimeId, payload);
}

void RecordingEngine::recordLocalViewFrame(float alpha) { recordLocalViewForSession(sessionGeneration(), alpha); }

void RecordingEngine::recordLocalViewForSession(uint64_t generation, float alpha) {
    if (mLocalView.sampleRate() <= 20 || mState.load(std::memory_order_acquire) != State::Recording) {
        std::lock_guard lock(mSessionCommitMutex);
        // Closing owns the queued frames until the final tick consumes them.
        if (sessionGeneration() == generation && mState.load(std::memory_order_acquire) != State::Closing) {
            mLocalView.discardFrames();
        }
        return;
    }

    auto const      rotation = mCapture.readLocalViewRotation();
    std::lock_guard lock(mSessionCommitMutex);
    if (!isRecordingSession(generation)) {
        return;
    }
    if (!rotation.valid) {
        mLocalView.noteMissingPlayerFrame();
        return;
    }
    mLocalView.recordFrame(alpha, rotation.pitch, rotation.yaw);
}

bool RecordingEngine::isReplayMode() const { return mCapture.isReplayMode(); }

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
    if (!mCapture.hasThumbnailProvider()) {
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

RecordingSessionIdentity RecordingEngine::activeSessionIdentity() const {
    std::lock_guard lock(mMutex);
    return mActiveSessionIdentity;
}

RecordingExportStatus RecordingEngine::exportStatus() const {
    std::lock_guard lock(mMutex);
    return mExportStatus;
}

DimensionTransitionStagingStats RecordingEngine::dimensionTransitionStats() const {
    std::lock_guard lock(mMutex);
    return mDimensionTransitionStaging.stats();
}

int RecordingEngine::pendingCatchupTicks() const noexcept {
    std::lock_guard lock(mMutex);
    return mPendingCatchupTicks;
}

bool RecordingEngine::closeRecording(std::string* error) {
    auto const caps = mCapture.capabilities();
    {
        std::lock_guard lock(mMutex);
        State           expected = mState.load(std::memory_order_acquire);
        if (expected == State::Idle || expected == State::Closing) {
            setOptionalError(error, "No active recording");
            return false;
        }
        transitionSessionLocked(State::Closing);

        endTickLocked(true, 1);
        if (mRotationInProgress) {
            mCapture.discardRotationSnapshot();
            mRotationInProgress = false;
        }
        if (mState.load(std::memory_order_acquire) != State::Closing) {
            setOptionalError(error, mLastError.empty() ? "Recording failed while closing" : mLastError);
            return false;
        }
        if (mNeedsInitialSnapshot.load(std::memory_order_acquire)
            && !(mPendingDimensionSnapshot && !mMetadata.chunks.empty())) {
            std::string const reason = mSnapshotFailure.empty()
                                         ? std::string("Recording stopped before the initial replay snapshot was ready")
                                         : "Recording stopped without an initial replay snapshot: " + mSnapshotFailure;
            failRecordingLocked(reason);
            setOptionalError(error, reason);
            return false;
        }

        logRecordedGamePacketSummaryLocked();
        game::system::log(
            mContext,
            game::LogLevel::Debug,
            std::format(
                "RecordingEngine: local view samples rate={} ticks={}/{} samples={}",
                mLocalView.sampleRate(),
                mLocalView.recordedTicks(),
                mRecordedTicks.load(std::memory_order_relaxed),
                mLocalView.recordedSamples()
            )
        );
    }

    if (caps.packetCapture && !caps.passivePacketCache) {
        applyPacketCaptureEnabled(false);
    }
    return true;
}

std::filesystem::path RecordingEngine::finishSaver(std::string* error) {
    std::unique_ptr<core::format::AsyncArchiveWriter> writer;
    uint64_t                                          sessionId;
    bool                                              thumbnailRequested = false;

    {
        std::lock_guard lock(mMutex);
        sessionId = mActiveSessionIdentity.sessionId;
        if (!mArchiveWriter) {
            mCapture.cancelThumbnailCapture(sessionId);
            mActiveSessionIdentity = {};
            mState.store(State::Idle, std::memory_order_release);
            setOptionalError(error, "Replay saver is not initialized");
            return {};
        }
        mSaving.store(true, std::memory_order_release);
        writer             = std::move(mArchiveWriter);
        thumbnailRequested = mThumbnailCaptureRequested.load(std::memory_order_acquire);
    }

    struct CancelThumbnail {
        RecordingWorldCapture& capture;
        uint64_t               id;
        ~CancelThumbnail() { capture.cancelThumbnailCapture(id); }
    } cancelThumbnail{mCapture, sessionId};

    auto                       replayPath = writer->finish();
    std::optional<std::string> saverError = writer->error();
    writer.reset();

    clearMemorySounds();
    clearModData();

    {
        std::lock_guard lock(mMutex);
        mState.store(State::Idle, std::memory_order_release);
        mActiveSessionIdentity = {};
        mSaving.store(false, std::memory_order_release);
    }

    mCapture.onRecordingStopped();
    restorePassiveCaptureState();

    if (saverError.has_value() || replayPath.empty()) {
        mCapture.onPendingRecordingDiscarded();
        std::string const errText = saverError.value_or("The replay saver did not return a staging path");
        game::system::log(
            mContext,
            game::LogLevel::Error,
            std::format("RecordingEngine: failed to finish staging archive: {}", errText)
        );
        setOptionalError(error, errText);
        return {};
    }

    if (thumbnailRequested && sessionId != 0 && mCapture.hasThumbnailProvider()) {
        std::filesystem::path const iconPath = replayPath / "icon.png";
        if (!mCapture.saveCapturedThumbnailPng(sessionId, iconPath)) {
            game::system::log(
                mContext,
                game::LogLevel::Warn,
                std::format(
                    "RecordingEngine: unable to save replay thumbnail for {}",
                    core::util::pathToUtf8(replayPath)
                )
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
    std::string*                 error,
    bool                         clearPendingOnSuccess
) {
    waitForExport();
    std::filesystem::path replayDir;
    {
        std::lock_guard lock(mMutex);
        mExportStatus = {RecordingExportState::Queued, {}, stagingDir, {}};
        replayDir     = mReplaysDirOverride;
    }

    auto fail = [this, alive = mAlive, stagingDir, error](std::string message) {
        if (message.empty()) {
            message = "Failed to export .playback archive";
        }
        if (alive->load(std::memory_order_acquire)) {
            std::lock_guard lock(mMutex);
            mExportStatus = {RecordingExportState::Failed, {}, stagingDir, message};
        }
        game::system::log(
            mContext,
            game::LogLevel::Error,
            std::format("RecordingEngine: failed to export {}: {}", core::util::pathToUtf8(stagingDir), message)
        );
        setOptionalError(error, std::move(message));
        return false;
    };

    try {
        if (replayDir.empty()) {
            auto const paths = game::system::storagePaths(mContext);
            if (auto const* failure = game::errorOf(paths)) {
                return fail(
                    std::format(
                        "version={} primitive={} reason={}",
                        failure->version,
                        failure->primitive,
                        failure->reason
                    )
                );
            }
            replayDir = core::util::utf8ToPath(std::get<game::StoragePaths>(paths).replays);
            if (replayDir.empty()) return fail("Missing replay directory");
        }
        std::error_code ec;
        std::filesystem::create_directories(replayDir, ec);
        if (ec) {
            return fail("Error while trying to create replay folder: " + ec.message());
        }

        auto run = [this,
                    alive = mAlive,
                    stagingDir,
                    outputPath = resolveUniqueReplayPath(replayDir, fileBaseName),
                    name       = std::string(metaName),
                    packJob    = mCapture.takePackExportJob(),
                    clearPendingOnSuccess,
                    outSavedPath,
                    fail]() mutable {
            auto const startedAt = std::chrono::steady_clock::now();
            try {
                if (alive->load(std::memory_order_acquire)) {
                    std::lock_guard lock(mMutex);
                    mExportStatus.state = RecordingExportState::Exporting;
                }
                if (packJob.finalizeStagedPacks) {
                    packJob.finalizeStagedPacks(stagingDir);
                }
                std::string exportErr;
                if (!ReplayArchiveExporter::exportReplay(
                        stagingDir,
                        outputPath,
                        name,
                        packJob.writeResourcePacks,
                        &exportErr
                    )) {
                    return fail(std::move(exportErr));
                }
                if (alive->load(std::memory_order_acquire)) {
                    std::lock_guard lock(mMutex);
                    mLastSavedPath = outputPath;
                    mExportStatus  = {RecordingExportState::Saved, outputPath, {}, {}};
                    if (clearPendingOnSuccess && mPendingRecordPath == stagingDir) {
                        clearPendingStateLocked();
                    }
                }
                if (outSavedPath) {
                    *outSavedPath = outputPath;
                }
                game::system::log(
                    mContext,
                    game::LogLevel::Info,
                    std::format(
                        "Exported replay {} in {:.1f} ms",
                        core::util::pathToUtf8(outputPath.filename()),
                        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - startedAt).count()
                    )
                );
                return true;
            } catch (std::exception const& exception) {
                return fail(exception.what());
            } catch (...) {
                return fail("Unknown error while exporting .playback archive");
            }
        };
        if (mCapture.capabilities().supportsAsyncExport && !outSavedPath && !error) {
            mExportThread = std::thread(std::move(run));
            return true;
        }
        return run();
    } catch (std::exception const& exception) {
        return fail(exception.what());
    } catch (...) {
        return fail("Unknown error while preparing .playback export");
    }
}

bool RecordingEngine::savePendingRecordingImpl(
    std::string_view       customName,
    std::filesystem::path* outSavedPath,
    std::string*           error
) {
    waitForExport();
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

    return exportRecording(pendingPath, baseName, trimmed, outSavedPath, error, true);
}

void RecordingEngine::beginDimensionTransitionStagingLocked(int32_t targetDimensionId) {
    std::optional<int32_t> activeDim = mRecordingDimension;
    if (!activeDim.has_value()) {
        auto const currentDim = mCapture.currentDimension();
        if (currentDim.valid) {
            activeDim = currentDim.dimensionId;
        }
    }

    if (activeDim.has_value() && *activeDim == targetDimensionId) {
        if (mDimensionTransitionStaging.active()) {
            mDimensionTransitionStaging.cancelReturnToOrigin();
            mDimensionTransitionPending.store(false, std::memory_order_release);
            mDimensionTransitionTargetId.store(0, std::memory_order_release);
            mCapture.abortDimensionTransitionStaging();
        }
        return;
    }

    if (mDimensionTransitionStaging.beginOrSupersede(targetDimensionId)) {
        mDimensionTransitionTargetId.store(targetDimensionId, std::memory_order_release);
        mDimensionTransitionPending.store(true, std::memory_order_release);
        mCapture.beginDimensionTransitionStaging(targetDimensionId);
    }
}

void RecordingEngine::abortDimensionTransitionStagingLocked(bool isClose) {
    bool const hadPending =
        mDimensionTransitionStaging.active() || mDimensionTransitionPending.load(std::memory_order_acquire);
    if (mDimensionTransitionStaging.active()) {
        if (isClose) {
            mDimensionTransitionStaging.discardOnClose();
        } else {
            mDimensionTransitionStaging.cancelReturnToOrigin();
        }
    }
    mDimensionTransitionPending.store(false, std::memory_order_release);
    mDimensionTransitionTargetId.store(0, std::memory_order_release);
    if (hadPending) {
        mCapture.abortDimensionTransitionStaging();
    }
}

void RecordingEngine::advanceDimensionTransitionTimeoutLocked(int tickDelta) {
    if (!mDimensionTransitionStaging.active()) {
        return;
    }
    int32_t const targetDim = mDimensionTransitionStaging.targetDimensionId();
    if (mDimensionTransitionStaging.advanceTickAndCheckTimeout(std::clamp(tickDelta, 1, 20))) {
        game::system::log(
            mContext,
            game::LogLevel::Warn,
            std::format(
                "RecordingEngine: dimension transition staging to dimension {} timed out; discarding staged packets",
                targetDim
            )
        );
        mDimensionTransitionPending.store(false, std::memory_order_release);
        mDimensionTransitionTargetId.store(0, std::memory_order_release);
        mCapture.abortDimensionTransitionStaging();
    }
}

void RecordingEngine::endTickLocked(bool close, int tickDelta) {
    if (mArchiveWriter) {
        if (auto const writerErr = mArchiveWriter->error()) {
            failRecordingLocked("Replay saver failed: " + *writerErr);
            return;
        }
    }

    if (close && !mHasOpenChunk.load(std::memory_order_acquire) && mPendingDimensionSnapshot
        && !mMetadata.chunks.empty()) {
        if (mDimensionTransitionStaging.active()) {
            abortDimensionTransitionStagingLocked(true);
        }
        return;
    }

    bool                   dimensionChanged = false;
    RecordingDimensionInfo currentDim{};
    if (mRecordingDimension.has_value()) {
        currentDim = mCapture.currentDimension();
        if (!currentDim.valid) {
            discardLocalViewFrames();
            if (close) {
                if (mDimensionTransitionStaging.active()) {
                    abortDimensionTransitionStagingLocked(true);
                }
                if (mHasOpenChunk.load(std::memory_order_acquire)) {
                    if (!flushCaptureDeltaLocked(true) || !flushMemorySoundsLocked() || !flushModDataLocked()
                        || !writeTickBoundaryLocked() || !finishCurrentChunkLocked(true)) {
                        return;
                    }
                    return;
                }
                failRecordingLocked("The local player is unavailable while recording");
                return;
            }
            if (mDimensionTransitionStaging.active()) {
                advanceDimensionTransitionTimeoutLocked(tickDelta);
            }
            if (mDimensionTransitionPending.load(std::memory_order_acquire)) {
                if (mHasOpenChunk.load(std::memory_order_acquire)
                    && (!flushCaptureDeltaLocked(true) || !flushMemorySoundsLocked() || !flushModDataLocked()
                        || !writeTickBoundaryLocked())) {
                    return;
                }
                return;
            }
            if (mPendingDimensionSnapshot) {
                return;
            }
            failRecordingLocked("The local player is unavailable while recording");
            return;
        }
        dimensionChanged = (currentDim.dimensionId != *mRecordingDimension);
    }

    if (dimensionChanged || (close && !mNeedsInitialSnapshot.load(std::memory_order_acquire))) {
        if (mRotationInProgress) {
            mCapture.discardRotationSnapshot();
            mRotationInProgress = false;
        }
    }

    if (dimensionChanged) {
        int32_t const currentDimensionId = currentDim.dimensionId;
        int32_t const previousDimension  = *mRecordingDimension;

        mCapture.partitionDimensionTransition(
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
                    if (auto const dim = mCapture.extractPacketDimension(pending.packetId, pending.payload);
                        dim.has_value() && *dim == currentDimensionId) {
                        seenTargetChangeDimension = true;
                        belongsToNewDimension     = true;
                    }
                } else if (!belongsToNewDimension
                           && (pending.packetId == core::protocol::PacketIds::FullChunkData
                               || pending.packetId == core::protocol::PacketIds::SubChunkPacket)) {
                    if (auto const dim = mCapture.extractPacketDimension(pending.packetId, pending.payload);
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
            if (!flushCaptureDeltaLocked(true) || !flushMemorySoundsLocked() || !flushModDataLocked()
                || !writeTickBoundaryLocked() || !finishCurrentChunkLocked(close)) {
                return;
            }
        } else {
            discardLocalViewFrames();
            mPendingObservedPackets.clear();
            mMemorySounds.discardPending();
            (void)mModData.takePendingBatch();
        }

        if (close) {
            abortDimensionTransitionStagingLocked(true);
            return;
        }

        auto staged = mDimensionTransitionStaging.commit(currentDimensionId);
        mCapture.commitDimensionTransition(currentDimensionId);
        mCapture.onDimensionChanged(previousDimension, currentDimensionId);

        if (!staged.empty() || !newObservedPackets.empty()) {
            std::vector<core::format::SerializedPacket> combined;
            combined.reserve(staged.size() + newObservedPackets.size() + mPendingObservedPackets.size());
            combined
                .insert(combined.end(), std::make_move_iterator(staged.begin()), std::make_move_iterator(staged.end()));
            combined.insert(
                combined.end(),
                std::make_move_iterator(newObservedPackets.begin()),
                std::make_move_iterator(newObservedPackets.end())
            );
            combined.insert(
                combined.end(),
                std::make_move_iterator(mPendingObservedPackets.begin()),
                std::make_move_iterator(mPendingObservedPackets.end())
            );
            mPendingObservedPackets = std::move(combined);
        }

        mPendingCatchupTicks = 0;
        mRecordingDimension  = currentDimensionId;
        mNeedsInitialSnapshot.store(true, std::memory_order_release);
        mPendingDimensionSnapshot = true;

        bool const shouldClearPending =
            !mDimensionTransitionStaging.active() || !mDimensionTransitionPending.load(std::memory_order_acquire)
            || currentDimensionId == mDimensionTransitionTargetId.load(std::memory_order_acquire);
        if (shouldClearPending) {
            mDimensionTransitionPending.store(false, std::memory_order_release);
            mDimensionTransitionTargetId.store(0, std::memory_order_release);
        }
        return;
    }

    if (close && mDimensionTransitionStaging.active()) {
        abortDimensionTransitionStagingLocked(true);
    } else if (!close && mDimensionTransitionStaging.active()) {
        advanceDimensionTransitionTimeoutLocked(tickDelta);
    }

    advanceLogicalTicksLocked(close, tickDelta);
}

void RecordingEngine::advanceLogicalTicksLocked(bool close, int tickDelta) {
    if (close) {
        mPendingCatchupTicks = 0;
        if (!writeInitialSnapshotIfNeededLocked() || !flushCaptureDeltaLocked(false) || !flushMemorySoundsLocked()
            || !flushModDataLocked() || !writeLocalViewSamplesLocked() || !writeTickBoundaryLocked()
            || !finishCurrentChunkLocked(true)) {
            return;
        }
        return;
    }

    int const totalTicks = std::min(kMaxPendingCatchupTicks, mPendingCatchupTicks + std::clamp(tickDelta, 1, 20));
    mPendingCatchupTicks = 0;

    for (int idx = 0; idx < totalTicks; ++idx) {
        auto const initStatus = tryWriteInitialSnapshotLocked();
        if (initStatus == RecordingSnapshotStatus::Failed) {
            return;
        }
        if (initStatus != RecordingSnapshotStatus::Ready) {
            break;
        }

        bool const isFirst     = (idx == 0);
        bool const rotationDue = mHasOpenChunk.load(std::memory_order_acquire)
                              && (mTicksInCurrentChunk + 1 >= mChunkDurationTicks.load(std::memory_order_acquire));

        if (rotationDue) {
            if (!mRotationInProgress) {
                std::string launchErr;
                if (mCapture.beginRotationSnapshot(&launchErr)) {
                    mRotationInProgress = true;
                } else if (!launchErr.empty()) {
                    game::system::log(
                        mContext,
                        game::LogLevel::Error,
                        std::format("RecordingEngine: replay snapshot launch failed: {}", launchErr)
                    );
                    failRecordingLocked(launchErr);
                    return;
                }
            }

            auto handleRotationNotReady = [&]() -> bool {
                if (isFirst) {
                    if (!flushCaptureDeltaLocked(false) || !flushMemorySoundsLocked() || !flushModDataLocked()
                        || !writeLocalViewSamplesLocked() || !writeTickBoundaryLocked()) {
                        return false;
                    }
                    mPendingCatchupTicks = totalTicks - 1;
                } else {
                    mPendingCatchupTicks = totalTicks - idx;
                }
                return true;
            };

            if (mRotationInProgress) {
                RecordingSnapshotBundle rotationBundle;
                std::string             stepErr;
                auto const              status = mCapture.stepRotationSnapshot(rotationBundle, false, &stepErr);
                if (status == RecordingSnapshotStatus::Failed) {
                    mRotationInProgress = false;
                    std::string const reason =
                        stepErr.empty() ? "Unable to prepare the replay chunk snapshot" : std::move(stepErr);
                    game::system::log(
                        mContext,
                        game::LogLevel::Error,
                        std::format("RecordingEngine: replay snapshot capture failed: {}", reason)
                    );
                    failRecordingLocked(reason);
                    return;
                }
                if (status == RecordingSnapshotStatus::Ready) {
                    mRotationInProgress = false;
                    if (isFirst) {
                        LivePoseSample const* const pinnedPose =
                            rotationBundle.sampledPose ? &*rotationBundle.sampledPose : nullptr;
                        if (!flushCaptureDeltaLocked(false, pinnedPose) || !flushMemorySoundsLocked()
                            || !flushModDataLocked() || !writeLocalViewSamplesLocked()) {
                            return;
                        }
                    }
                    if (!writeTickBoundaryLocked() || !finishCurrentChunkLocked(false)
                        || !writeSnapshotBundleLocked(rotationBundle)) {
                        return;
                    }
                    commitChunkSnapshotLocked(rotationBundle);
                    continue;
                }
                if (!handleRotationNotReady()) {
                    return;
                }
                break;
            }

            if (!handleRotationNotReady()) {
                return;
            }
            break;
        }

        if (isFirst) {
            if (!flushCaptureDeltaLocked(false) || !flushMemorySoundsLocked() || !flushModDataLocked()
                || !writeLocalViewSamplesLocked()) {
                return;
            }
        }
        if (!writeTickBoundaryLocked()) {
            return;
        }
    }
}

RecordingSnapshotStatus RecordingEngine::tryWriteInitialSnapshotLocked() {
    if (!mNeedsInitialSnapshot.load(std::memory_order_acquire)) {
        return RecordingSnapshotStatus::Ready;
    }

    bool const              finishNow = (mState.load(std::memory_order_acquire) == State::Closing);
    RecordingSnapshotBundle bundle;
    std::string             stepErr;
    auto const status = mCapture.stepInitialSnapshot(bundle, finishNow, mPendingDimensionSnapshot, &stepErr);

    if (status == RecordingSnapshotStatus::NotReady || status == RecordingSnapshotStatus::Pending) {
        if (!stepErr.empty()) {
            mSnapshotFailure = std::move(stepErr);
        }
        return status;
    }

    if (status == RecordingSnapshotStatus::Failed) {
        mSnapshotFailure = std::move(stepErr);
        std::string const reason =
            mSnapshotFailure.empty() ? "Unable to prepare the initial replay chunk snapshot" : mSnapshotFailure;
        game::system::log(
            mContext,
            game::LogLevel::Error,
            std::format("RecordingEngine: initial snapshot capture failed: {}", reason)
        );
        failRecordingLocked(reason);
        return RecordingSnapshotStatus::Failed;
    }

    if (mPendingDimensionSnapshot) {
        mCurrentChunkForcePlaySnapshot = true;
        mPendingDimensionSnapshot      = false;
    }

    if (!writeSnapshotBundleLocked(bundle)) {
        return RecordingSnapshotStatus::Failed;
    }
    commitChunkSnapshotLocked(bundle);
    return RecordingSnapshotStatus::Ready;
}

bool RecordingEngine::writeInitialSnapshotIfNeededLocked() {
    return tryWriteInitialSnapshotLocked() == RecordingSnapshotStatus::Ready;
}

bool RecordingEngine::writeSnapshotBundleLocked(RecordingSnapshotBundle& bundle) {
    if (!mArchiveWriter) {
        failRecordingLocked("Replay saver is not initialized while writing a snapshot");
        return false;
    }

    core::format::PlaybackSnapshotContext context = bundle.context;
    context.degradedDimensionRange = bundle.context.degradedDimensionRange || bundle.degradedDimensionRange;
    context.cameraOffsetX          = finiteOrZero(context.cameraOffsetX);
    context.cameraOffsetY          = finiteOrZero(context.cameraOffsetY);
    context.cameraOffsetZ          = finiteOrZero(context.cameraOffsetZ);
    context.fov                    = finiteOrZero(context.fov);
    context.viewX                  = finiteOrZero(context.viewX);
    context.viewY                  = finiteOrZero(context.viewY);
    context.viewZ                  = finiteOrZero(context.viewZ);
    context.viewYaw                = finiteOrZero(context.viewYaw);
    context.viewPitch              = finiteOrZero(context.viewPitch);

    if (!mArchiveWriter->submit([context](core::format::PlaybackChunkWriter& writer) {
            writer.startSnapshot();
            writer.writeSnapshotContext(context);
        })) {
        failRecordingLocked(mArchiveWriter->error().value_or("Unable to queue the replay snapshot context"));
        return false;
    }

    if (!bundle.configurationPackets.empty()) {
        mCapture.onSnapshotConfigurationPackets(bundle.configurationPackets);
        if (!mArchiveWriter->writeConfigurationPackets(std::move(bundle.configurationPackets))) {
            failRecordingLocked(
                mArchiveWriter->error().value_or("Unable to queue replay snapshot configuration packets")
            );
            return false;
        }
        bundle.configurationPackets.clear();
    }

    if (!bundle.localPlayerPayload.has_value() || bundle.localPlayerPayload->empty()) {
        failRecordingLocked("Recorded local player snapshot data is unavailable");
        return false;
    }
    std::string createPlayerPayload = std::move(*bundle.localPlayerPayload);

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

    mModData.notifyChunkOpened();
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

void RecordingEngine::commitChunkSnapshotLocked(RecordingSnapshotBundle const& bundle) {
    mNeedsInitialSnapshot.store(false, std::memory_order_release);
    mHasOpenChunk.store(true, std::memory_order_release);
    mOpenChunkHasData = true;
    mSnapshotFailure.clear();
    if (!mRecordingDimension.has_value() && mCapture.currentDimension().valid) {
        mRecordingDimension = bundle.dimensionId;
    }
    mCapture.onChunkSnapshotCommitted(bundle);
}

bool RecordingEngine::flushCaptureDeltaLocked(bool packetsOnly, LivePoseSample const* pinnedPose) {
    if (!mArchiveWriter) {
        failRecordingLocked("Replay saver is not initialized while writing tick delta");
        return false;
    }

    RecordingTickDelta delta;
    if (!mPendingObservedPackets.empty()) {
        delta.packets.swap(mPendingObservedPackets);
    }

    if (packetsOnly) {
        mCapture.collectPendingPacketsDelta(delta);
    } else {
        mCapture.flushDeferredTerrainBeforeTick(delta.packets, delta.persistentChunks);
        mCapture.collectTickStateDelta(delta, pinnedPose);
    }

    if (!delta.failure.empty()) {
        failRecordingLocked(delta.failure);
        return false;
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

    auto const rotation = mCapture.readLocalViewRotation();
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
        && mCapture.hasThumbnailProvider() && mCapture.isInWorldForThumbnail()) {
        mCapture.requestThumbnailCapture(mActiveSessionIdentity.sessionId);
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
    mModData.notifyChunkClosed();

    if (!close) {
        mNeedsInitialSnapshot.store(true, std::memory_order_release);
    }
    return true;
}

void RecordingEngine::failRecordingLocked(std::string_view reason) {
    mLastError.assign(reason);
    game::system::log(mContext, game::LogLevel::Error, std::format("RecordingEngine: recording failed: {}", reason));
    mCapture.onRecordingFailed(reason);
    abortRecordingLocked(/*discardStaging=*/false);
}

void RecordingEngine::abortRecordingLocked(bool discardStaging) {
    transitionSessionLocked(State::Idle);
    abortDimensionTransitionStagingLocked(true);
    mCapture.cancelThumbnailCapture(mActiveSessionIdentity.sessionId);
    mCapture.onRecordingAborted();
    if (discardStaging && mArchiveWriter) {
        mArchiveWriter->cancel();
    }
    // Destruction joins the worker without deleting previously committed chunks on failure.
    mArchiveWriter.reset();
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
    mActiveSessionIdentity = {};
    mState.store(State::Idle, std::memory_order_release);
    mNeedsInitialSnapshot.store(true, std::memory_order_release);
    mHasOpenChunk.store(false, std::memory_order_release);
    mModData.notifyChunkClosed();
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
    mPendingCatchupTicks           = 0;
    mOpenChunkHasData              = false;
    mCurrentChunkForcePlaySnapshot = false;
    mPendingDimensionSnapshot      = false;
    mRotationInProgress            = false;
    mRecordingDimension.reset();
    mPendingObservedPackets.clear();
    mRecordedGamePacketCounts.clear();
}

void RecordingEngine::logRecordedGamePacketSummaryLocked() const {
    auto count = [this](uint16_t packetId) {
        auto const it = mRecordedGamePacketCounts.find(static_cast<int32_t>(packetId));
        return it == mRecordedGamePacketCounts.end() ? uint64_t{} : it->second;
    };
    game::system::log(
        mContext,
        game::LogLevel::Debug,
        std::format(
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
        )
    );
}

void RecordingEngine::restorePassiveCaptureState() {
    bool const wantCapture = mCapture.capabilities().packetCapture && mCapture.isInWorld()
                          && !mSuppressPassiveCapture.load(std::memory_order_acquire);
    applyPacketCaptureEnabled(wantCapture);
}

void RecordingEngine::applyPacketCaptureEnabled(bool enabled, bool force) {
    std::lock_guard lock(mCaptureStateMutex);
    if (!force && mPacketCaptureEnabled.load(std::memory_order_acquire) == enabled) {
        return;
    }
    mCapture.setPacketCaptureEnabled(enabled);
    mPacketCaptureEnabled.store(enabled, std::memory_order_release);
}

} // namespace playback::core::recording
