#include "playback/core/recording/Recorder.h"

#include "playback/configuration/Config.h"
#include "playback/core/format/ActionRegistry.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/PacketLifecycle.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/recording/RecordingNaming.h"
#include "playback/core/recording/ReplayArchiveExporter.h"
#include "playback/utils/PathUtf8.h"
#include "playback/game/System.h"

#include <uuid.h>

#include "playback/utils/Log.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <exception>
#include <format>
#include <iterator>
#include <limits>
#include <random>
#include <system_error>
#include <utility>

namespace playback::core::recording {

namespace {

// A snapshot may finish without a delta at startup, during catch-up, or on an early return.
struct CaptureTickScope {
    WorldCapture& capture;
    ~CaptureTickScope() { capture.discardTickActorBatch(); }
};

bool hasValidPacketPayload(uint32_t id, std::string_view payload) noexcept {
    // A missing native packet can yield an empty payload. CloseScreen has no fields on the wire.
    return !payload.empty() || id == protocol::PacketIds::ClientboundCloseScreen;
}

bool changesPacketSession(uint16_t id) noexcept {
    using namespace protocol::PacketIds;
    return id == ChangeDimension || id == Respawn || id == Disconnect || id == Transfer
        || packet::describePacketLifecycle(id).lifecycle == packet::PacketLifecycle::PreWorldHandshake;
}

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

[[nodiscard]] std::array<uint8_t, 16> generateTargetUuid(Recorder::TargetUuidGeneratorFn const& fn) noexcept {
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
Recorder::Recorder(game::Context& context, std::filesystem::path replaysDirOverride)
: Recorder(game::host(context), std::move(replaysDirOverride)) {}

Recorder::Recorder(game::IPlatformHost& host, std::filesystem::path replaysDirOverride)
: mHost(host),
  mCapture(mHost),
  mAlive(std::make_shared<std::atomic<bool>>(true)),
  mReplaysDirOverride(std::move(replaysDirOverride)) {}

Recorder::~Recorder() {
    mAlive->store(false, std::memory_order_release);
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

void Recorder::setTargetUuidGenerator(TargetUuidGeneratorFn fn) {
    std::lock_guard lock(mMutex);
    mTargetUuidGenerator = std::move(fn);
}

void Recorder::setReplaysDirectory(std::filesystem::path dir) {
    std::lock_guard lock(mMutex);
    mReplaysDirOverride = std::move(dir);
}

void Recorder::setChunkDurationTicks(int ticks) noexcept {
    mChunkDurationTicks.store(std::max(1, ticks), std::memory_order_release);
}

void Recorder::setDimensionTransitionTimeoutTicks(int ticks) noexcept {
    std::lock_guard lock(mMutex);
    mDimensionTransitionStaging.setTimeoutTicks(ticks);
}

WorldCapture&       Recorder::capture() noexcept { return mCapture; }
WorldCapture const& Recorder::capture() const noexcept { return mCapture; }

game::PacketCaptureMode Recorder::captureMode() const noexcept {
    using Mode = game::PacketCaptureMode;
    if (mShutdown) return Mode::Off;
    switch (mState.load()) {
    case State::Recording:
        return Mode::Recording;
    case State::Paused:
        return Mode::Paused;
    case State::Closing:
        return Mode::Off;
    case State::Idle:
        return Mode::Passive;
    }
    return Mode::Off;
}

bool Recorder::reserveIngressLocked(size_t bytes) {
    constexpr size_t limit = 64u * 1024 * 1024;
    if (mOverflow || bytes > limit - sizeof(Observed) || mIngressBytes > limit - sizeof(Observed) - bytes) {
        mOverflow = true;
        return false;
    }
    mIngressBytes += sizeof(Observed) + bytes;
    return true;
}

void Recorder::onPacket(game::PacketView const& p) {
    if (p.synthetic || p.direction != game::PacketDirection::Inbound || p.packetId > UINT16_MAX
        || !hasValidPacketPayload(p.packetId, p.payload))
        return;
    std::lock_guard lock(mIngressMutex);
    auto            mode = mAdmissionOverride.value_or(captureMode());
    if (mShutdown || mode == game::PacketCaptureMode::Off || (!p.guard.sessionId && !p.connectionId)) return;
    if (!reserveIngressLocked(p.payload.size())) return;
    mIngress.push_back(
        {p.guard,
         p.connectionId,
         mLastTick.value_or(0),
         sessionGeneration(),
         mode,
         p.subClientId,
         static_cast<uint16_t>(p.packetId),
         p.serializationMode,
         std::string(p.payload)}
    );
}

void Recorder::onMemorySound(game::MemorySoundEvent const& e) {
    std::lock_guard lock(mIngressMutex);
    auto            mode = mAdmissionOverride.value_or(captureMode());
    if (mShutdown || mode != game::PacketCaptureMode::Recording || e.bytes.empty() || e.guard != mGuard) return;
    if (e.bytes.size() > SIZE_MAX - e.soundName.size() || !reserveIngressLocked(e.bytes.size() + e.soundName.size()))
        return;
    game::MemorySoundPlayRequest sound{
        std::string(e.soundName),
        0,
        e.is3D,
        e.minDistance,
        e.maxDistance,
        e.volume,
        e.pitch,
        e.useLegacyMaxDistance,
        e.isTTS,
        {e.bytes.begin(), e.bytes.end()}
    };
    mIngress.push_back(
        {e.guard, mConnectionId, mLastTick.value_or(0), sessionGeneration(), mode, 0, 0, {}, std::move(sound)}
    );
}

void Recorder::onDimensionPending(int32_t target) {
    std::lock_guard lock(mIngressMutex);
    if (mShutdown || mAdmissionOverride.value_or(captureMode()) != game::PacketCaptureMode::Recording
        || !reserveIngressLocked(0))
        return;
    mIngress.push_back(
        {mGuard,
         mConnectionId,
         mLastTick.value_or(0),
         sessionGeneration(),
         game::PacketCaptureMode::Recording,
         0,
         0,
         {},
         target}
    );
}

void Recorder::onLocalViewSample(float fraction) {
    if (!mShutdown) recordLocalViewForSession(sessionGeneration(), fraction);
}

void Recorder::onSessionChanged(game::SessionState const& session) {
    bool leaving;
    bool changingDimension = false;
    bool changedGuard      = false;
    {
        std::lock_guard lock(mIngressMutex);
        if (mShutdown) return;
        auto guard          = session.guard;
        bool sameConnection = session.connectionId && session.connectionId == mConnectionId;
        leaving             = mGuard.sessionId && (!guard.sessionId || (mConnectionId && !sameConnection));
        changedGuard        = guard != mGuard;
        changingDimension =
            sameConnection && mGuard.sessionId && guard.sessionId && mGuard.dimensionId != guard.dimensionId;
        if (mGuard != guard || session.connectionId != mConnectionId) {
            bool staged  = mDimensionTransitionPending && mDimensionTransitionTargetId == guard.dimensionId;
            auto discard = [&](Observed& entry) {
                if (entry.connectionId != session.connectionId || entry.guard.generation != guard.generation)
                    return true;
                if (entry.guard == guard) return false;
                bool join = !mGuard.sessionId && !entry.guard.sessionId && guard.sessionId && session.connectionId;
                if (auto target = std::get_if<int32_t>(&entry.data)) staged = *target == guard.dimensionId;
                bool promote = sameConnection && entry.guard == mGuard && staged && guard.sessionId;
                if (!join && !promote) return true;
                entry.promoted = promote;
                entry.guard    = guard;
                return false;
            };
            mIngressBytes = 0;
            auto write    = mIngress.begin();
            for (auto it = mIngress.begin(); it != mIngress.end(); ++it) {
                if (discard(*it)) continue;
                mIngressBytes += sizeof(Observed);
                if (auto p = std::get_if<std::string>(&it->data)) mIngressBytes += p->size();
                if (auto s = std::get_if<game::MemorySoundPlayRequest>(&it->data))
                    mIngressBytes += s->bytes.size() + s->soundName.size();
                if (write != it) *write = std::move(*it);
                ++write;
            }
            mIngress.erase(write, mIngress.end());
            mLastTick.reset();
            mGuard        = guard;
            mConnectionId = session.connectionId;
        }
    }
    if (leaving) onWorldExited();
    if (changedGuard && isRecording()) {
        std::lock_guard lock(mMutex);
        if (mRotationInProgress) mCapture.discardRotationSnapshot();
        mRotationInProgress = false;
        mAwaitingCommit.reset();
        mSnapshotWritten.reset();
        if (changingDimension) beginDimensionTransitionStagingLocked(session.guard.dimensionId);
    }
    mCapture.onWorldSessionChanged(session.guard);
}

void Recorder::drainIngress(std::optional<game::PacketCaptureMode> nextMode, std::optional<uint64_t> tick) {
    std::deque<Observed> batch;
    bool                 overflow;
    {
        std::lock_guard lock(mIngressMutex);
        if (tick) mLastTick = tick;
        if (nextMode) mAdmissionOverride = nextMode;
        if (!mGuard.sessionId && !mShutdown) return; // Adopt handshake bytes only at the matching join.
        batch.swap(mIngress);
        mIngressBytes = 0;
        overflow      = std::exchange(mOverflow, false);
    }
    if (overflow) {
        std::lock_guard lock(mMutex);
        mCapture.clearPassiveCache();
        if (isRecording()) failRecordingLocked("Recording ingress exceeded 64 MiB");
        return;
    }
    // The ingress guard and connection are checked per entry. Resample identity only at session boundaries.
    std::optional<game::SessionState> session;
    for (auto& entry : batch) {
        if (entry.guard != mGuard || entry.connectionId != mConnectionId || entry.generation != sessionGeneration())
            continue;
        if (auto* target = std::get_if<int32_t>(&entry.data)) {
            notifyDimensionForSession(entry.generation, *target);
            session.reset();
        } else if (auto* s = std::get_if<game::MemorySoundPlayRequest>(&entry.data)) {
            recordSoundForSession(
                entry.generation,
                std::string_view(s->soundName),
                reinterpret_cast<char const*>(s->bytes.data()),
                s->bytes.size(),
                s->is3D,
                s->minDistance,
                s->maxDistance,
                s->volume,
                s->pitch,
                s->useLegacyMaxDistance,
                s->isTTS
            );
        } else {
            auto& payload = std::get<std::string>(entry.data);
            if (entry.promoted) {
                auto dimension = mCapture.extractPacketDimension(entry.packetId, payload);
                if (dimension && *dimension != mGuard.dimensionId) continue;
            }
            auto const id = entry.packetId;
            if (!session || changesPacketSession(id)) session = mHost.clientSession().sessionState();
            if (entry.mode == game::PacketCaptureMode::Paused || entry.mode == game::PacketCaptureMode::Passive) {
                mCapture.onPassiveObservedPacket(id, std::move(payload), entry.serializationMode, *session);
                continue;
            }
            if (!hasValidPacketPayload(id, payload)) continue;
            std::lock_guard lock(mMutex);
            if (!isRecordingSession(entry.generation)) continue;
            if (id == protocol::PacketIds::ChangeDimension) {
                if (auto targetDim = mCapture.extractPacketDimension(id, payload))
                    beginDimensionTransitionStagingLocked(*targetDim);
            }
            if (!mCapture.filterObservedPacket(id, payload, entry.serializationMode, *session)) continue;
            observePacketForSession(entry.generation, id, std::move(payload), entry.serializationMode);
        }
    }
}

void Recorder::onTick(game::TickSample const& tick) {
    if (mShutdown) return;
    if (tick.guard != mGuard) onSessionChanged(mHost.clientSession().sessionState());
    int delta = 1;
    {
        std::lock_guard lock(mIngressMutex);
        if (tick.guard != mGuard || !tick.guard.sessionId || (mLastTick && tick.tickIndex <= *mLastTick)) return;
        if (mLastTick)
            delta = static_cast<int>(std::min<uint64_t>(tick.tickIndex - *mLastTick, kMaxPendingCatchupTicks));
    }
    drainIngress({}, tick.tickIndex);
    if (isRecording() && !isPaused()) mCapture.drainTerrain();
    tickForSession(sessionGeneration(), delta);
}

game::Status Recorder::shutdown() {
    if (mShutdown.exchange(true)) return game::okStatus();
    drainIngress();
    onWorldExited();
    waitForExport();
    mCapture.discardRotationSnapshot();
    mCapture.cancelThumbnailCapture(0);
    return game::okStatus();
}
uint64_t Recorder::sessionGeneration() const noexcept { return mSessionGeneration.load(std::memory_order_acquire); }

bool Recorder::isRecordingSession(uint64_t generation) const noexcept {
    return mState.load(std::memory_order_acquire) == State::Recording && sessionGeneration() == generation;
}

void Recorder::transitionSessionLocked(State state) {
    std::lock_guard ingress(mIngressMutex);
    mAdmissionOverride.reset();
    std::lock_guard lock(mSessionCommitMutex);
    mSessionGeneration.fetch_add(1, std::memory_order_acq_rel);
    mState.store(state, std::memory_order_release);
}

bool Recorder::startRecording(std::string* error) {
    auto const state = mHost.clientSession().sessionState();
    if (!mGuard.sessionId) onSessionChanged(state);
    std::lock_guard opLock(mOpMutex);
    if (mShutdown) {
        setOptionalError(error, "Recorder shut down");
        return false;
    }

    drainIngress();

    if (mState.load(std::memory_order_acquire) != State::Idle || mSaving.load(std::memory_order_acquire)) {
        setOptionalError(error, "Recording is already active");
        return false;
    }
    auto const snapshot = mHost.clientSession().capabilities();
    bool       ready    = true;
    for (auto const* capability :
         {&snapshot.clientTick, &snapshot.packetCapture, &snapshot.packetCodec, &snapshot.worldSnapshot}) {
        if (capability->available) continue;
        auto message = std::format(
            "Recorder: version={} primitive={} reason={}",
            capability->version,
            capability->primitive,
            capability->reason
        );
        log::error(mHost.context(), message);
        if (ready) setOptionalError(error, std::move(message));
        ready = false;
    }
    if (!ready) return false;
    mCapture.cancelThumbnailCapture(0);

    if (state.replayPreview) {
        setOptionalError(error, "Cannot start recording during replay mode");
        return false;
    }

    if (hasPendingRecording()) {
        waitForExport();
    }
    if (mHasPendingRecording.load(std::memory_order_acquire)) {
        std::string pendingErr;
        if (!savePendingRecordingImpl({}, nullptr, &pendingErr)) {
            log::error(
                mHost.context(),
                std::format("Recorder: unable to save the finished recording before starting a new one: {}", pendingErr)
            );
            setOptionalError(
                error,
                pendingErr.empty() ? "Unable to save pending recording before starting a new one" : pendingErr
            );
            return false;
        }
        log::info(mHost.context(), "Recorder: saved unnamed finished recording before starting a new one");
    }

    auto const caps = WorldCapture::capabilitiesFrom(snapshot);
    if (caps.requireInWorldToStart && !state.inWorld && !state.inServer) {
        setOptionalError(error, "Recording requires a local player in world");
        return false;
    }

    std::string const displayName     = formatTimestampName();
    std::string       worldName       = state.worldName;
    std::string const gameVersion     = mHost.system().gameVersion();
    int               protocolVersion = mHost.system().protocolVersion();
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
        mLocalView.configureRate(configuration::clampLocalPlayerUpdatesPerSecond(state.localViewSampleRate));

        mActiveSessionIdentity.sessionId             = mNextSessionId.fetch_add(1, std::memory_order_relaxed) + 1;
        mActiveSessionIdentity.localPlayerTargetUuid = generateTargetUuid(mTargetUuidGenerator);
        mCapture.onRecordingStarted(state, mActiveSessionIdentity);
        transitionSessionLocked(State::Recording);

        CaptureTickScope tick{mCapture};
        if (caps.passivePacketCache && tryWriteInitialSnapshotLocked() == RecordingSnapshotStatus::Failed) {
            std::string const errText = mLastError.empty() ? "Failed to seed initial replay snapshot" : mLastError;
            setOptionalError(error, errText);
            return false;
        }
    }


    log::info(
        mHost.context(),
        std::format("Recorder: started recording name={} passive_packet_cache={}", displayName, caps.passivePacketCache)
    );
    return true;
}

bool Recorder::pause() {
    std::lock_guard opLock(mOpMutex);
    if (mState != State::Recording) return false;
    drainIngress(game::PacketCaptureMode::Paused);
    {
        std::lock_guard lock(mMutex);
        if (mState.load(std::memory_order_acquire) != State::Recording) {
            return false;
        }
        {
            std::lock_guard intake(mIngressMutex);
            mState.store(State::Paused, std::memory_order_release);
            mAdmissionOverride.reset();
        }
    }
    return true;
}

bool Recorder::resume() {
    std::lock_guard opLock(mOpMutex);
    if (mState != State::Paused) return false;
    drainIngress(game::PacketCaptureMode::Recording);
    {
        std::lock_guard lock(mMutex);
        if (mState.load(std::memory_order_acquire) != State::Paused) {
            return false;
        }
        {
            std::lock_guard intake(mIngressMutex);
            mState.store(State::Recording, std::memory_order_release);
            mAdmissionOverride.reset();
        }
    }
    return true;
}

bool Recorder::togglePause() { return isPaused() ? resume() : pause(); }
bool Recorder::stopAndSave(std::filesystem::path* outSavedPath, std::string* error) {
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
            log::error(
                mHost.context(),
                std::format(
                    "Recorder: unsaved replay data left at {}: {}",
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

bool Recorder::finishToPending(std::string* error) {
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

    log::info(mHost.context(), std::format("Recorder: staged pending recording name={}", resolvedName));
    return true;
}

void Recorder::discard() {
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
    log::info(mHost.context(), std::format("Recorder: discarded recording (ticks={})", ticks));
}

bool Recorder::savePendingRecording(std::string_view name) { return savePendingRecording(name, nullptr, nullptr); }

bool Recorder::savePendingRecording(
    std::string_view       customName,
    std::filesystem::path* outSavedPath,
    std::string*           error
) {
    std::lock_guard opLock(mOpMutex);
    return savePendingRecordingImpl(customName, outSavedPath, error);
}

void Recorder::discardPendingRecording() {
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
        log::error(
            mHost.context(),
            std::format(
                "Recorder: failed to delete discarded pending recording {}: {}",
                core::util::pathToUtf8(pendingPath),
                ec.message()
            )
        );
    } else {
        log::info(
            mHost.context(),
            std::format("Recorder: deleted discarded pending recording {}", core::util::pathToUtf8(pendingPath))
        );
    }
}

void Recorder::onWorldExited() {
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
            log::error(
                mHost.context(),
                std::format(
                    "Recorder: failed to auto-save pending recording on world exit (kept at {}): {}",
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
}

void Recorder::waitForExport() {
    if (mExportThread.joinable()) {
        mExportThread.join();
    }
}

void Recorder::notifyDimensionForSession(uint64_t generation, int32_t targetDimensionId) {
    std::lock_guard lock(mMutex);
    if (!isRecordingSession(generation)) {
        return;
    }
    beginDimensionTransitionStagingLocked(targetDimensionId);
}

// drainIngress holds mMutex and has already filtered and remapped the payload using its batch session.
void Recorder::observePacketForSession(
    uint64_t generation, uint16_t packetId, std::string payload, std::optional<uint32_t> /*serializationMode*/
) {
    if (!isRecordingSession(generation)) return;
    if (mDimensionTransitionStaging.active()) {
        auto const dim = mCapture.extractPacketDimension(packetId, payload);
        if (!dim || *dim == mDimensionTransitionStaging.targetDimensionId()) {
            (void)mDimensionTransitionStaging.stagePacket(core::format::SerializedPacket{packetId, std::move(payload)});
            return;
        }
    }
    mPendingObservedPackets.push_back(core::format::SerializedPacket{packetId, std::move(payload)});
}

void Recorder::tickForSession(uint64_t generation, int tickDelta) {
    if (mState.load(std::memory_order_acquire) != State::Recording) {
        return;
    }

    std::lock_guard lock(mMutex);
    if (!isRecordingSession(generation) || !mArchiveWriter) {
        return;
    }
    endTickLocked(false, tickDelta);
}

template <typename... Args>
void Recorder::recordSoundForSession(uint64_t generation, Args... args) {
    if (!isRecordingSession(generation)) {
        return;
    }
    mMemorySounds.record(args..., [this, generation] { return isRecordingSession(generation); });
}

bool Recorder::recordModData(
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


void Recorder::recordLocalViewForSession(uint64_t generation, float alpha) {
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

bool Recorder::isReplayMode() const { return mHost.clientSession().sessionState().replayPreview; }

bool Recorder::isActive() const noexcept { return isRecording(); }

bool Recorder::isRecording() const noexcept {
    auto const state = mState.load(std::memory_order_acquire);
    return state == State::Recording || state == State::Paused;
}

bool Recorder::isPaused() const noexcept { return mState.load(std::memory_order_acquire) == State::Paused; }

bool Recorder::isThumbnailPending() const noexcept {
    if (mState.load(std::memory_order_acquire) != State::Recording) {
        return false;
    }
    if (mThumbnailCaptureRequested.load(std::memory_order_acquire)) {
        return mRecordedTicks.load(std::memory_order_acquire)
             < mThumbnailRequestTick.load(std::memory_order_acquire) + THUMBNAIL_SETTLE_TICKS;
    }
    // Once requests start, the tick path checks for a late provider on each retry.
    return mCapture.hasThumbnailProvider(mRecordedTicks.load(std::memory_order_acquire) < THUMBNAIL_CAPTURE_TICKS);
}

bool Recorder::hasPendingRecording() const noexcept { return mHasPendingRecording.load(std::memory_order_acquire); }

std::string Recorder::pendingRecordingName() const {
    std::lock_guard lock(mMutex);
    return mPendingRecordingName;
}

int Recorder::recordedTicks() const noexcept { return mRecordedTicks.load(std::memory_order_acquire); }

int64_t Recorder::getCurrentTick() const noexcept {
    return static_cast<int64_t>(mRecordedTicks.load(std::memory_order_acquire));
}

uint64_t Recorder::recordedPacketCount() const noexcept { return mRecordedPacketCount.load(std::memory_order_acquire); }

std::filesystem::path Recorder::lastSavedPath() const {
    std::lock_guard lock(mMutex);
    return mLastSavedPath;
}

RecordingSessionIdentity Recorder::activeSessionIdentity() const {
    std::lock_guard lock(mMutex);
    return mActiveSessionIdentity;
}

RecordingExportStatus Recorder::exportStatus() const {
    std::lock_guard lock(mMutex);
    return mExportStatus;
}

DimensionTransitionStagingStats Recorder::dimensionTransitionStats() const {
    std::lock_guard lock(mMutex);
    return mDimensionTransitionStaging.stats();
}

int Recorder::pendingCatchupTicks() const noexcept {
    std::lock_guard lock(mMutex);
    return mPendingCatchupTicks;
}

bool Recorder::closeRecording(std::string* error) {
    if (isRecording()) drainIngress(game::PacketCaptureMode::Off);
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
        log::debug(
            mHost.context(),
            std::format(
                "Recorder: local view samples rate={} ticks={}/{} samples={}",
                mLocalView.sampleRate(),
                mLocalView.recordedTicks(),
                mRecordedTicks.load(std::memory_order_relaxed),
                mLocalView.recordedSamples()
            )
        );
    }

    return true;
}

std::filesystem::path Recorder::finishSaver(std::string* error) {
    std::unique_ptr<core::format::AsyncArchiveWriter> writer;
    uint64_t                                          sessionId;
    bool                                              thumbnailRequested = false;

    {
        std::lock_guard lock(mMutex);
        sessionId = mActiveSessionIdentity.sessionId;
        if (!mArchiveWriter) {
            mCapture.cancelThumbnailCapture(sessionId);
            mAwaitingCommit.reset();
            mSnapshotWritten.reset();
            mActiveSessionIdentity = {};
            {
                std::lock_guard intake(mIngressMutex);
                mState.store(State::Idle, std::memory_order_release);
            }
            setOptionalError(error, "Replay saver is not initialized");
            return {};
        }
        mSaving.store(true, std::memory_order_release);
        writer             = std::move(mArchiveWriter);
        thumbnailRequested = mThumbnailCaptureRequested.load(std::memory_order_acquire);
    }

    struct CancelThumbnail {
        WorldCapture& capture;
        uint64_t      id;
        ~CancelThumbnail() { capture.cancelThumbnailCapture(id); }
    } cancelThumbnail{mCapture, sessionId};

    auto                       replayPath = writer->finish();
    std::optional<std::string> saverError = writer->error();
    if (!saverError && !replayPath.empty() && mAwaitingCommit && mSnapshotWritten->load(std::memory_order_acquire)
        && mSnapshotGuard == mHost.clientSession().sessionState().guard)
        mCapture.onChunkSnapshotCommitted(*mAwaitingCommit);
    writer.reset();

    clearMemorySounds();
    clearModData();

    {
        std::lock_guard lock(mMutex);
        {
            std::lock_guard intake(mIngressMutex);
            mState.store(State::Idle, std::memory_order_release);
        }
        mAwaitingCommit.reset();
        mSnapshotWritten.reset();
        mActiveSessionIdentity = {};
        mSaving.store(false, std::memory_order_release);
    }

    mCapture.onRecordingStopped();

    if (saverError.has_value() || replayPath.empty()) {
        mCapture.onPendingRecordingDiscarded();
        std::string const errText = saverError.value_or("The replay saver did not return a staging path");
        log::error(mHost.context(), std::format("Recorder: failed to finish staging archive: {}", errText));
        setOptionalError(error, errText);
        return {};
    }

    if (thumbnailRequested && sessionId != 0 && mCapture.hasThumbnailProvider()) {
        std::filesystem::path const iconPath = replayPath / "icon.png";
        if (!mCapture.saveCapturedThumbnailPng(sessionId, iconPath)) {
            log::warn(
                mHost.context(),
                std::format("Recorder: unable to save replay thumbnail for {}", core::util::pathToUtf8(replayPath))
            );
        }
    }

    return replayPath;
}

bool Recorder::exportRecording(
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
        log::error(
            mHost.context(),
            std::format("Recorder: failed to export {}: {}", core::util::pathToUtf8(stagingDir), message)
        );
        setOptionalError(error, std::move(message));
        return false;
    };

    try {
        if (replayDir.empty()) {
            auto const paths = mHost.system().storagePaths();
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
                log::info(
                    mHost.context(),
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

bool Recorder::savePendingRecordingImpl(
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

void Recorder::beginDimensionTransitionStagingLocked(int32_t targetDimensionId) {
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

void Recorder::abortDimensionTransitionStagingLocked(bool isClose) {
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

void Recorder::advanceDimensionTransitionTimeoutLocked(int tickDelta) {
    if (!mDimensionTransitionStaging.active()) {
        return;
    }
    int32_t const targetDim = mDimensionTransitionStaging.targetDimensionId();
    if (mDimensionTransitionStaging.advanceTickAndCheckTimeout(std::clamp(tickDelta, 1, 20))) {
        log::warn(
            mHost.context(),
            std::format(
                "Recorder: dimension transition staging to dimension {} timed out; discarding staged packets",
                targetDim
            )
        );
        mDimensionTransitionPending.store(false, std::memory_order_release);
        mDimensionTransitionTargetId.store(0, std::memory_order_release);
        mCapture.abortDimensionTransitionStaging();
    }
}

void Recorder::endTickLocked(bool close, int tickDelta) {
    pollSnapshotCommitLocked();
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
    if (close || mRecordingDimension) currentDim = mCapture.currentDimension();
    if (mRecordingDimension.has_value()) {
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

    // The dimension read requires a live world on the game thread. Exit can arrive after teardown.
    if (close && currentDim.valid) mCapture.drainTerrain(/*finish=*/true);
    advanceLogicalTicksLocked(close, tickDelta);
}

void Recorder::advanceLogicalTicksLocked(bool close, int tickDelta) {
    if (close) {
        CaptureTickScope tick{mCapture};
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
        CaptureTickScope tick{mCapture};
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
            if (!mRotationInProgress && !mAwaitingCommit) {
                std::string launchErr;
                if (mCapture.beginRotationSnapshot(&launchErr)) {
                    mRotationInProgress = true;
                } else if (!launchErr.empty()) {
                    log::error(mHost.context(), std::format("Recorder: replay snapshot launch failed: {}", launchErr));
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
                auto       rotationBundle = mCapture.stepRotationSnapshot(false);
                auto&      stepErr        = rotationBundle.error;
                auto const status         = rotationBundle.status;
                if (status == RecordingSnapshotStatus::Failed) {
                    mRotationInProgress = false;
                    std::string const reason =
                        stepErr.empty() ? "Unable to prepare the replay chunk snapshot" : std::move(stepErr);
                    log::error(mHost.context(), std::format("Recorder: replay snapshot capture failed: {}", reason));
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
                        || !commitChunkSnapshotLocked(std::move(rotationBundle))) {
                        return;
                    }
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

RecordingSnapshotStatus Recorder::tryWriteInitialSnapshotLocked() {
    if (!mNeedsInitialSnapshot.load(std::memory_order_acquire)) {
        return RecordingSnapshotStatus::Ready;
    }

    bool const finishNow = (mState.load(std::memory_order_acquire) == State::Closing);
    auto       bundle    = mCapture.stepInitialSnapshot(finishNow, mPendingDimensionSnapshot);
    auto&      stepErr   = bundle.error;
    auto const status    = bundle.status;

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
        log::error(mHost.context(), std::format("Recorder: initial snapshot capture failed: {}", reason));
        failRecordingLocked(reason);
        return RecordingSnapshotStatus::Failed;
    }

    log::info(
        mHost.context(),
        std::format(
            "Recorder: initial snapshot ready finishNow={} persistentChunks={} levelChunks={} subChunks={} entities={} pendingDim={} needsInit={}",
            finishNow,
            bundle.persistentChunks.size(),
            bundle.levelChunkPackets.size(),
            bundle.subChunkPackets.size(),
            bundle.entityPackets.size(),
            mPendingDimensionSnapshot,
            mNeedsInitialSnapshot.load(std::memory_order_acquire)
        )
    );

    if (mPendingDimensionSnapshot) {
        mCurrentChunkForcePlaySnapshot = true;
        mPendingDimensionSnapshot      = false;
    }

    if (!commitChunkSnapshotLocked(std::move(bundle))) {
        return RecordingSnapshotStatus::Failed;
    }
    return RecordingSnapshotStatus::Ready;
}

bool Recorder::writeInitialSnapshotIfNeededLocked() {
    return tryWriteInitialSnapshotLocked() == RecordingSnapshotStatus::Ready;
}

bool Recorder::writeSnapshotBundleLocked(RecordingSnapshotBundle&& bundle) {
    if (!mArchiveWriter) {
        failRecordingLocked("Replay saver is not initialized while writing a snapshot");
        return false;
    }

    auto& context = bundle.context;
    context.degradedDimensionRange = context.degradedDimensionRange || bundle.degradedDimensionRange;
    context.cameraOffsetX          = finiteOrZero(context.cameraOffsetX);
    context.cameraOffsetY          = finiteOrZero(context.cameraOffsetY);
    context.cameraOffsetZ          = finiteOrZero(context.cameraOffsetZ);
    context.fov                    = finiteOrZero(context.fov);
    context.viewX                  = finiteOrZero(context.viewX);
    context.viewY                  = finiteOrZero(context.viewY);
    context.viewZ                  = finiteOrZero(context.viewZ);
    context.viewYaw                = finiteOrZero(context.viewYaw);
    context.viewPitch              = finiteOrZero(context.viewPitch);

    if (!mArchiveWriter->submit([context = std::move(context)](core::format::PlaybackChunkWriter& writer) {
            writer.startSnapshot();
            writer.writeSnapshotContext(context);
        })) {
        failRecordingLocked(mArchiveWriter->error().value_or("Unable to queue the replay snapshot context"));
        return false;
    }

    if (!bundle.configurationPackets.empty()) {
        if (!mArchiveWriter->writeConfigurationPackets(std::move(bundle.configurationPackets))) {
            failRecordingLocked(
                mArchiveWriter->error().value_or("Unable to queue replay snapshot configuration packets")
            );
            return false;
        }
    }

    if (!bundle.localPlayerPayload.has_value() || bundle.localPlayerPayload->empty()) {
        failRecordingLocked("Recorded local player snapshot data is unavailable");
        return false;
    }
    if (!mArchiveWriter->submit([payload = std::move(*bundle.localPlayerPayload)](auto& writer) {
            writer.writeCreateLocalPlayer(payload);
        })) {
        failRecordingLocked(mArchiveWriter->error().value_or("Unable to queue the recorded local player snapshot"));
        return false;
    }

    if (!bundle.persistentChunks.empty()) {
        bool const queued = mArchiveWriter->writePersistentChunks(std::move(bundle.persistentChunks));
        if (!queued) {
            failRecordingLocked(mArchiveWriter->error().value_or("Unable to queue replay snapshot persistent chunks"));
            return false;
        }
    }

    auto gamePackets = std::move(bundle.levelChunkPackets);
    gamePackets.reserve(gamePackets.size() + bundle.subChunkPackets.size() + bundle.entityPackets.size());
    auto appendPackets = [&gamePackets](auto& src) {
        gamePackets.insert(gamePackets.end(), std::make_move_iterator(src.begin()), std::make_move_iterator(src.end()));
    };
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

    mSnapshotWritten = std::make_shared<std::atomic<bool>>(false);
    if (!mArchiveWriter->submit([written = mSnapshotWritten](core::format::PlaybackChunkWriter& writer) {
            writer.endSnapshot();
            written->store(true, std::memory_order_release);
        })) {
        failRecordingLocked(mArchiveWriter->error().value_or("Unable to queue the replay snapshot footer"));
        return false;
    }
    return true;
}

bool Recorder::commitChunkSnapshotLocked(WorldSnapshotStepResult&& bundle) {
    int32_t worldDefaultGameType = 0;
    for (auto const& packet : bundle.configurationPackets) {
        if (packet.packetId != protocol::PacketIds::StartGame) continue;
        protocol::StartGameEnvironmentValues env{};
        if (protocol::parseStartGameEnvironment(packet.payload, env)
            && protocol::isExplicitPlayerGameType(env.worldDefaultGameType)) {
            worldDefaultGameType = env.worldDefaultGameType;
        } else if (auto const start = protocol::parseStartGameIdentity(packet.payload);
                   start && protocol::isExplicitPlayerGameType(start->gameType)) {
            worldDefaultGameType = start->gameType;
        }
    }
    // Use the mode captured with the spawn, even if the live player has changed mode since then.
    int32_t recordedGameType = worldDefaultGameType;
    for (auto const& packet : bundle.entityPackets) {
        if (packet.packetId != protocol::PacketIds::UpdatePlayerGameType) continue;
        int64_t    target{};
        auto const mode = protocol::extractUpdatePlayerGameType(packet.payload, &target);
        if (mode && target == protocol::kRecordedPlayerUniqueId) recordedGameType = *mode;
    }
    // The deferred commit only needs the snapshot identity once the writer owns the payloads.
    auto const generation  = bundle.generation;
    auto const status      = bundle.status;
    auto const dimensionId = bundle.dimensionId;
    if (!writeSnapshotBundleLocked(std::move(bundle))) return false;

    mRecordedWorldDefaultGameType = worldDefaultGameType;
    mLastRecordedGameType         = recordedGameType;
    mNeedsInitialSnapshot.store(false, std::memory_order_release);
    mHasOpenChunk.store(true, std::memory_order_release);
    mOpenChunkHasData = true;
    mSnapshotFailure.clear();
    if (!mRecordingDimension.has_value()) {
        mRecordingDimension = dimensionId;
    }
    mSnapshotGuard      = mHost.clientSession().sessionState().guard;
    auto& pending       = mAwaitingCommit.emplace();
    pending.generation  = generation;
    pending.status      = status;
    pending.dimensionId = dimensionId;
    pollSnapshotCommitLocked();
    return true;
}
void Recorder::pollSnapshotCommitLocked() {
    if (!mAwaitingCommit || !mSnapshotWritten->load(std::memory_order_acquire)) return;
    if (mSnapshotGuard == mHost.clientSession().sessionState().guard && mArchiveWriter && !mArchiveWriter->hasError())
        mCapture.onChunkSnapshotCommitted(*mAwaitingCommit);
    mAwaitingCommit.reset();
    mSnapshotWritten.reset();
}
bool Recorder::flushCaptureDeltaLocked(bool packetsOnly, LivePoseSample const* pinnedPose) {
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
        mCapture.collectTickStateDelta(delta, pinnedPose);
    }

    if (!delta.failure.empty()) {
        failRecordingLocked(delta.failure);
        return false;
    }

    if (!packetsOnly) {
        auto const session = mHost.clientSession().sessionState();
        if (session.guard == mSnapshotGuard && session.playerAvailable) {
            auto const mode = protocol::resolvePlayerGameType(session.gameType, mRecordedWorldDefaultGameType);
            if (mode != mLastRecordedGameType) {
                delta.packets.push_back({
                    protocol::PacketIds::UpdatePlayerGameType,
                    protocol::encodeUpdatePlayerGameType(mode, protocol::kRecordedPlayerUniqueId)
                });
                mLastRecordedGameType = mode;
            }
        }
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

bool Recorder::flushMemorySoundsLocked() {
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

void Recorder::clearMemorySounds() { mMemorySounds.clear(); }

bool Recorder::flushModDataLocked() {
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

void Recorder::clearModData() { mModData.clear(); }

bool Recorder::writeLocalViewSamplesLocked() {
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

void Recorder::discardLocalViewFrames() { mLocalView.discardFrames(); }

bool Recorder::writeTickBoundaryLocked() {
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
        && mCapture.requestThumbnailCapture(mActiveSessionIdentity.sessionId)) {
        mThumbnailRequestTick.store(writtenTicks, std::memory_order_release);
        mThumbnailCaptureRequested.store(true, std::memory_order_release);
    }
    return true;
}

bool Recorder::finishCurrentChunkLocked(bool close) {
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

void Recorder::failRecordingLocked(std::string_view reason) {
    mLastError.assign(reason);
    mExportStatus = {
        RecordingExportState::Failed,
        {},
        mArchiveWriter ? mArchiveWriter->recordPath() : std::filesystem::path{},
        mLastError
    };
    log::error(mHost.context(), std::format("Recorder: recording failed: {}", reason));
    mCapture.onRecordingFailed(reason);
    abortRecordingLocked(/*discardStaging=*/false);
}

void Recorder::abortRecordingLocked(bool discardStaging) {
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

void Recorder::clearPendingStateLocked() {
    mPendingRecordPath.clear();
    mPendingRecordingName.clear();
    mHasPendingRecording.store(false, std::memory_order_release);
}

void Recorder::resetActiveRecordingStateLocked() {
    mAwaitingCommit.reset();
    mSnapshotWritten.reset();
    mActiveSessionIdentity = {};
    {
        std::lock_guard intake(mIngressMutex);
        mState.store(State::Idle, std::memory_order_release);
    }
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

void Recorder::logRecordedGamePacketSummaryLocked() const {
    auto count = [this](uint16_t packetId) {
        auto const it = mRecordedGamePacketCounts.find(static_cast<int32_t>(packetId));
        return it == mRecordedGamePacketCounts.end() ? uint64_t{} : it->second;
    };
    log::debug(
        mHost.context(),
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

} // namespace playback::core::recording
