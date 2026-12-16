#pragma once

#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/recording/DeferredSensitivePacketQueue.h"
#include "playback/core/recording/EntityMovementTracker.h"
#include "playback/core/recording/PassiveWorldCache.h"
#include "playback/core/recording/TerrainPacketFilter.h"
#include "playback/ports/IGameRuntime.h"
#include "playback/ports/IRecordingBackend.h"
#include "playback/ports/NativeRecordingPorts.h"
#include "playback/ports/PacketCodec.h"
#include "playback/visuals/ReplayThumbnail.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace playback::core::recording {

// Runtime recording adapter with passive fallbacks for optional native capture ports.
class GameRuntimeRecordingBackend final : public ports::IRecordingBackend {
public:
    using ThumbnailPngCaptureFn = std::function<std::vector<uint8_t>()>;
    using ThumbnailRequestFn    = std::function<void()>;

    explicit GameRuntimeRecordingBackend(ports::IGameRuntime& runtime, ports::NativeRecordingPorts nativePorts = {});
    void setNativePorts(ports::NativeRecordingPorts nativePorts);

    void setThumbnailProvider(visuals::ReplayThumbnailCaptureProvider* provider);
    void setThumbnailCaptureCallback(ThumbnailPngCaptureFn fn);
    void setThumbnailRequestCallback(ThumbnailRequestFn fn);
    void setReplayModeProvider(std::function<bool()> fn);

    [[nodiscard]] ports::RecordingBackendCapabilities capabilities() const noexcept override;
    [[nodiscard]] bool                                isReplayMode() const noexcept override;
    [[nodiscard]] bool                                isInWorld() const noexcept override;
    [[nodiscard]] bool                                isInWorldForThumbnail() const noexcept override;
    [[nodiscard]] std::string                         currentWorldName() const override;
    [[nodiscard]] ports::RecordingViewRotation        readLocalViewRotation() const override;
    [[nodiscard]] int                                 localViewSampleRate() const noexcept override;
    [[nodiscard]] ports::RecordingDimensionInfo       currentDimension() const override;
    [[nodiscard]] int64_t                             currentLocalPlayerRuntimeId() const override;
    [[nodiscard]] ports::LivePose                     readLivePose() const override;

    void setInboundPacketObserver(ports::IGameRuntime::InboundPacketObserver observer) override;
    void setCaptureCallbacks(ports::RecordingCaptureCallbacks callbacks) override;
    void onRecordingPaused(bool paused) override;
    void setPacketCaptureEnabled(bool enabled) override;

    void onWorldSessionChanged(uint64_t worldSessionId) override;
    void onIdleObservedPacket(
        uint16_t                packetId,
        std::string             payload,
        std::optional<uint32_t> serializationMode = std::nullopt
    ) override;
    void onPausedObservedPacket(
        uint16_t                packetId,
        std::string             payload,
        std::optional<uint32_t> serializationMode = std::nullopt
    ) override;
    [[nodiscard]] bool filterObservedPacket(
        uint16_t                packetId,
        std::string&            payload,
        std::optional<uint32_t> serializationMode = std::nullopt
    ) override;
    [[nodiscard]] TerrainFilterStats   terrainStats() const noexcept;
    [[nodiscard]] SensitivePacketStats sensitivePacketStats() const noexcept;
    void                               clearPassiveCache() override;
    [[nodiscard]] bool                 hasPassiveCacheData() const noexcept override;

    [[nodiscard]] bool hasThumbnailProvider() const noexcept override;
    void               requestThumbnailCapture() override;
    void               requestThumbnailCapture(uint64_t sessionId) override;
    void               cancelThumbnailCapture(uint64_t sessionId) override;
    [[nodiscard]] bool saveCapturedThumbnailPng(std::filesystem::path const& outPath) override;
    [[nodiscard]] bool saveCapturedThumbnailPng(uint64_t sessionId, std::filesystem::path const& outPath) override;

    void onRecordingStarted(std::filesystem::path const& stagingDir) override;
    void onRecordingStarted(
        std::filesystem::path const&           stagingDir,
        ports::RecordingSessionIdentity const& session
    ) override;
    void onRecordingStopped() override;
    void onRecordingAborted() override;
    void onRecordingFailed(std::string_view reason) override;
    void onPendingRecordingDiscarded() override;
    void onSnapshotConfigurationPackets(std::vector<core::format::SerializedPacket> const& packets) override;
    [[nodiscard]] ports::RecordingPackExportJob takePackExportJob() override;
    void                                        releaseWorkerPool() override;
    void                                        discardRotationSnapshot() override;

    [[nodiscard]] ports::RecordingSnapshotStatus stepInitialSnapshot(
        ports::RecordingSnapshotBundle& out,
        bool                            finishNow,
        bool                            pendingDimensionSnapshot,
        std::string*                    error
    ) override;

    [[nodiscard]] bool beginRotationSnapshot(std::string* error) override;
    [[nodiscard]] ports::RecordingSnapshotStatus
    stepRotationSnapshot(ports::RecordingSnapshotBundle& out, bool finalPass, std::string* error) override;

    [[nodiscard]] bool isDimensionLoading() const override;
    [[nodiscard]] std::optional<int32_t>
         extractPacketDimension(uint16_t packetId, std::string_view payload) const override;
    void beginDimensionTransitionStaging(int32_t targetDimensionId) override;
    void abortDimensionTransitionStaging() override;
    void partitionDimensionTransition(int32_t oldDimensionId, int32_t newDimensionId, bool keepOldPackets) override;
    void commitDimensionTransition(int32_t newDimensionId) override;
    void onDimensionChanged(int32_t oldDimensionId, int32_t newDimensionId) override;

    void flushDeferredTerrainBeforeTick(
        std::vector<core::format::SerializedPacket>& packets,
        std::vector<std::string>&                    persistentChunks
    ) override;
    void collectPendingPacketsDelta(ports::RecordingTickDelta& out) override;
    void collectTickStateDelta(ports::RecordingTickDelta& out) override;
    void collectTickStateDelta(ports::RecordingTickDelta& out, ports::LivePose const* pinnedPose) override;
    void clearTickStateCaches() override;
    void onChunkSnapshotCommitted(ports::RecordingSnapshotBundle const& bundle) override;

private:
    [[nodiscard]] ports::NativeRecordingPorts nativePortsSnapshot() const noexcept;
    void                                      finishRecording(bool aborted);
    void                                      drainNativeTerrain();
    ports::NativeSnapshotRequest              makeNativeSnapshotRequest(
                     ports::INativeWorldSnapshotSource& source,
                     int32_t                            dimensionId,
                     bool                               finishNow,
                     bool                               pendingDimensionSnapshot
                 );
    void acceptNativeSnapshot(ports::NativeSnapshotRequest& request, ports::RecordingSnapshotBundle& out);
    void collectPassiveMovementLocked(ports::RecordingTickDelta& out, ports::LivePose const& pose);
    static constexpr std::size_t kMaxStagedPassiveChunks = 4096u;

    struct BuiltSnapshotSeed {
        core::format::PlaybackSnapshotContext context{};
        ports::MinimalAddPlayerSpec           localPlayerSpec{};
        std::string                           localPlayerPayload;
        bool                                  pendingLocalPlayerPoseRefresh{false};
    };

    struct EmittedCameraState {
        float offsetX{};
        float offsetY{};
        float offsetZ{};
        float fov{};
        float viewX{};
        float viewY{};
        float viewZ{};
        float viewYaw{};
        float viewPitch{};

        bool operator==(EmittedCameraState const&) const = default;
    };

    [[nodiscard]] std::array<uint8_t, 16> const& activeTargetUuidLocked() const noexcept {
        return mActiveSessionIdentity.localPlayerTargetUuid;
    }

    void                                      refreshPassiveCacheNonEmptyLocked();
    void                                      syncWorldSessionLocked(uint64_t sessionId);
    void                                      resetLocalSourceLocked();
    [[nodiscard]] ports::LocalPlayerRemapSpec buildLocalPlayerRemapSpecLocked();
    void                                      refreshLocalSourceLocked();
    [[nodiscard]] BuiltSnapshotSeed           buildSnapshotSeedLocked(
                  int32_t                                   dimensionId,
                  ports::DimensionTransitionSnapshot const* runtimeDim,
                  ports::LivePose const&                    pose
              );
    void seedLocalPlayerLocked(
        ports::LivePose const&                    livePose,
        ports::DimensionTransitionSnapshot const* runtimeDim = nullptr
    );
    void fillSnapshotBundleLocked(
        ports::RecordingSnapshotBundle&              out,
        core::format::PlaybackSnapshotContext const& context,
        std::string const&                           localPlayerPayload,
        std::optional<ports::LivePose> const&        sampledPose
    );

    ports::IGameRuntime&                       mRuntime;
    mutable std::mutex                         mMutex;
    ports::NativeRecordingPorts                mNativePorts;
    ports::IGameRuntime::InboundPacketObserver mInboundObserver;
    ports::RecordingCaptureCallbacks           mCaptureCallbacks;
    bool                                       mRecordingFinished{false};
    ports::RecordingSessionIdentity            mActiveSessionIdentity{0, core::protocol::kSyntheticRecordedPlayerUuid};
    visuals::ReplayThumbnailCaptureProvider*   mThumbnailProvider{nullptr};
    uint64_t                                   mThumbnailSessionId{0};
    ThumbnailPngCaptureFn                      mThumbnailCaptureFn;
    ThumbnailRequestFn                         mThumbnailRequestFn;
    std::function<bool()>                      mReplayModeFn;

    PassiveWorldCache            mPassiveCache;
    TerrainFilterStats           mTerrainStats{};
    DeferredSensitivePacketQueue mDeferredSensitivePackets;
    DeferredSensitivePacketQueue mStagedSensitivePackets;
    uint64_t                     mSnapshotDroppedUnresolved{0};
    uint64_t                     mSnapshotDroppedFailed{0};
    std::atomic<bool>            mPassiveCacheNonEmpty{false};

    std::optional<int32_t>                         mStagedDimensionId;
    std::vector<core::format::SerializedPacket>    mStagedPassiveChunks;
    std::map<int32_t, ports::TerrainCaptureResult> mReconstructedTerrain;

    EntityMovementTracker                  mEntityMovements;
    uint64_t                               mLocalSourceWorldSessionId{0};
    std::string                            mLocalSourceName;
    bool                                   mHandshakeRejected{false};
    std::optional<int64_t>                 mLocalSourceUniqueId;
    std::optional<uint64_t>                mLocalSourceRuntimeId;
    std::optional<std::array<uint8_t, 16>> mLocalSourceUuid;
    ports::MinimalAddPlayerSpec            mLocalPlayerSpec{};
    std::string                            mLocalPlayerPayload;
    bool                                   mPendingLocalPlayerPoseRefresh{false};
    ports::LivePose                        mLastValidPose{};
    core::format::PlaybackSnapshotContext  mLatestSnapshotContext{};
    int                                    mTicksSinceLastRecordedMove{0};
    bool                                   mHasEmittedCameraInChunk{false};
    bool                                   mRejectedSeedPoseLogged{false};
    EmittedCameraState                     mLastEmittedCamera{};
    int32_t                                mCurrentDimensionId{0};
};

} // namespace playback::core::recording
