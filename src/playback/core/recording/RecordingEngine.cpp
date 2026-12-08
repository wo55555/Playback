#include "playback/core/recording/RecordingEngine.h"

#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/format/PlaybackMeta.h"
#include "playback/core/protocol/BedrockWireCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/util/PathUtf8.h"
#include "playback/packet/PacketLifecycle.h"
#include "playback/ports/PlatformHost.h"
#include "playback/ports/ZipArchive.h"
#include "playback/utils/PathUtils.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <ctime>
#include <iomanip>
#include <span>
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

[[nodiscard]] std::filesystem::path makeUniquePendingPath(std::filesystem::path const& dir) {
    std::string const base = ".pending_" + makeRecordingName();
    std::error_code   ec;
    auto              candidate = dir / core::util::utf8ToPath(base + ".playback");
    if (!std::filesystem::exists(candidate, ec)) {
        return candidate;
    }
    for (int suffix = 2; suffix < 1000; ++suffix) {
        candidate = dir / core::util::utf8ToPath(base + "_" + std::to_string(suffix) + ".playback");
        ec.clear();
        if (!std::filesystem::exists(candidate, ec)) {
            return candidate;
        }
    }
    return candidate;
}

[[nodiscard]] std::string sanitizePendingReplayName(std::string_view input) {
    auto const first = input.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) {
        return {};
    }
    auto const             last    = input.find_last_not_of(" \t\r\n");
    std::string_view const trimmed = input.substr(first, last - first + 1);

    std::string result;
    result.reserve(trimmed.size());
    for (char ch : trimmed) {
        auto const byte = static_cast<unsigned char>(ch);
        if (byte < 32 || byte == 127) {
            continue;
        }
        switch (ch) {
        case '/':
        case '\\':
        case ':':
        case '*':
        case '?':
        case '"':
        case '<':
        case '>':
        case '|':
            continue;
        default:
            result.push_back(ch);
            break;
        }
    }
    while (!result.empty() && (result.back() == '.' || result.back() == ' ')) {
        result.pop_back();
    }
    auto const lead = result.find_first_not_of(" \t.");
    if (lead == std::string::npos) {
        return {};
    }
    if (lead > 0) {
        result.erase(0, lead);
    }
    return result;
}

void setOptionalError(std::string* error, std::string message) {
    if (error != nullptr) {
        *error = std::move(message);
    }
}

[[nodiscard]] bool isGameVersionAtLeast26_60(std::string_view version) noexcept {
    if (version.empty()) {
        return true;
    }
    auto parsePart = [](std::string_view& sv, int& out) noexcept {
        if (sv.empty()) {
            return false;
        }
        auto const dotPos = sv.find('.');
        auto const token  = (dotPos == std::string_view::npos) ? sv : sv.substr(0, dotPos);
        if (token.empty()) {
            return false;
        }
        auto const* begin    = token.data();
        auto const* end      = begin + token.size();
        auto const [ptr, ec] = std::from_chars(begin, end, out);
        if (ec != std::errc{} || ptr != end) {
            return false;
        }
        if (dotPos == std::string_view::npos) {
            sv = {};
        } else {
            sv.remove_prefix(dotPos + 1);
        }
        return true;
    };

    int major = 0;
    int minor = 0;
    int patch = 0;
    if (!parsePart(version, major) || !parsePart(version, minor) || !parsePart(version, patch)) {
        return true;
    }
    if (major != 1) {
        return major > 1;
    }
    if (minor != 26) {
        return minor > 26;
    }
    return patch >= 60;
}

} // namespace

RecordingEngine::RecordingEngine(ports::IGameRuntime& runtime, std::filesystem::path replaysDirOverride)
: mRuntime(runtime),
  mAlive(std::make_shared<std::atomic<bool>>(true)),
  mReplaysDirOverride(std::move(replaysDirOverride)) {}

RecordingEngine::~RecordingEngine() { mAlive->store(false, std::memory_order_release); }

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
    std::lock_guard opLock(mOpMutex);
    if (mHasPendingRecording.load(std::memory_order_acquire)) {
        std::string pendingErr;
        if (!savePendingRecordingImpl({}, nullptr, &pendingErr)) {
            ports::logError("RecordingEngine: failed to auto-save pending recording before start: {}", pendingErr);
            std::lock_guard lock(mMutex);
            clearPendingStateLocked();
        }
    }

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

        auto const& startGame     = mPassiveCache.startGameIdentity();
        auto const& localIdentity = mPassiveCache.localPlayerIdentity();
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
        spec.uuid      = core::protocol::kSyntheticRecordedPlayerUuid;
        spec.name      = (localIdentity.has_value() && !localIdentity->name.empty()) ? localIdentity->name : "Player";
        spec.runtimeId = core::protocol::kRecordedPlayerRuntimeId;
        spec.uniqueId  = core::protocol::kRecordedPlayerUniqueId;
        spec.x         = poseX;
        spec.y         = poseY;
        spec.z         = poseZ;
        spec.pitch     = posePitch;
        spec.yaw       = poseYaw;
        spec.headYaw   = poseYaw;
        spec.gameType  = startGame.has_value() ? startGame->gameType : 0;
        spec.includePassengerOfBlockOptional = isGameVersionAtLeast26_60(gameVersion);
        mArchiveWriter.recordCreateLocalPlayer(core::protocol::encodeMinimalAddPlayer(spec));

        mHasLastRecordedMove        = false;
        mLastRecordedMove           = {};
        mTicksSinceLastRecordedMove = 0;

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
    std::lock_guard opLock(mOpMutex);
    return stopAndFinalizeArchive(false, outSavedPath, error);
}

bool RecordingEngine::finishToPending(std::string* error) {
    std::lock_guard opLock(mOpMutex);
    if (mHasPendingRecording.load(std::memory_order_acquire)) {
        setOptionalError(error, "A pending recording is already waiting");
        return false;
    }
    return stopAndFinalizeArchive(true, nullptr, error);
}

bool RecordingEngine::savePendingRecording(
    std::string_view       customName,
    std::filesystem::path* outSavedPath,
    std::string*           error
) {
    std::lock_guard opLock(mOpMutex);
    return savePendingRecordingImpl(customName, outSavedPath, error);
}

bool RecordingEngine::discardPendingRecording() {
    std::lock_guard       opLock(mOpMutex);
    std::filesystem::path pendingPath;
    {
        std::lock_guard lock(mMutex);
        if (!mHasPendingRecording.load(std::memory_order_acquire) || mPendingRecordPath.empty()) {
            clearPendingStateLocked();
            return false;
        }
        pendingPath = mPendingRecordPath;
        clearPendingStateLocked();
    }

    std::error_code ec;
    std::filesystem::remove(pendingPath, ec);
    if (ec) {
        ports::logWarn(
            "RecordingEngine: failed to delete discarded pending recording {}: {}",
            core::util::pathToUtf8(pendingPath),
            ec.message()
        );
    } else {
        ports::logInfo("RecordingEngine: discarded pending recording path={}", core::util::pathToUtf8(pendingPath));
    }
    return true;
}

void RecordingEngine::onWorldExited() {
    std::lock_guard opLock(mOpMutex);
    if (mHasPendingRecording.load(std::memory_order_acquire)) {
        std::string saveErr;
        if (!savePendingRecordingImpl({}, nullptr, &saveErr)) {
            ports::logError("RecordingEngine: failed to auto-save pending recording on world exit: {}", saveErr);
            std::lock_guard lock(mMutex);
            clearPendingStateLocked();
        }
    }
    if (mRecording.load(std::memory_order_acquire)) {
        std::string saveErr;
        (void)stopAndFinalizeArchive(false, nullptr, &saveErr);
    }
    {
        std::lock_guard lock(mMutex);
        mPassiveCache.clear();
        mPassiveCacheNonEmpty.store(false, std::memory_order_release);
    }
    restorePassiveCaptureState();
}

bool RecordingEngine::stopAndFinalizeArchive(bool asPending, std::filesystem::path* outPath, std::string* error) {
    ThumbnailPngCaptureFn thumbnailFn;
    std::string           displayName;
    std::filesystem::path outDir;
    {
        std::lock_guard lock(mMutex);
        if (!mRecording.load(std::memory_order_acquire) || mSaving.load(std::memory_order_acquire)) {
            setOptionalError(error, "No active recording");
            return false;
        }
        if (asPending && mHasPendingRecording.load(std::memory_order_acquire)) {
            setOptionalError(error, "A pending recording is already waiting");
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
    std::string const           resolvedName = displayName.empty() ? makeRecordingName() : displayName;
    std::filesystem::path const outputPath =
        asPending ? makeUniquePendingPath(outDir) : makeUniquePlaybackPath(outDir, resolvedName);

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

        resetActiveRecordingStateLocked();
        if (saved) {
            if (asPending) {
                mPendingRecordPath    = outputPath;
                mPendingRecordingName = resolvedName;
                mHasPendingRecording.store(true, std::memory_order_release);
            } else {
                mLastSavedPath = outputPath;
            }
        }
        mSaving.store(false, std::memory_order_release);
    }

    restorePassiveCaptureState();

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
        "RecordingEngine: {} .playback path={} ticks={} packets={} levelChunks={} subChunks={}",
        asPending ? "staged pending" : "saved",
        core::util::pathToUtf8(outputPath),
        ticks,
        static_cast<unsigned long long>(packets),
        levelChunks,
        subChunks
    );
    if (outPath != nullptr) {
        *outPath = outputPath;
    }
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

    std::string finalName = sanitizePendingReplayName(customName);
    if (finalName.empty()) {
        finalName = defaultName.empty() ? makeRecordingName() : defaultName;
    }

    std::string readErr;
    auto const  originalMetaJson = ports::zipArchive().readEntry(pendingPath, "metadata.json", 1024 * 1024, &readErr);
    if (!originalMetaJson.has_value()) {
        std::string const errText = readErr.empty() ? "Failed to read pending metadata.json" : readErr;
        ports::logError(
            "RecordingEngine: failed to read pending metadata path={}: {}",
            core::util::pathToUtf8(pendingPath),
            errText
        );
        setOptionalError(error, errText);
        return false;
    }

    bool metadataUpdated = false;
    try {
        auto meta = core::format::PlaybackMeta::fromJson(*originalMetaJson);
        if (meta.name != finalName) {
            meta.name                     = finalName;
            std::string const updatedJson = meta.toJson();
            std::string       zipErr;
            if (!ports::zipArchive().replaceEntry(pendingPath, "metadata.json", updatedJson, zipErr)) {
                std::string const errText = zipErr.empty() ? "Failed to update pending metadata.json" : zipErr;
                ports::logError(
                    "RecordingEngine: failed to update pending metadata path={}: {}",
                    core::util::pathToUtf8(pendingPath),
                    errText
                );
                setOptionalError(error, errText);
                return false;
            }
            metadataUpdated = true;
        }
    } catch (std::exception const& e) {
        ports::logError(
            "RecordingEngine: failed to parse pending metadata path={}: {}",
            core::util::pathToUtf8(pendingPath),
            e.what()
        );
        setOptionalError(error, e.what());
        return false;
    }

    std::filesystem::path const pendingDir = pendingPath.parent_path();
    std::filesystem::path const finalPath  = makeUniquePlaybackPath(pendingDir, finalName);

    std::error_code ec;
    std::filesystem::rename(pendingPath, finalPath, ec);
    if (ec) {
        std::error_code copyEc;
        std::filesystem::copy_file(pendingPath, finalPath, std::filesystem::copy_options::overwrite_existing, copyEc);
        if (!copyEc) {
            std::error_code removeEc;
            std::filesystem::remove(pendingPath, removeEc);
            ec.clear();
        } else {
            std::error_code cleanupEc;
            std::filesystem::remove(finalPath, cleanupEc);
        }
    }
    if (ec) {
        if (metadataUpdated) {
            std::string rollbackErr;
            (void)ports::zipArchive().replaceEntry(pendingPath, "metadata.json", *originalMetaJson, rollbackErr);
        }
        std::string const errText = ec.message();
        ports::logError(
            "RecordingEngine: failed to move pending recording {} -> {}: {}",
            core::util::pathToUtf8(pendingPath),
            core::util::pathToUtf8(finalPath),
            errText
        );
        setOptionalError(error, errText);
        return false;
    }

    {
        std::lock_guard lock(mMutex);
        mLastSavedPath = finalPath;
        clearPendingStateLocked();
    }

    ports::logInfo("RecordingEngine: saved pending .playback path={}", core::util::pathToUtf8(finalPath));
    if (outSavedPath != nullptr) {
        *outSavedPath = finalPath;
    }
    return true;
}

void RecordingEngine::restorePassiveCaptureState() {
    bool const wantCapture = mRuntime.capabilities().packetCapture && (mRuntime.isInWorld() || mRuntime.isInServer())
                          && !mSuppressPassiveCapture.load(std::memory_order_acquire);
    if (wantCapture != mPacketCaptureEnabled.load(std::memory_order_acquire)) {
        mRuntime.setPacketCaptureEnabled(wantCapture);
        mPacketCaptureEnabled.store(wantCapture, std::memory_order_release);
    }
}

void RecordingEngine::clearPendingStateLocked() {
    mPendingRecordPath.clear();
    mPendingRecordingName.clear();
    mHasPendingRecording.store(false, std::memory_order_release);
}

void RecordingEngine::resetActiveRecordingStateLocked() {
    mArchiveWriter = core::format::PlaybackArchiveWriter{};
    mCurrentDisplayName.clear();
    mLocalSourceUniqueId.reset();
    mLocalSourceUuid.reset();
    mHasLastRecordedMove        = false;
    mLastRecordedMove           = {};
    mTicksSinceLastRecordedMove = 0;
    mRecordedTicks.store(0, std::memory_order_release);
    mRecordedPacketCount.store(0, std::memory_order_release);
}

bool RecordingEngine::discard() {
    std::lock_guard opLock(mOpMutex);
    int             ticks = 0;
    {
        std::lock_guard lock(mMutex);
        if (!mRecording.load(std::memory_order_acquire) || mSaving.load(std::memory_order_acquire)) {
            return false;
        }
        ticks = mRecordedTicks.load(std::memory_order_acquire);
        mRecording.store(false, std::memory_order_release);
        mPaused.store(false, std::memory_order_release);
        resetActiveRecordingStateLocked();
    }

    restorePassiveCaptureState();

    ports::logInfo("RecordingEngine: discarded recording (ticks={})", ticks);
    return true;
}

void RecordingEngine::onObservedPacket(uint16_t packetId, std::string payload) {
    bool const recording = mRecording.load(std::memory_order_acquire);
    if (!recording) {
        if (mSuppressPassiveCapture.load(std::memory_order_acquire)) {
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

        bool const movedOrRotated = !mHasLastRecordedMove || std::abs(sample.x - mLastRecordedMove.x) > 1e-4f
                                 || std::abs(sample.y - mLastRecordedMove.y) > 1e-4f
                                 || std::abs(sample.z - mLastRecordedMove.z) > 1e-4f
                                 || std::abs(sample.pitch - mLastRecordedMove.pitch) > 1e-4f
                                 || std::abs(sample.yaw - mLastRecordedMove.yaw) > 1e-4f
                                 || std::abs(sample.headYaw - mLastRecordedMove.headYaw) > 1e-4f
                                 || std::abs(sample.bodyYaw - mLastRecordedMove.bodyYaw) > 1e-4f;
        if (movedOrRotated || mTicksSinceLastRecordedMove >= 20) {
            mArchiveWriter.recordMoveEntities(std::span<core::format::EntityMoveSample const>{&sample, 1});
            mLastRecordedMove           = sample;
            mHasLastRecordedMove        = true;
            mTicksSinceLastRecordedMove = 0;
        } else {
            ++mTicksSinceLastRecordedMove;
        }
    }

    int const clampedDelta = std::clamp(tickDelta, 1, 20);
    for (int i = 0; i < clampedDelta; ++i) {
        mArchiveWriter.recordTick();
    }

    mRecordedTicks.store(mArchiveWriter.totalTicks(), std::memory_order_release);
    mRecordedPacketCount.store(static_cast<uint64_t>(mArchiveWriter.recordedPacketCount()), std::memory_order_release);
}

void RecordingEngine::syncPassiveCapture(bool inWorld, bool replayActive) {
    if (replayActive && (isRecording() || hasPendingRecording())) {
        onWorldExited();
    }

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

bool RecordingEngine::hasPendingRecording() const noexcept {
    return mHasPendingRecording.load(std::memory_order_acquire);
}

std::string RecordingEngine::pendingRecordingName() const {
    std::lock_guard lock(mMutex);
    return mPendingRecordingName;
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
