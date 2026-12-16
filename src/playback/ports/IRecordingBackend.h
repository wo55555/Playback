#pragma once

#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/recording/ReplayArchiveExporter.h"
#include "playback/ports/IGameRuntime.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace playback::ports {

struct RecordingSessionIdentity {
    uint64_t                sessionId{0};
    std::array<uint8_t, 16> localPlayerTargetUuid{};
};

enum class RecordingExportState : uint8_t { Idle, Queued, Exporting, Saved, Failed };

struct RecordingExportStatus {
    RecordingExportState  state{RecordingExportState::Idle};
    std::filesystem::path outputPath;
    std::filesystem::path stagingDir;
    std::string           error;
};

struct RecordingCaptureCallbacks {
    std::function<void(float alpha)>               onLocalViewFrame;
    std::function<void(int32_t targetDimensionId)> onDimensionTransitionPending;
    std::function<void(std::string_view, char const*, std::size_t, bool, float, float, float, float, bool, bool)>
        onMemorySound;
};

struct RecordingBackendCapabilities {
    bool packetCapture{false};
    bool packetCodec{false};
    bool clientTick{false};
    bool passivePacketCache{false};
    bool requireInWorldToStart{true};
    bool supportsPersistentCrossVersion{false};
    bool supportsResourcePackEmbed{false};
    bool supportsAsyncExport{false};
};

struct RecordingDimensionInfo {
    int32_t     dimensionId{0};
    int32_t     minHeight{-64};
    int32_t     maxHeight{320};
    std::string name{"minecraft:overworld"};
    bool        valid{false};
    bool        degradedDimensionRange{false};
};

struct RecordingCameraSample {
    float offsetX{};
    float offsetY{};
    float offsetZ{};
    float fov{70.0f};
    bool  hasView{false};
    float viewX{};
    float viewY{};
    float viewZ{};
    float viewYaw{};
    float viewPitch{};
};

struct RecordingLocalViewFrame {
    float fraction{};
    float pitch{};
    float yaw{};
};

struct RecordingViewRotation {
    float pitch{};
    float yaw{};
    bool  valid{false};
};

struct RecordingSnapshotBundle {
    core::format::PlaybackSnapshotContext       context{};
    std::vector<core::format::SerializedPacket> configurationPackets;
    std::vector<core::format::SerializedPacket> levelChunkPackets;
    std::vector<core::format::SerializedPacket> subChunkPackets;
    std::vector<std::string>                    persistentChunks;
    std::vector<core::format::SerializedPacket> entityPackets;
    std::optional<std::string>                  localPlayerPayload;
    int32_t                                     dimensionId{0};
    bool                                        degradedDimensionRange{false};
    std::optional<LivePose>                     sampledPose;
};

enum class RecordingSnapshotStatus : uint8_t {
    Ready,
    Pending,
    NotReady,
    Failed,
};

struct RecordingTickDelta {
    // A non-empty failure aborts the recording; the rest of the delta is discarded.
    std::string                                           failure;
    std::vector<core::format::SerializedPacket>           packets;
    std::vector<core::format::EntityMoveSample>           entityMoves;
    std::optional<RecordingCameraSample>                  cameraSample;
    std::vector<std::string>                              persistentChunks;
    std::vector<core::format::PersistentBlockUpdateEntry> persistentBlockUpdates;
    std::optional<int32_t>                                persistentBlockDimension;
    std::vector<core::format::PersistentItemUpdateEntry>  persistentItemUpdates;
};

struct RecordingPackExportJob {
    std::function<void(std::filesystem::path const& stagingDir)> finalizeStagedPacks;
    core::recording::ReplayResourcePackWriterFn                  writeResourcePacks;
};

// SDK-agnostic recording backend port decoupling RecordingEngine from platform-specific
// live-world snapshot capture, packet observation, and thumbnail/pack export hooks.
class IRecordingBackend {
public:
    virtual ~IRecordingBackend() = default;

    [[nodiscard]] virtual RecordingBackendCapabilities capabilities() const noexcept = 0;
    [[nodiscard]] virtual bool                         isReplayMode() const noexcept { return false; }
    [[nodiscard]] virtual bool                         isInWorld() const noexcept = 0;
    [[nodiscard]] virtual bool                         isInWorldForThumbnail() const noexcept { return isInWorld(); }
    [[nodiscard]] virtual std::string                  currentWorldName() const { return {}; }
    [[nodiscard]] virtual RecordingDimensionInfo       currentDimension() const { return {}; }
    [[nodiscard]] virtual int64_t                      currentLocalPlayerRuntimeId() const { return 0; }
    [[nodiscard]] virtual LivePose                     readLivePose() const { return {}; }
    [[nodiscard]] virtual RecordingViewRotation        readLocalViewRotation() const {
        auto const pose = readLivePose();
        return RecordingViewRotation{pose.pitch, pose.yaw, pose.valid};
    }
    [[nodiscard]] virtual int localViewSampleRate() const noexcept { return 20; }

    virtual void setInboundPacketObserver(IGameRuntime::InboundPacketObserver observer) { (void)observer; }
    virtual void setCaptureCallbacks(RecordingCaptureCallbacks callbacks) { (void)callbacks; }
    virtual void onRecordingPaused(bool paused) { (void)paused; }
    virtual void setPacketCaptureEnabled(bool enabled) = 0;

    // Optional packet-observation hooks. Defaults are safe no-ops so backends without a
    // passive cache ignore idle packets and pass every observed payload through unchanged.
    virtual void onIdleObservedPacket(
        uint16_t                packetId,
        std::string             payload,
        std::optional<uint32_t> serializationMode = std::nullopt
    ) {
        (void)packetId;
        (void)payload;
        (void)serializationMode;
    }
    virtual void onPausedObservedPacket(
        uint16_t                packetId,
        std::string             payload,
        std::optional<uint32_t> serializationMode = std::nullopt
    ) {
        onIdleObservedPacket(packetId, std::move(payload), serializationMode);
    }
    [[nodiscard]] virtual bool filterObservedPacket(
        uint16_t                packetId,
        std::string&            payload,
        std::optional<uint32_t> serializationMode = std::nullopt
    ) {
        (void)packetId;
        (void)payload;
        (void)serializationMode;
        return true;
    }
    virtual void               clearPassiveCache() {}
    [[nodiscard]] virtual bool hasPassiveCacheData() const noexcept { return false; }

    // Thumbnail hooks
    [[nodiscard]] virtual bool hasThumbnailProvider() const noexcept { return false; }
    virtual void               requestThumbnailCapture() {}
    [[nodiscard]] virtual bool saveCapturedThumbnailPng(std::filesystem::path const& outPath) {
        (void)outPath;
        return false;
    }

    virtual void               requestThumbnailCapture(uint64_t /*sessionId*/) { requestThumbnailCapture(); }
    virtual void               cancelThumbnailCapture(uint64_t /*sessionId*/) {}
    [[nodiscard]] virtual bool saveCapturedThumbnailPng(uint64_t /*sessionId*/, std::filesystem::path const& outPath) {
        return saveCapturedThumbnailPng(outPath);
    }

    // Lifecycle & snapshot/tick hooks
    virtual void onWorldSessionChanged(uint64_t worldSessionId) { (void)worldSessionId; }
    virtual void onRecordingStarted(std::filesystem::path const& stagingDir) { (void)stagingDir; }
    virtual void
    onRecordingStarted(std::filesystem::path const& stagingDir, RecordingSessionIdentity const& /*session*/) {
        onRecordingStarted(stagingDir);
    }
    virtual void onRecordingStopped() {}
    virtual void onRecordingAborted() {}
    virtual void onRecordingFailed(std::string_view reason) { (void)reason; }
    virtual void onPendingRecordingDiscarded() { onRecordingAborted(); }
    virtual void onSnapshotConfigurationPackets(std::vector<core::format::SerializedPacket> const& packets) {
        (void)packets;
    }

    [[nodiscard]] virtual RecordingSnapshotStatus
    captureInitialSnapshot(RecordingSnapshotBundle& out, std::string* error) {
        (void)out;
        (void)error;
        return RecordingSnapshotStatus::NotReady;
    }

    [[nodiscard]] virtual RecordingSnapshotStatus stepInitialSnapshot(
        RecordingSnapshotBundle& out,
        bool                     finishNow,
        bool                     pendingDimensionSnapshot,
        std::string*             error
    ) {
        (void)finishNow;
        (void)pendingDimensionSnapshot;
        return captureInitialSnapshot(out, error);
    }

    [[nodiscard]] virtual bool beginRotationSnapshot(std::string* error) {
        (void)error;
        return false;
    }

    [[nodiscard]] virtual RecordingSnapshotStatus
    stepRotationSnapshot(RecordingSnapshotBundle& out, bool finalPass, std::string* error) {
        (void)out;
        (void)finalPass;
        (void)error;
        return RecordingSnapshotStatus::NotReady;
    }

    virtual void discardRotationSnapshot() {}

    [[nodiscard]] virtual bool isDimensionLoading() const { return false; }

    [[nodiscard]] virtual std::optional<int32_t>
    extractPacketDimension(uint16_t packetId, std::string_view payload) const {
        (void)packetId;
        (void)payload;
        return std::nullopt;
    }

    virtual void beginDimensionTransitionStaging(int32_t targetDimensionId) { (void)targetDimensionId; }
    virtual void abortDimensionTransitionStaging() {}

    virtual void partitionDimensionTransition(int32_t oldDimensionId, int32_t newDimensionId, bool keepOldPackets) {
        (void)oldDimensionId;
        (void)newDimensionId;
        (void)keepOldPackets;
    }

    virtual void commitDimensionTransition(int32_t newDimensionId) { (void)newDimensionId; }

    virtual void onDimensionChanged(int32_t oldDimensionId, int32_t newDimensionId) {
        (void)oldDimensionId;
        (void)newDimensionId;
    }

    virtual void flushDeferredTerrainBeforeTick(
        std::vector<core::format::SerializedPacket>& packets,
        std::vector<std::string>&                    persistentChunks
    ) {
        (void)packets;
        (void)persistentChunks;
    }

    virtual void collectPendingPacketsDelta(RecordingTickDelta& out) {
        flushDeferredTerrainBeforeTick(out.packets, out.persistentChunks);
    }

    virtual void collectTickStateDelta(RecordingTickDelta& out) { (void)out; }
    virtual void collectTickStateDelta(RecordingTickDelta& out, LivePose const* pinnedPose) {
        (void)pinnedPose;
        collectTickStateDelta(out);
    }
    virtual void clearTickStateCaches() {}
    virtual void onChunkSnapshotCommitted(RecordingSnapshotBundle const& bundle) {
        (void)bundle;
        clearTickStateCaches();
    }

    [[nodiscard]] virtual RecordingPackExportJob takePackExportJob() { return {}; }
    virtual void                                 releaseWorkerPool() {}
};

} // namespace playback::ports
