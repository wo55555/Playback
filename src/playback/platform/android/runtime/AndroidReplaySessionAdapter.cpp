#include "playback/platform/android/runtime/AndroidReplaySessionAdapter.h"

#include "playback/core/protocol/PacketIds.h"
#include "playback/core/replay/ReplayTypes.h"
#include "playback/core/ui/TouchJoystickModel.h"
#include "playback/core/util/PathUtf8.h"
#include "playback/keyframe/CameraFollowMath.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/packet/PacketLifecycle.h"
#include "playback/platform/android/runtime/AndroidReplayWorld.h"
#include "playback/platform/common/StbImageCodec.h"
#include "playback/ports/PlatformHost.h"
#include "playback/state/EditorLayoutStore.h"
#include "playback/utils/PathUtils.h"

#include <xxhash.h>

#include <algorithm>
#include <charconv>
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

constexpr size_t kMaxInjectPerFrame    = 96;
constexpr int    kMaxInjectInFlight    = 2;
constexpr int    kMaxTickStepsPerFrame = 16;

[[nodiscard]] bool shouldInjectReplayPacket(uint16_t id, bool isSnapshot) noexcept {
    using namespace core::protocol::PacketIds;
    switch (id) {
    case Disconnect:
    case ResourcePacksInfo:
    case ResourcePackStack:
    case StartGame:
    case ChangeDimension:
    case ShowCredits:
    case Transfer:
    case ShowStoreOffer:
    case ServerSettingsResponse:
    case ShowProfile:
    case CorrectPlayerMovePredictionPacket:
    case ClientboundDataDrivenUIShowScreen:
    case ClientboundDataDrivenUICloseScreen:
        return false;
    case MovePlayer:
        return !isSnapshot;
    default:
        return true;
    }
}

[[nodiscard]] bool isChunkPacketId(uint16_t id) noexcept {
    using namespace core::protocol::PacketIds;
    return id == FullChunkData || id == SubChunkPacket;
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

void computeSafeSpawnAndInitialCamera(
    core::format::PlaybackSnapshotContext const& ctx,
    int32_t&                                     outSpawnX,
    int32_t&                                     outSpawnY,
    int32_t&                                     outSpawnZ,
    keyframe::CameraRenderState&                 outCamera
) noexcept {
    bool const finiteCoords = std::isfinite(ctx.x) && std::isfinite(ctx.y) && std::isfinite(ctx.z);
    bool const nonZero =
        finiteCoords && (std::abs(ctx.x) > 1e-3f || std::abs(ctx.y) > 1e-3f || std::abs(ctx.z) > 1e-3f);
    float const baseX = nonZero ? ctx.x : 0.0f;
    float const baseY = nonZero ? std::clamp(ctx.y, -58.0f, 300.0f) : 80.0f;
    float const baseZ = nonZero ? ctx.z : 0.0f;

    outSpawnX = static_cast<int32_t>(std::llround(baseX));
    outSpawnY = static_cast<int32_t>(std::llround(baseY));
    outSpawnZ = static_cast<int32_t>(std::llround(baseZ));

    float const yaw   = std::isfinite(ctx.yaw) ? ctx.yaw : 0.0f;
    float const pitch = std::clamp(std::isfinite(ctx.pitch) ? ctx.pitch : 0.0f, -89.9f, 89.9f);
    float const fov   = (std::isfinite(ctx.fov) && ctx.fov > 10.0f) ? ctx.fov : 70.0f;
    outCamera         = keyframe::CameraRenderState{baseX, baseY + 1.62f, baseZ, yaw, pitch, 0.0f, fov};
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

    if (bridgeCopy.setPacketRecordCallback) {
        auto alive = mAlive;
        bridgeCopy.setPacketRecordCallback([this, alive = std::move(alive)](uint16_t packetId, std::string payload) {
            if (!alive->load(std::memory_order_acquire)) {
                return;
            }
            onObservedPacket(packetId, std::move(payload));
        });
    }

    bool const captureReady = bridgeCopy.isPacketCaptureReady && bridgeCopy.isPacketCaptureReady();
    bool const inWorld      = bridgeCopy.isInWorld && bridgeCopy.isInWorld();
    bool const inServer     = bridgeCopy.isInServer && bridgeCopy.isInServer();
    if (captureReady && (inWorld || inServer) && bridgeCopy.setRecordingPacketsActive) {
        bridgeCopy.setRecordingPacketsActive(true);
        mPacketCaptureEnabled.store(true, std::memory_order_release);
    }

    sweepOrphanWorldsIfIdle(bridgeCopy);
}

void AndroidReplaySessionAdapter::clearPassiveWorldCache() {
    if (!mPassiveCacheNonEmpty.load(std::memory_order_acquire)) {
        return;
    }
    std::lock_guard lock(mRecordMutex);
    mPassiveCache.clear();
    mPassiveCacheNonEmpty.store(false, std::memory_order_release);
}

void AndroidReplaySessionAdapter::onObservedPacket(uint16_t packetId, std::string payload) {
    bool const recording = mRecording.load(std::memory_order_acquire);
    if (!recording) {
        if (isActive()) {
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

        std::lock_guard lock(mRecordMutex);
        if (mArchiveWriterActive || isActive()) {
            return;
        }

        if (isSetTime) {
            mPassiveCache.latestSetTimePayload = std::move(payload);
            mPassiveCacheNonEmpty.store(true, std::memory_order_release);
            return;
        }

        if (isConfig) {
            if (semantics.startsConfigurationEpoch) {
                mPassiveCache.clear();
            }
            if (semantics.supersedes) {
                uint16_t const supersededId = *semantics.supersedes;
                std::erase_if(mPassiveCache.configPackets, [supersededId](core::format::SerializedPacket const& entry) {
                    return entry.packetId == supersededId;
                });
                mPassiveCache.configPacketIndices.clear();
                for (size_t idx = 0; idx < mPassiveCache.configPackets.size(); ++idx) {
                    mPassiveCache.configPacketIndices.insert_or_assign(mPassiveCache.configPackets[idx].packetId, idx);
                }
            }

            if (auto const existing = mPassiveCache.configPacketIndices.find(packetId);
                existing != mPassiveCache.configPacketIndices.end()) {
                auto& cached = mPassiveCache.configPackets[existing->second];
                if (cached.payload != payload) {
                    if (semantics.keepsSequence()) {
                        if (mPassiveCache.configPackets.size() < PassiveWorldCache::kMaxConfigPackets) {
                            mPassiveCache.configPacketIndices.insert_or_assign(
                                packetId,
                                mPassiveCache.configPackets.size()
                            );
                            mPassiveCache.configPackets.push_back(
                                core::format::SerializedPacket{packetId, std::move(payload)}
                            );
                        }
                    } else {
                        cached.payload = std::move(payload);
                    }
                }
            } else if (mPassiveCache.configPackets.size() < PassiveWorldCache::kMaxConfigPackets) {
                mPassiveCache.configPacketIndices.emplace(packetId, mPassiveCache.configPackets.size());
                mPassiveCache.configPackets.push_back(core::format::SerializedPacket{packetId, std::move(payload)});
            }
            mPassiveCacheNonEmpty.store(!mPassiveCache.empty(), std::memory_order_release);
            return;
        }

        if (payload.size() > PassiveWorldCache::kMaxTotalBytes) {
            return;
        }
        uint64_t const hash = XXH3_64bits(payload.data(), payload.size());
        if (isFullChunk) {
            if (mPassiveCache.fullChunkHashes.contains(hash)) {
                return;
            }
            while (mPassiveCache.fullChunks.size() >= PassiveWorldCache::kMaxFullChunks
                   || (!mPassiveCache.fullChunks.empty()
                       && mPassiveCache.totalChunkBytes() + payload.size() > PassiveWorldCache::kMaxTotalBytes)) {
                auto const& oldest = mPassiveCache.fullChunks.front();
                mPassiveCache.fullChunkHashes.erase(oldest.first);
                mPassiveCache.fullChunkBytes -= oldest.second.size();
                mPassiveCache.fullChunks.pop_front();
            }
            while (!mPassiveCache.subChunks.empty()
                   && mPassiveCache.totalChunkBytes() + payload.size() > PassiveWorldCache::kMaxTotalBytes) {
                auto const& oldest = mPassiveCache.subChunks.front();
                mPassiveCache.subChunkHashes.erase(oldest.first);
                mPassiveCache.subChunkBytes -= oldest.second.size();
                mPassiveCache.subChunks.pop_front();
            }
            mPassiveCache.fullChunkBytes += payload.size();
            mPassiveCache.fullChunkHashes.insert(hash);
            mPassiveCache.fullChunks.emplace_back(hash, std::move(payload));
            mPassiveCacheNonEmpty.store(true, std::memory_order_release);
            return;
        }

        if (isSubChunk) {
            if (mPassiveCache.subChunkHashes.contains(hash)) {
                return;
            }
            while (mPassiveCache.subChunks.size() >= PassiveWorldCache::kMaxSubChunks
                   || (!mPassiveCache.subChunks.empty()
                       && mPassiveCache.totalChunkBytes() + payload.size() > PassiveWorldCache::kMaxTotalBytes)) {
                auto const& oldest = mPassiveCache.subChunks.front();
                mPassiveCache.subChunkHashes.erase(oldest.first);
                mPassiveCache.subChunkBytes -= oldest.second.size();
                mPassiveCache.subChunks.pop_front();
            }
            while (!mPassiveCache.fullChunks.empty()
                   && mPassiveCache.totalChunkBytes() + payload.size() > PassiveWorldCache::kMaxTotalBytes) {
                auto const& oldest = mPassiveCache.fullChunks.front();
                mPassiveCache.fullChunkHashes.erase(oldest.first);
                mPassiveCache.fullChunkBytes -= oldest.second.size();
                mPassiveCache.fullChunks.pop_front();
            }
            mPassiveCache.subChunkBytes += payload.size();
            mPassiveCache.subChunkHashes.insert(hash);
            mPassiveCache.subChunks.emplace_back(hash, std::move(payload));
            mPassiveCacheNonEmpty.store(true, std::memory_order_release);
        }
        return;
    }

    if (mRecordingPaused.load(std::memory_order_acquire)) {
        return;
    }

    std::lock_guard lock(mRecordMutex);
    if (!mArchiveWriterActive) {
        return;
    }
    mArchiveWriter.recordPacket(packetId, std::move(payload));
    mRecordedPacketCount.store(static_cast<uint64_t>(mArchiveWriter.recordedPacketCount()), std::memory_order_release);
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
    mSeekPending.store(false, std::memory_order_release);
    mFollowingRecordedPlayer.store(false, std::memory_order_release);
    mFollowThirdPerson.store(false, std::memory_order_release);
    mReplaySubjectChoice.clear();
    mHasAppliedCameraPose = false;

    mUseRealPacketReplay = false;
    mUseRealPacketReplayAtomic.store(false, std::memory_order_release);
    if (mArchiveReader) {
        mArchiveReader->close();
        mArchiveReader.reset();
    }
    mPendingInjectQueue.clear();
    mInitialSnapshotQueued     = false;
    mInitialSnapshotDoneLogged = false;
    mInitialSnapshotRemaining  = 0;
    resetSubChunkWaveStateLocked(0);
    mHasArchiveInitialCamera   = false;
    mHasArchivePose            = false;
    mArchiveEntityPoses.clear();
}

void AndroidReplaySessionAdapter::resetSubChunkWaveStateLocked(uint64_t currentReqCount) {
    mSnapshotSubChunks.clear();
    mPendingSubChunkQueue.clear();
    mLastSeenSubChunkReqCount = currentReqCount;
    mSubChunkWavesDispatched   = 0;
    mSubChunkWaveCooldownSec  = 0.0f;
    mSnapshotLevelChunksDone  = false;
    mFallbackSubChunkTimerSec = 0.0f;
}

void AndroidReplaySessionAdapter::seedFreeCameraFromReplayLocked() {
    if (mUseRealPacketReplay && mHasArchiveInitialCamera) {
        mFreeX     = mArchiveInitialCamera.x;
        mFreeY     = mArchiveInitialCamera.y;
        mFreeZ     = mArchiveInitialCamera.z;
        mFreeYaw   = mArchiveInitialCamera.yaw;
        mFreePitch = std::clamp(mArchiveInitialCamera.pitch, -89.9f, 89.9f);
        mFreeFov   = mArchiveInitialCamera.fov > 10.0f ? mArchiveInitialCamera.fov : 70.0f;
    } else if (mActiveReplay && !mActiveReplay->samples.empty()) {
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

void AndroidReplaySessionAdapter::applyArchiveSnapshotContextLocked(core::format::PlaybackSnapshotContext const& ctx) {
    bool const hasView = ctx.hasView && std::isfinite(ctx.viewX) && std::isfinite(ctx.viewY) && std::isfinite(ctx.viewZ);
    bool const hasPos  = std::isfinite(ctx.x) && std::isfinite(ctx.y) && std::isfinite(ctx.z);
    if (!hasView && !hasPos) {
        return;
    }
    float const x     = hasView ? ctx.viewX : ctx.x;
    float const y     = hasView ? ctx.viewY : (ctx.y + 1.62f);
    float const z     = hasView ? ctx.viewZ : ctx.z;
    float const yaw   = hasView ? (std::isfinite(ctx.viewYaw) ? ctx.viewYaw : 0.0f)
                                : (std::isfinite(ctx.yaw) ? ctx.yaw : 0.0f);
    float const pitch = std::clamp(
        hasView ? (std::isfinite(ctx.viewPitch) ? ctx.viewPitch : 0.0f) : (std::isfinite(ctx.pitch) ? ctx.pitch : 0.0f),
        -89.9f,
        89.9f
    );
    float const fov    = (std::isfinite(ctx.fov) && ctx.fov > 10.0f) ? ctx.fov : 70.0f;
    mLatestArchivePose = keyframe::CameraRenderState{x, y, z, yaw, pitch, 0.0f, fov};
    mHasArchivePose    = true;
}

void AndroidReplaySessionAdapter::applyArchiveTickPoseLocked(core::format::ReplayTickBatch const& batch) {
    if (batch.localCamera.has_value()) {
        auto const& cam = *batch.localCamera;
        if (cam.hasView && std::isfinite(cam.viewX) && std::isfinite(cam.viewY) && std::isfinite(cam.viewZ)) {
            float const fov    = (std::isfinite(cam.fov) && cam.fov > 10.0f) ? cam.fov : 70.0f;
            mLatestArchivePose = keyframe::CameraRenderState{
                cam.viewX,
                cam.viewY,
                cam.viewZ,
                std::isfinite(cam.viewYaw) ? cam.viewYaw : 0.0f,
                std::clamp(std::isfinite(cam.viewPitch) ? cam.viewPitch : 0.0f, -89.9f, 89.9f),
                0.0f,
                fov,
            };
            mHasArchivePose = true;
        }
    }
    for (auto const& move : batch.entityMoves) {
        if (!std::isfinite(move.x) || !std::isfinite(move.y) || !std::isfinite(move.z)) {
            continue;
        }
        float const eyeHeight = move.isPlayer ? 1.62f : 1.5f;
        mArchiveEntityPoses.insert_or_assign(
            move.actorUniqueId,
            keyframe::CameraRenderState{
                move.x,
                move.y + eyeHeight,
                move.z,
                std::isfinite(move.yaw) ? move.yaw : 0.0f,
                std::clamp(std::isfinite(move.pitch) ? move.pitch : 0.0f, -89.9f, 89.9f),
                0.0f,
                70.0f,
            }
        );
    }
}

void AndroidReplaySessionAdapter::enqueueFilteredReplayPacketsLocked(
    std::vector<core::format::ReplayPacketEvent> const& events,
    bool                                                isInitialSnapshot,
    bool                                                prioritizeChunks
) {
    auto enqueueOne = [&](core::format::ReplayPacketEvent const& evt) {
        if (!shouldInjectReplayPacket(evt.packetId, evt.isSnapshot)) {
            return;
        }
        if (prioritizeChunks && evt.packetId == core::protocol::PacketIds::SubChunkPacket) {
            mSnapshotSubChunks.push_back(evt.payload);
            return;
        }
        mPendingInjectQueue.push_back(QueuedReplayPacket{
            .packetId          = evt.packetId,
            .payload           = evt.payload,
            .isInitialSnapshot = isInitialSnapshot,
        });
        if (isInitialSnapshot) {
            ++mInitialSnapshotRemaining;
        }
    };

    if (prioritizeChunks) {
        for (auto const& evt : events) {
            if (isChunkPacketId(evt.packetId)) {
                enqueueOne(evt);
            }
        }
        for (auto const& evt : events) {
            if (!isChunkPacketId(evt.packetId)) {
                enqueueOne(evt);
            }
        }
    } else {
        for (auto const& evt : events) {
            enqueueOne(evt);
        }
    }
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
    if (mUseRealPacketReplay) {
        if (subject.empty()) {
            if (mHasArchivePose) {
                return mLatestArchivePose;
            }
        } else {
            int64_t actorId = 0;
            auto const [ptr, ec] = std::from_chars(subject.data(), subject.data() + subject.size(), actorId);
            if (ec == std::errc{} && ptr == subject.data() + subject.size()) {
                if (auto const it = mArchiveEntityPoses.find(actorId); it != mArchiveEntityPoses.end()) {
                    return it->second;
                }
            }
        }
    }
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
    std::string       fallbackGameVer;
    int               fallbackProtoVer = 0;
    {
        std::lock_guard lock(mMutex);
        bridgeCopy       = mBridge;
        fallbackGameVer  = runtimeGameVersionLocked();
        fallbackProtoVer = runtimeProtocolVersionLocked();
    }

    AndroidGameBridge::LivePose            livePose;
    std::vector<state::ViewportEntityView> liveEntities;
    if (bridgeCopy.readLivePose) livePose = bridgeCopy.readLivePose();
    if (bridgeCopy.queryWorldEntities) liveEntities = bridgeCopy.queryWorldEntities();

    std::string const displayName = makeRecordingName();
    std::string       gameVer     = ports::platformHost().currentGameVersion();
    if (gameVer.empty()) {
        gameVer = std::move(fallbackGameVer);
    }
    int protoVer = ports::platformHost().currentProtocolVersion();
    if (protoVer <= 0) {
        protoVer = fallbackProtoVer;
    }

    {
        std::lock_guard lock(mMutex);
        mRecordedSamples.clear();
        mRecordedEntities.clear();
        mRecordedTicks.store(0, std::memory_order_release);
        mRecordedPacketCount.store(0, std::memory_order_release);
        mRecordedWorldName       = "Minecraft World";
        mRecordedGameVersion     = gameVer;
        mRecordedProtocolVersion = protoVer;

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
    }

    bool const canArchiveRecord =
        (bridgeCopy.zipArchive != nullptr) && bridgeCopy.isPacketCaptureReady && bridgeCopy.isPacketCaptureReady();
    if (canArchiveRecord) {
        core::format::PlaybackArchiveWriteOptions opts;
        opts.displayName     = displayName;
        opts.gameVersion     = gameVer;
        opts.protocolVersion = static_cast<uint32_t>(std::max(0, protoVer));

        core::format::PlaybackSnapshotContext initialCtx{};
        initialCtx.dimensionId        = 0;
        initialCtx.dimensionMinHeight = -64;
        initialCtx.dimensionMaxHeight = 320;
        initialCtx.dimensionName      = "Overworld";
        initialCtx.x                  = livePose.valid ? livePose.x : 0.0f;
        initialCtx.y                  = livePose.valid ? livePose.y : 72.0f;
        initialCtx.z                  = livePose.valid ? livePose.z : 0.0f;
        initialCtx.yaw                = livePose.valid ? livePose.yaw : 0.0f;
        initialCtx.pitch              = livePose.valid ? livePose.pitch : 0.0f;
        initialCtx.fov                = (livePose.valid && livePose.fov > 1.0f) ? livePose.fov : 70.0f;
        initialCtx.hasView            = livePose.valid;
        initialCtx.viewX              = initialCtx.x;
        initialCtx.viewY              = initialCtx.y;
        initialCtx.viewZ              = initialCtx.z;
        initialCtx.viewYaw            = initialCtx.yaw;
        initialCtx.viewPitch          = initialCtx.pitch;

        size_t seededConfigs = 0;
        size_t seededFull    = 0;
        size_t seededSub     = 0;
        {
            std::lock_guard recordLock(mRecordMutex);
            mArchiveWriter.begin(std::move(opts), initialCtx);
            seededConfigs = mPassiveCache.configPackets.size();
            seededFull    = mPassiveCache.fullChunks.size();
            seededSub     = mPassiveCache.subChunks.size();
            for (auto const& cfg : mPassiveCache.configPackets) {
                mArchiveWriter.recordPacket(cfg.packetId, cfg.payload);
            }
            if (mPassiveCache.latestSetTimePayload.has_value()) {
                mArchiveWriter.recordPacket(core::protocol::PacketIds::SetTime, *mPassiveCache.latestSetTimePayload);
            }
            for (auto const& entry : mPassiveCache.fullChunks) {
                mArchiveWriter.recordPacket(core::protocol::PacketIds::FullChunkData, entry.second);
            }
            for (auto const& entry : mPassiveCache.subChunks) {
                mArchiveWriter.recordPacket(core::protocol::PacketIds::SubChunkPacket, entry.second);
            }
            mArchiveRecordingDisplayName = displayName;
            mArchiveWriterActive         = true;
            mRecordedPacketCount.store(
                static_cast<uint64_t>(mArchiveWriter.recordedPacketCount()),
                std::memory_order_release
            );
        }

        if (bridgeCopy.setRecordingPacketsActive) {
            bridgeCopy.setRecordingPacketsActive(true);
            mPacketCaptureEnabled.store(true, std::memory_order_release);
        }

        ports::logInfo(
            "AndroidReplaySessionAdapter: started .playback recording name={} seeded_configs={} seeded_full={} "
            "seeded_sub={}",
            displayName,
            seededConfigs,
            seededFull,
            seededSub
        );
    } else {
        std::lock_guard recordLock(mRecordMutex);
        mArchiveWriterActive = false;
        mArchiveRecordingDisplayName.clear();
    }

    mRecordingPaused.store(false, std::memory_order_release);
    mRecording.store(true, std::memory_order_release);
    return true;
}

bool AndroidReplaySessionAdapter::toggleRecordingPause() {
    if (!mRecording.load(std::memory_order_acquire)) return false;
    bool const next = !mRecordingPaused.load(std::memory_order_acquire);
    mRecordingPaused.store(next, std::memory_order_release);

    std::function<void(bool)> setCaptureFn;
    {
        std::lock_guard lock(mMutex);
        setCaptureFn = mBridge.setRecordingPacketsActive;
    }
    if (setCaptureFn) {
        setCaptureFn(!next);
        mPacketCaptureEnabled.store(!next, std::memory_order_release);
    }
    return true;
}

bool AndroidReplaySessionAdapter::stopRecordingAndSave() {
    if (!mRecording.load(std::memory_order_acquire)) return false;

    AndroidGameBridge bridgeCopy;
    {
        std::lock_guard lock(mMutex);
        bridgeCopy = mBridge;
    }

    mRecording.store(false, std::memory_order_release);
    mRecordingPaused.store(false, std::memory_order_release);

    {
        std::lock_guard recordLock(mRecordMutex);
        if (mArchiveWriterActive) {
            mArchiveWriterActive = false;
            if (bridgeCopy.zipArchive != nullptr) {
                std::filesystem::path const outDir = replaysDir();
                std::error_code             ec;
                std::filesystem::create_directories(outDir, ec);
                std::filesystem::path const outputPath = makeUniquePlaybackPath(outDir, mArchiveRecordingDisplayName);

                std::string saveErr;
                bool const  saved = mArchiveWriter.finishAndSave(*bridgeCopy.zipArchive, outputPath, &saveErr);
                int const   ticks = mArchiveWriter.totalTicks();
                auto const  pkts  = static_cast<unsigned long long>(mArchiveWriter.recordedPacketCount());
                size_t const levelChunks = mArchiveWriter.levelChunkCacheCount();
                size_t const subChunks   = mArchiveWriter.subChunkCacheCount();
                mArchiveRecordingDisplayName.clear();

                if (!saved) {
                    ports::logError(
                        "AndroidReplaySessionAdapter: failed to save .playback path={}: {}",
                        core::util::pathToUtf8(outputPath),
                        saveErr.empty() ? "unknown error" : saveErr
                    );
                    return false;
                }
                ports::logInfo(
                    "AndroidReplaySessionAdapter: saved .playback path={} ticks={} packets={} levelChunks={} "
                    "subChunks={}",
                    core::util::pathToUtf8(outputPath),
                    ticks,
                    pkts,
                    levelChunks,
                    subChunks
                );
                return true;
            }
            mArchiveRecordingDisplayName.clear();
        }
    }

    std::vector<uint8_t> thumbnailPng;
    if (bridgeCopy.captureFrameRgba) {
        std::vector<uint8_t> rgba;
        int                  w = 0;
        int                  h = 0;
        if (bridgeCopy.captureFrameRgba(rgba, w, h) && w > 0 && h > 0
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

bool AndroidReplaySessionAdapter::discardRecording() {
    int const ticks = mRecordedTicks.load(std::memory_order_acquire);
    if (!mRecording.exchange(false, std::memory_order_acq_rel)) {
        return false;
    }

    AndroidGameBridge bridgeCopy;
    {
        std::lock_guard lock(mMutex);
        bridgeCopy = mBridge;
    }

    mRecordingPaused.store(false, std::memory_order_release);
    if (bridgeCopy.setRecordingPacketsActive) {
        bridgeCopy.setRecordingPacketsActive(false);
        mPacketCaptureEnabled.store(false, std::memory_order_release);
    }

    {
        std::lock_guard recordLock(mRecordMutex);
        mArchiveWriterActive = false;
        mArchiveRecordingDisplayName.clear();
        mArchiveWriter = core::format::PlaybackArchiveWriter{};
    }

    {
        std::lock_guard lock(mMutex);
        mRecordedSamples.clear();
        mRecordedEntities.clear();
        mRecordedWorldName.clear();
        mRecordedGameVersion.clear();
        mRecordedProtocolVersion = 0;
    }

    mRecordedTicks.store(0, std::memory_order_release);
    mRecordedPacketCount.store(0, std::memory_order_release);

    ports::logInfo("AndroidReplaySessionAdapter: discarded recording (ticks={})", ticks);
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
    if (!mRecording.load(std::memory_order_acquire)) {
        if (!isActive() && mPassiveCacheNonEmpty.load(std::memory_order_acquire)) {
            std::function<bool()> inWorldFn;
            std::function<bool()> inServerFn;
            {
                std::lock_guard lock(mMutex);
                inWorldFn  = mBridge.isInWorld;
                inServerFn = mBridge.isInServer;
            }
            bool const inWorld  = inWorldFn ? inWorldFn() : false;
            bool const inServer = inServerFn ? inServerFn() : false;
            if (!inWorld && !inServer) {
                clearPassiveWorldCache();
            }
        }
        return;
    }

    if (mRecordingPaused.load(std::memory_order_acquire)) {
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

    {
        std::lock_guard recordLock(mRecordMutex);
        if (mArchiveWriterActive && mRecording.load(std::memory_order_acquire)
            && !mRecordingPaused.load(std::memory_order_acquire)) {
            if (pose.valid) {
                float const fov = pose.fov > 1.0f ? pose.fov : 70.0f;
                mArchiveWriter.updatePlayerPose(pose.x, pose.y, pose.z, pose.yaw, pose.pitch, fov);
            }
            int const archiveTicks = std::clamp(tickDelta, 1, 8);
            for (int i = 0; i < archiveTicks; ++i) {
                mArchiveWriter.recordTick();
            }
            mRecordedPacketCount.store(
                static_cast<uint64_t>(mArchiveWriter.recordedPacketCount()),
                std::memory_order_release
            );
        }
    }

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

    bool                                               useRealPacketReplay = false;
    std::unique_ptr<core::format::PlaybackArchiveReader> candidateReader;
    AndroidReplayData                                  loaded;
    int32_t                                            archiveSpawnX = 0;
    int32_t                                            archiveSpawnY = 80;
    int32_t                                            archiveSpawnZ = 0;
    keyframe::CameraRenderState                        archiveInitialCam{0.0f, 81.62f, 0.0f, 0.0f, 0.0f, 0.0f, 70.0f};

    bool const canOpenArchive =
        (bridgeSnap.zipArchive != nullptr) && bridgeSnap.isPacketCaptureReady && bridgeSnap.isPacketCaptureReady();
    if (canOpenArchive) {
        auto        reader = std::make_unique<core::format::PlaybackArchiveReader>();
        std::string openErr;
        if (reader->open(*bridgeSnap.zipArchive, filePath, &openErr) && reader->isOpen()) {
            useRealPacketReplay = true;
            auto const& meta    = reader->meta();
            auto const& ctx     = reader->initialContext();
            computeSafeSpawnAndInitialCamera(ctx, archiveSpawnX, archiveSpawnY, archiveSpawnZ, archiveInitialCam);

            loaded.entry.replayId        = meta.replayUuid;
            loaded.entry.replayName      = meta.name.empty() ? core::util::pathToUtf8(filePath.stem()) : meta.name;
            loaded.entry.worldName       = meta.worldName.empty() ? loaded.entry.replayName : meta.worldName;
            loaded.entry.gameVersion     = meta.gameVersion.empty() ? gameVer : meta.gameVersion;
            loaded.entry.protocolVersion = meta.protocolVersion;
            loaded.entry.totalTicks      = std::max(1, reader->totalTicks());
            loaded.entry.durationTicks   = loaded.entry.totalTicks;
            loaded.entry.canOpen         = true;
            loaded.entry.compatibilityMode =
                (protoVer > 0 && meta.protocolVersion > 0)
                    ? core::format::classifyReplayCompatibility(1, 1, meta.protocolVersion, protoVer)
                    : core::format::ReplayCompatibilityMode::SameProtocol;

            AndroidRecordedSample s0;
            s0.tick  = 0;
            s0.x     = archiveInitialCam.x;
            s0.y     = archiveInitialCam.y;
            s0.z     = archiveInitialCam.z;
            s0.yaw   = archiveInitialCam.yaw;
            s0.pitch = archiveInitialCam.pitch;
            s0.fov   = archiveInitialCam.fov;
            loaded.samples.push_back(s0);

            AndroidRecordedEntity recorder;
            recorder.id         = "";
            recorder.name       = "Recorder";
            recorder.x          = static_cast<float>(archiveSpawnX);
            recorder.y          = static_cast<float>(archiveSpawnY);
            recorder.z          = static_cast<float>(archiveSpawnZ);
            recorder.isPlayer   = true;
            recorder.isRecorder = true;
            loaded.entities.push_back(std::move(recorder));

            candidateReader = std::move(reader);
        } else {
            ports::logInfo(
                "AndroidReplaySessionAdapter: archive reader fallback for {}: {}",
                core::util::pathToUtf8(filePath),
                openErr.empty() ? "not a packet archive" : openErr
            );
        }
    }

    if (!useRealPacketReplay) {
        std::string err;
        if (!AndroidReplayStore::loadReplay(filePath, loaded, err, gameVer, protoVer)) {
            ports::logWarn(
                "AndroidReplaySessionAdapter: failed to load replay {}: {}",
                core::util::pathToUtf8(filePath),
                err
            );
            return false;
        }
    }

    if (useRealPacketReplay) {
        if (bridgeSnap.setRecordingPacketsActive) {
            bridgeSnap.setRecordingPacketsActive(false);
            mPacketCaptureEnabled.store(false, std::memory_order_release);
        }
        clearPassiveWorldCache();
    }

    bool        pendingLeaveExistingWorld = false;
    bool        pendingLaunchWorld        = false;
    bool        shouldArmReplayIsolation  = false;
    std::string pendingLaunchWorldId;
    std::string pendingLaunchLevelName;

    {
        std::lock_guard lock(mMutex);
        *mActiveReplay    = std::move(loaded);
        mActiveReplayPath = filePath;
        mLiveSession      = false;
        mTotalTicks       = useRealPacketReplay ? std::max(1, candidateReader->totalTicks())
                                                : std::max(0, mActiveReplay->entry.totalTicks);
        mCurrentTick      = 0;
        mTickAccumulator  = 0.0f;
        mPlaybackSpeed    = 1.0f;
        mPaused           = true;
        mCurrentTickAtomic.store(0, std::memory_order_release);
        mPreviewPartialTick.store(0.0f, std::memory_order_release);
        mClipSpeedScale.store(1.0f, std::memory_order_release);
        mSeekPending.store(false, std::memory_order_release);
        mFollowingRecordedPlayer.store(false, std::memory_order_release);
        mFollowThirdPerson.store(false, std::memory_order_release);
        mReplaySubjectChoice.clear();

        mUseRealPacketReplay = useRealPacketReplay;
        mUseRealPacketReplayAtomic.store(useRealPacketReplay, std::memory_order_release);
        mArchiveReader = std::move(candidateReader);
        mPendingInjectQueue.clear();
        mInitialSnapshotQueued     = false;
        mInitialSnapshotDoneLogged = false;
        mInitialSnapshotRemaining  = 0;
        resetSubChunkWaveStateLocked(0);
        mInjectedOkCount.store(0, std::memory_order_release);
        mInjectedFailCount.store(0, std::memory_order_release);
        mArchiveEntityPoses.clear();
        if (useRealPacketReplay) {
            mHasArchiveInitialCamera = true;
            mArchiveInitialCamera    = archiveInitialCam;
            mHasArchivePose          = true;
            mLatestArchivePose       = archiveInitialCam;
        } else {
            mHasArchiveInitialCamera = false;
            mHasArchivePose          = false;
        }

        seedFreeCameraFromReplayLocked();

        if (hasWorldBridge && canLaunchNow && !currentWorldsRoot.empty()) {
            AndroidReplayWorldSpec spec;
            spec.levelName        = "Playback Replay";
            spec.useVoidGenerator = useRealPacketReplay;
            if (useRealPacketReplay) {
                spec.spawnX = archiveSpawnX;
                spec.spawnY = archiveSpawnY;
                spec.spawnZ = archiveSpawnZ;
            } else if (!mActiveReplay->samples.empty()) {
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
                mWorldPhaseElapsedSec    = 0.0f;
                mLaunchSettleSec         = 0.0f;
                mLaunchCallInFlight      = true;
                mLaunchResultReady       = false;
                mLaunchResultOk          = false;
                mLaunchResultError.clear();
                pendingLaunchWorldId     = newWorldId;
                pendingLaunchLevelName   = spec.levelName;
                pendingLaunchWorld       = true;
                shouldArmReplayIsolation = useRealPacketReplay;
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

    if (shouldArmReplayIsolation && bridgeSnap.setReplayIsolation) {
        bridgeSnap.setReplayIsolation(true, false, false);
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
        mSeekPending.store(false, std::memory_order_release);

        mPendingInjectQueue.clear();
        mInitialSnapshotQueued     = false;
        mInitialSnapshotDoneLogged = false;
        mInitialSnapshotRemaining  = 0;
        resetSubChunkWaveStateLocked(0);
        mUseRealPacketReplay       = false;
        mUseRealPacketReplayAtomic.store(false, std::memory_order_release);
        if (mArchiveReader) {
            mArchiveReader->close();
            mArchiveReader.reset();
        }
        mHasArchiveInitialCamera = false;
        mHasArchivePose          = false;
        mArchiveEntityPoses.clear();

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

    if (bridgeCopy.setReplayIsolation) {
        bridgeCopy.setReplayIsolation(false, false, false);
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
    int                   protoVer            = 0;
    bool                  useRealPacketReplay = false;
    ports::IZipArchive*   zipArchive          = nullptr;
    {
        std::lock_guard lock(mMutex);
        if (!mHasActiveReplay.load(std::memory_order_acquire) || mActiveReplayPath.empty()) {
            return false;
        }
        targetPath          = mActiveReplayPath;
        gameVer             = runtimeGameVersionLocked();
        protoVer            = runtimeProtocolVersionLocked();
        useRealPacketReplay = mUseRealPacketReplay;
        zipArchive          = mBridge.zipArchive;
    }

    if (useRealPacketReplay && zipArchive != nullptr) {
        auto        reloadedReader = std::make_unique<core::format::PlaybackArchiveReader>();
        std::string openErr;
        if (!reloadedReader->open(*zipArchive, targetPath, &openErr) || !reloadedReader->isOpen()) {
            ports::logWarn(
                "AndroidReplaySessionAdapter: archive reload failed for {}: {}",
                core::util::pathToUtf8(targetPath),
                openErr
            );
            return false;
        }

        std::lock_guard lock(mMutex);
        mArchiveReader = std::move(reloadedReader);
        mTotalTicks    = std::max(1, mArchiveReader->totalTicks());
        int const clampedTick = std::clamp(restoreTick, 0, mTotalTicks);
        mPendingInjectQueue.clear();
        mInitialSnapshotRemaining = 0;
        resetSubChunkWaveStateLocked(mBridge.subChunkRequestCount ? mBridge.subChunkRequestCount() : 0u);

        std::vector<core::format::ReplayPacketEvent> catchupPkts;
        core::format::PlaybackSnapshotContext        ctx{};
        std::string                                  seekErr;
        if (mArchiveReader->seekToTick(clampedTick, catchupPkts, &ctx, &seekErr)) {
            applyArchiveSnapshotContextLocked(ctx);
            enqueueFilteredReplayPacketsLocked(catchupPkts, false, true);
        } else {
            ports::logWarn("AndroidReplaySessionAdapter: reload seek failed: {}", seekErr);
        }

        mCurrentTick     = clampedTick;
        mTickAccumulator = 0.0f;
        mCurrentTickAtomic.store(mCurrentTick, std::memory_order_release);
        mPreviewPartialTick.store(0.0f, std::memory_order_release);
        return true;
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

bool AndroidReplaySessionAdapter::isSeekPending() const noexcept {
    return mSeekPending.load(std::memory_order_acquire);
}

void AndroidReplaySessionAdapter::requestSeek(int tick) {
    std::lock_guard lock(mMutex);
    int const       clampedTick = std::clamp(tick, 0, std::max(0, mTotalTicks));
    if (mUseRealPacketReplay && mArchiveReader && mArchiveReader->isOpen()) {
        mSeekPending.store(true, std::memory_order_release);
        mPendingInjectQueue.clear();
        mInitialSnapshotRemaining = 0;
        resetSubChunkWaveStateLocked(mBridge.subChunkRequestCount ? mBridge.subChunkRequestCount() : 0u);

        std::vector<core::format::ReplayPacketEvent> catchupPkts;
        core::format::PlaybackSnapshotContext        ctx{};
        std::string                                  seekErr;
        if (mArchiveReader->seekToTick(clampedTick, catchupPkts, &ctx, &seekErr)) {
            applyArchiveSnapshotContextLocked(ctx);
            enqueueFilteredReplayPacketsLocked(catchupPkts, false, true);
        } else {
            ports::logWarn(
                "AndroidReplaySessionAdapter: seekToTick({}) failed: {}",
                clampedTick,
                seekErr.empty() ? "unknown error" : seekErr
            );
        }

        mCurrentTick     = clampedTick;
        mTickAccumulator = 0.0f;
        mCurrentTickAtomic.store(mCurrentTick, std::memory_order_release);
        mPreviewPartialTick.store(0.0f, std::memory_order_release);
        mSeekPending.store(false, std::memory_order_release);
        return;
    }

    mCurrentTick     = clampedTick;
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

void AndroidReplaySessionAdapter::setFullscreenNativeControl(bool enabled) noexcept {
    mFullscreenNativeControl.store(enabled, std::memory_order_release);
}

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

    bool const                  inWorld          = bridgeCopy.isInWorld ? bridgeCopy.isInWorld() : false;
    bool const                  inServer         = bridgeCopy.isInServer ? bridgeCopy.isInServer() : false;
    bool const                  leaveDone        = bridgeCopy.isLeaveGameDone ? bridgeCopy.isLeaveGameDone() : true;
    uint64_t const              subChunkReqCount =
        bridgeCopy.subChunkRequestCount ? bridgeCopy.subChunkRequestCount() : 0u;
    std::filesystem::path const worldsRoot =
        bridgeCopy.worldsRootPath ? bridgeCopy.worldsRootPath() : std::filesystem::path{};

    std::vector<std::string> worldIdsToDelete;
    bool                     shouldRequestLeave            = false;
    bool                     shouldLaunchWorld             = false;
    bool                     shouldArmReplayIsolation      = false;
    bool                     shouldJoinReplayIsolation     = false;
    bool                     shouldClearReplayIsolation    = false;
    bool                     shouldUpdatePacketCapture     = false;
    bool                     desiredPacketCaptureActive    = false;
    bool                     shouldClearPassiveCache       = false;
    std::string              launchWorldId;
    std::string              launchLevelName;
    std::vector<std::pair<uint16_t, std::string>> injectBatch;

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

    bool const captureReady = bridgeCopy.isPacketCaptureReady && bridgeCopy.isPacketCaptureReady();
    bool const replayReady  = bridgeCopy.isPacketReplayReady && bridgeCopy.isPacketReplayReady();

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
                    mWorldPhaseElapsedSec    = 0.0f;
                    mLeaveSettleSec          = 0.0f;
                    mLaunchSettleSec         = 0.0f;
                    mLaunchCallInFlight      = true;
                    mLaunchResultReady       = false;
                    mLaunchResultOk          = false;
                    mLaunchResultError.clear();
                    shouldLaunchWorld        = true;
                    shouldArmReplayIsolation = mUseRealPacketReplay;
                    launchWorldId            = mLaunchedReplayWorldId;
                    launchLevelName          = mPendingLaunchLevelName;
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
                if (mUseRealPacketReplay) {
                    shouldClearReplayIsolation = true;
                }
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
                if (mUseRealPacketReplay) {
                    shouldClearReplayIsolation = true;
                }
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

                    if (mUseRealPacketReplay && mArchiveReader && mArchiveReader->isOpen()) {
                        shouldJoinReplayIsolation = true;
                        std::vector<core::format::ReplayPacketEvent> snapshotPkts;
                        core::format::PlaybackSnapshotContext        snapCtx{};
                        std::string                                  snapErr;
                        mPendingInjectQueue.clear();
                        mInitialSnapshotRemaining  = 0;
                        mInitialSnapshotQueued     = false;
                        mInitialSnapshotDoneLogged = false;
                        resetSubChunkWaveStateLocked(subChunkReqCount);
                        mInjectedOkCount.store(0, std::memory_order_release);
                        mInjectedFailCount.store(0, std::memory_order_release);
                        if (mArchiveReader->loadChunkSnapshot(0, snapshotPkts, &snapCtx, &snapErr)) {
                            applyArchiveSnapshotContextLocked(snapCtx);
                            enqueueFilteredReplayPacketsLocked(snapshotPkts, true, true);
                            mInitialSnapshotQueued = true;
                            ports::logInfo(
                                "AndroidReplaySessionAdapter: queued phase1 snapshot packets count={} "
                                "deferred_subchunks={} (filtered from {})",
                                mPendingInjectQueue.size(),
                                mSnapshotSubChunks.size(),
                                snapshotPkts.size()
                            );
                        } else {
                            mInitialSnapshotQueued     = true;
                            mInitialSnapshotDoneLogged = true;
                            mSnapshotLevelChunksDone   = true;
                            ports::logWarn(
                                "AndroidReplaySessionAdapter: failed to load chunk 0 snapshot: {}",
                                snapErr.empty() ? "unknown error" : snapErr
                            );
                        }
                    }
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
                if (mUseRealPacketReplay) {
                    shouldClearReplayIsolation = true;
                }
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
                if (mUseRealPacketReplay) {
                    shouldClearReplayIsolation = true;
                }
                mPendingLaunchLevelName.clear();
                if (!mLaunchedReplayWorldId.empty()) {
                    mPendingDeleteWorldId = std::move(mLaunchedReplayWorldId);
                    mLaunchedReplayWorldId.clear();
                    mPendingInjectQueue.clear();
                    resetSubChunkWaveStateLocked(0);
                    mUseRealPacketReplay = false;
                    mUseRealPacketReplayAtomic.store(false, std::memory_order_release);
                    if (mArchiveReader) {
                        mArchiveReader->close();
                        mArchiveReader.reset();
                    }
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

        // Maintain passive world cache capture whenever in a normal non-replay world.
        ReplayWorldPhase const currentPhase = mWorldPhase.load(std::memory_order_acquire);
        bool const             inReplayLifecycle =
            (currentPhase != ReplayWorldPhase::Idle)
            || (mHasActiveReplay.load(std::memory_order_acquire) && !mLiveSession);
        bool const recordingNow = mRecording.load(std::memory_order_acquire);
        if (inReplayLifecycle) {
            if (mPacketCaptureEnabled.load(std::memory_order_acquire)) {
                shouldUpdatePacketCapture  = true;
                desiredPacketCaptureActive = false;
            }
            if (mPassiveCacheNonEmpty.load(std::memory_order_acquire)) {
                shouldClearPassiveCache = true;
            }
        } else {
            bool const pausedNow   = recordingNow && mRecordingPaused.load(std::memory_order_acquire);
            bool const wantCapture = captureReady && !pausedNow && (inWorld || inServer || recordingNow);
            if (wantCapture != mPacketCaptureEnabled.load(std::memory_order_acquire)) {
                shouldUpdatePacketCapture  = true;
                desiredPacketCaptureActive = wantCapture;
            }
            if (!recordingNow && !inWorld && !inServer && mPassiveCacheNonEmpty.load(std::memory_order_acquire)) {
                shouldClearPassiveCache = true;
            }
        }

        // Phase 1 completion: all LevelChunk and non-SubChunk snapshot packets drained.
        if (mUseRealPacketReplay && currentPhase == ReplayWorldPhase::InReplayWorld && mInitialSnapshotQueued
            && !mSnapshotLevelChunksDone && mPendingInjectQueue.empty()
            && mInjectBatchesInFlight.load(std::memory_order_acquire) == 0) {
            mSnapshotLevelChunksDone   = true;
            mInitialSnapshotDoneLogged = true;
            mSubChunkWaveCooldownSec   = 0.12f;
            ports::logInfo(
                "AndroidReplaySessionAdapter: phase1 levelChunks/snapshot done ok={} fail={} (holding {} subChunk "
                "packets)",
                static_cast<unsigned long long>(mInjectedOkCount.load(std::memory_order_acquire)),
                static_cast<unsigned long long>(mInjectedFailCount.load(std::memory_order_acquire)),
                mSnapshotSubChunks.size()
            );
        }

        // Phase 2: dispatch deferred SubChunkPacket waves after the client requests subchunks.
        if (mUseRealPacketReplay && currentPhase == ReplayWorldPhase::InReplayWorld && replayReady
            && mSnapshotLevelChunksDone && !mSnapshotSubChunks.empty()) {
            if (subChunkReqCount < mLastSeenSubChunkReqCount) {
                mLastSeenSubChunkReqCount = subChunkReqCount;
            }
            mSubChunkWaveCooldownSec = std::max(0.0f, mSubChunkWaveCooldownSec - dt);
            mFallbackSubChunkTimerSec += dt;
            bool const waveByRequest =
                (subChunkReqCount > mLastSeenSubChunkReqCount) && (mSubChunkWaveCooldownSec <= 0.0f);
            bool const waveByFallback = (mSubChunkWavesDispatched == 0) && (mFallbackSubChunkTimerSec >= 0.8f);
            if (mPendingSubChunkQueue.empty() && mInjectBatchesInFlight.load(std::memory_order_acquire) == 0
                && mSubChunkWavesDispatched < 12 && (waveByRequest || waveByFallback)) {
                mLastSeenSubChunkReqCount = subChunkReqCount;
                ++mSubChunkWavesDispatched;
                mSubChunkWaveCooldownSec = 0.25f;
                for (auto const& payload : mSnapshotSubChunks) {
                    mPendingSubChunkQueue.push_back(payload);
                }
                ports::logInfo(
                    "AndroidReplaySessionAdapter: dispatching subChunk wave #{} (reqCount={}, packets={})",
                    mSubChunkWavesDispatched,
                    static_cast<unsigned long long>(subChunkReqCount),
                    mSnapshotSubChunks.size()
                );
            }
        }

        // Advance replay playback clock when joined & unpaused.
        readyForCamera = hasJoinedReplayWorld();
        bool const initialSnapshotDrained =
            !mUseRealPacketReplay || (mInitialSnapshotQueued && mInitialSnapshotRemaining == 0);
        if (readyForCamera && !mPaused && mTotalTicks > 0 && initialSnapshotDrained
            && !mSeekPending.load(std::memory_order_acquire)) {
            float const clipScale = mClipSpeedScale.load(std::memory_order_acquire);
            float const effSpeed  = std::clamp(mPlaybackSpeed * clipScale, 0.01f, 32.0f);
            mTickAccumulator += dt * 20.0f * effSpeed;

            int stepsThisFrame = 0;
            while (mTickAccumulator >= 1.0f && stepsThisFrame < kMaxTickStepsPerFrame) {
                mTickAccumulator -= 1.0f;
                ++stepsThisFrame;

                if (mUseRealPacketReplay && mArchiveReader && mArchiveReader->isOpen()) {
                    core::format::ReplayTickBatch tickBatch;
                    bool                          reachedEnd = false;
                    std::string                   readErr;
                    if (!mArchiveReader->readNextTick(tickBatch, reachedEnd, &readErr)) {
                        ports::logWarn(
                            "AndroidReplaySessionAdapter: readNextTick failed at tick {}: {}",
                            mCurrentTick,
                            readErr.empty() ? "unknown error" : readErr
                        );
                        mPaused          = true;
                        mTickAccumulator = 0.0f;
                        break;
                    }
                    if (reachedEnd || mCurrentTick + 1 > mTotalTicks) {
                        std::vector<core::format::ReplayPacketEvent> loopPkts;
                        core::format::PlaybackSnapshotContext        loopCtx{};
                        std::string                                  loopErr;
                        mPendingInjectQueue.clear();
                        resetSubChunkWaveStateLocked(subChunkReqCount);
                        if (mArchiveReader->seekToTick(0, loopPkts, &loopCtx, &loopErr)) {
                            applyArchiveSnapshotContextLocked(loopCtx);
                            enqueueFilteredReplayPacketsLocked(loopPkts, false, true);
                        }
                        mCurrentTick     = 0;
                        mTickAccumulator = 0.0f;
                        break;
                    }
                    ++mCurrentTick;
                    applyArchiveTickPoseLocked(tickBatch);
                    enqueueFilteredReplayPacketsLocked(tickBatch.packets, false, false);
                } else {
                    ++mCurrentTick;
                    if (mCurrentTick > mTotalTicks) {
                        mCurrentTick = 0;
                    }
                }
            }
            if (stepsThisFrame >= kMaxTickStepsPerFrame && mTickAccumulator > 1.0f) {
                mTickAccumulator = std::fmod(mTickAccumulator, 1.0f);
            }
            mCurrentTickAtomic.store(mCurrentTick, std::memory_order_release);
            mPreviewPartialTick.store(std::clamp(mTickAccumulator, 0.0f, 0.999f), std::memory_order_release);
        }

        // Drain Phase 1 packets first, then deferred SubChunkPacket waves for paced game-thread injection.
        if (mUseRealPacketReplay && currentPhase == ReplayWorldPhase::InReplayWorld && replayReady
            && mInjectBatchesInFlight.load(std::memory_order_acquire) < kMaxInjectInFlight) {
            if (!mPendingInjectQueue.empty()) {
                size_t const count = std::min(kMaxInjectPerFrame, mPendingInjectQueue.size());
                injectBatch.reserve(count);
                for (size_t i = 0; i < count; ++i) {
                    auto item = std::move(mPendingInjectQueue.front());
                    mPendingInjectQueue.pop_front();
                    if (item.isInitialSnapshot && mInitialSnapshotRemaining > 0) {
                        --mInitialSnapshotRemaining;
                    }
                    injectBatch.emplace_back(item.packetId, std::move(item.payload));
                }
            } else if (!mPendingSubChunkQueue.empty()) {
                constexpr size_t kMaxSubChunkInjectPerFrame = 32;
                size_t const     count = std::min(kMaxSubChunkInjectPerFrame, mPendingSubChunkQueue.size());
                injectBatch.reserve(count);
                for (size_t i = 0; i < count; ++i) {
                    injectBatch.emplace_back(
                        core::protocol::PacketIds::SubChunkPacket,
                        std::move(mPendingSubChunkQueue.front())
                    );
                    mPendingSubChunkQueue.pop_front();
                }
            }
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

    // Perform packet capture, replay isolation, injection, and world lifecycle operations outside mMutex.
    if (shouldUpdatePacketCapture && bridgeCopy.setRecordingPacketsActive) {
        bridgeCopy.setRecordingPacketsActive(desiredPacketCaptureActive);
        mPacketCaptureEnabled.store(desiredPacketCaptureActive, std::memory_order_release);
    }
    if (shouldClearPassiveCache) {
        clearPassiveWorldCache();
    }
    if (shouldClearReplayIsolation && bridgeCopy.setReplayIsolation) {
        bridgeCopy.setReplayIsolation(false, false, false);
    }
    if (shouldArmReplayIsolation && bridgeCopy.setReplayIsolation) {
        bridgeCopy.setReplayIsolation(true, false, false);
    }
    if (shouldJoinReplayIsolation && bridgeCopy.setReplayIsolation) {
        bridgeCopy.setReplayIsolation(true, true, true);
    }
    if (!injectBatch.empty() && bridgeCopy.enqueueGameThreadCallback && bridgeCopy.injectPacketOnGameThread) {
        auto alive    = mAlive;
        auto injectFn = bridgeCopy.injectPacketOnGameThread;
        mInjectBatchesInFlight.fetch_add(1, std::memory_order_acq_rel);
        bridgeCopy.enqueueGameThreadCallback(
            [this,
             alive    = std::move(alive),
             injectFn = std::move(injectFn),
             batch    = std::move(injectBatch)]() mutable {
                if (alive->load(std::memory_order_acquire)) {
                    for (auto const& [pktId, payload] : batch) {
                        if (!mUseRealPacketReplayAtomic.load(std::memory_order_acquire)) {
                            break;
                        }
                        if (injectFn(pktId, payload)) {
                            mInjectedOkCount.fetch_add(1, std::memory_order_relaxed);
                        } else {
                            mInjectedFailCount.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                    mInjectBatchesInFlight.fetch_sub(1, std::memory_order_acq_rel);
                }
            }
        );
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

    // During real packet replay, ServerLevel::_subTick is suppressed and the replay timeline clock
    // handles pause/speed. Keep ClientLevel running at 1.0x so free camera, native Spectator
    // controls, and chunk meshing remain interactive while paused.
    bool const interactivePacketReplay = mUseRealPacketReplayAtomic.load(std::memory_order_acquire);
    bool const nativeFreeControl       = interactivePacketReplay
                                      && mFullscreenNativeControl.load(std::memory_order_acquire)
                                      && !followingSnap
                                      && !previewTimelineDriven;
    if (nativeFreeControl) {
        if (bridgeCopy.clearCameraPose) {
            bridgeCopy.clearCameraPose();
        }
        if (bridgeCopy.readLivePose) {
            auto const livePose = bridgeCopy.readLivePose();
            if (livePose.valid) {
                float const clampedPitch = std::clamp(livePose.pitch, -89.9f, 89.9f);
                float const safeFov      = (livePose.fov > 1.0f) ? livePose.fov : freeCamSnap.fov;
                cameraToApply            = {
                    livePose.x,
                    livePose.y,
                    livePose.z,
                    livePose.yaw,
                    clampedPitch,
                    0.0f,
                    safeFov,
                };
                std::lock_guard lock(mMutex);
                mFreeX                 = livePose.x;
                mFreeY                 = livePose.y;
                mFreeZ                 = livePose.z;
                mFreeYaw               = livePose.yaw;
                mFreePitch             = clampedPitch;
                mFreeFov               = safeFov;
                mLastAppliedCameraPose = cameraToApply;
                mHasAppliedCameraPose  = true;
            }
        }
    } else {
        std::lock_guard lock(mMutex);
        mLastAppliedCameraPose = cameraToApply;
        mHasAppliedCameraPose  = true;
    }
    keyframe::setLastPreviewPose(cameraToApply);
    keyframe::setPreviewCameraApplied(previewTimelineDriven);

    if (bridgeCopy.setSimPaused) {
        bridgeCopy.setSimPaused(interactivePacketReplay ? false : pausedSnapshot);
    }
    if (bridgeCopy.setSimTimeScale) {
        bridgeCopy.setSimTimeScale(interactivePacketReplay ? 1.0f : speedSnapshot);
    }
    if (bridgeCopy.setThirdPerson) bridgeCopy.setThirdPerson(thirdPersonFlag);
    if (!nativeFreeControl && bridgeCopy.applyCameraPose) {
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
