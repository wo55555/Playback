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

    [[nodiscard]] virtual RecordingBackendCapabilities capabilities() const noexcept          = 0;
    [[nodiscard]] virtual bool                         isReplayMode() const noexcept          = 0;
    [[nodiscard]] virtual bool                         isInWorld() const noexcept             = 0;
    [[nodiscard]] virtual bool                         isInWorldForThumbnail() const noexcept = 0;
    [[nodiscard]] virtual std::string                  currentWorldName() const               = 0;
    [[nodiscard]] virtual RecordingDimensionInfo       currentDimension() const               = 0;
    [[nodiscard]] virtual int64_t                      currentLocalPlayerRuntimeId() const    = 0;
    [[nodiscard]] virtual LivePose                     readLivePose() const                   = 0;
    [[nodiscard]] virtual RecordingViewRotation        readLocalViewRotation() const          = 0;
    [[nodiscard]] virtual int                          localViewSampleRate() const noexcept   = 0;

    virtual void setInboundPacketObserver(IGameRuntime::InboundPacketObserver observer) = 0;
    virtual void setCaptureCallbacks(RecordingCaptureCallbacks callbacks)               = 0;
    virtual void onRecordingPaused(bool paused)                                         = 0;
    virtual void setPacketCaptureEnabled(bool enabled)                                  = 0;

    // Packet observation and passive cache
    virtual void onIdleObservedPacket(
        uint16_t                packetId,
        std::string             payload,
        std::optional<uint32_t> serializationMode = std::nullopt
    ) = 0;
    virtual void onPausedObservedPacket(
        uint16_t                packetId,
        std::string             payload,
        std::optional<uint32_t> serializationMode = std::nullopt
    ) = 0;
    [[nodiscard]] virtual bool filterObservedPacket(
        uint16_t                packetId,
        std::string&            payload,
        std::optional<uint32_t> serializationMode = std::nullopt
    )                                                               = 0;
    virtual void               clearPassiveCache()                  = 0;
    [[nodiscard]] virtual bool hasPassiveCacheData() const noexcept = 0;

    // Thumbnail hooks
    [[nodiscard]] virtual bool hasThumbnailProvider() const noexcept                                              = 0;
    virtual void               requestThumbnailCapture()                                                          = 0;
    virtual void               requestThumbnailCapture(uint64_t sessionId)                                        = 0;
    virtual void               cancelThumbnailCapture(uint64_t sessionId)                                         = 0;
    [[nodiscard]] virtual bool saveCapturedThumbnailPng(std::filesystem::path const& outPath)                     = 0;
    [[nodiscard]] virtual bool saveCapturedThumbnailPng(uint64_t sessionId, std::filesystem::path const& outPath) = 0;

    // Lifecycle & snapshot/tick hooks
    virtual void onWorldSessionChanged(uint64_t worldSessionId)              = 0;
    virtual void onRecordingStarted(std::filesystem::path const& stagingDir) = 0;
    virtual void
    onRecordingStarted(std::filesystem::path const& stagingDir, RecordingSessionIdentity const& session)    = 0;
    virtual void onRecordingStopped()                                                                       = 0;
    virtual void onRecordingAborted()                                                                       = 0;
    virtual void onRecordingFailed(std::string_view reason)                                                 = 0;
    virtual void onPendingRecordingDiscarded()                                                              = 0;
    virtual void onSnapshotConfigurationPackets(std::vector<core::format::SerializedPacket> const& packets) = 0;

    [[nodiscard]] virtual RecordingSnapshotStatus stepInitialSnapshot(
        RecordingSnapshotBundle& out,
        bool                     finishNow,
        bool                     pendingDimensionSnapshot,
        std::string*             error
    ) = 0;

    [[nodiscard]] virtual bool beginRotationSnapshot(std::string* error) = 0;

    [[nodiscard]] virtual RecordingSnapshotStatus
    stepRotationSnapshot(RecordingSnapshotBundle& out, bool finalPass, std::string* error) = 0;

    virtual void discardRotationSnapshot() = 0;

    [[nodiscard]] virtual bool isDimensionLoading() const = 0;

    [[nodiscard]] virtual std::optional<int32_t>
    extractPacketDimension(uint16_t packetId, std::string_view payload) const = 0;

    virtual void beginDimensionTransitionStaging(int32_t targetDimensionId)                                        = 0;
    virtual void abortDimensionTransitionStaging()                                                                 = 0;
    virtual void partitionDimensionTransition(int32_t oldDimensionId, int32_t newDimensionId, bool keepOldPackets) = 0;
    virtual void commitDimensionTransition(int32_t newDimensionId)                                                 = 0;
    virtual void onDimensionChanged(int32_t oldDimensionId, int32_t newDimensionId)                                = 0;

    virtual void flushDeferredTerrainBeforeTick(
        std::vector<core::format::SerializedPacket>& packets,
        std::vector<std::string>&                    persistentChunks
    )                                                                                       = 0;
    virtual void collectPendingPacketsDelta(RecordingTickDelta& out)                        = 0;
    virtual void collectTickStateDelta(RecordingTickDelta& out)                             = 0;
    virtual void collectTickStateDelta(RecordingTickDelta& out, LivePose const* pinnedPose) = 0;
    virtual void clearTickStateCaches()                                                     = 0;
    virtual void onChunkSnapshotCommitted(RecordingSnapshotBundle const& bundle)            = 0;

    [[nodiscard]] virtual RecordingPackExportJob takePackExportJob() = 0;
    virtual void                                 releaseWorkerPool() = 0;
};

} // namespace playback::ports
