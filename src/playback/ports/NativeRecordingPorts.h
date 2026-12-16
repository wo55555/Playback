#pragma once

#include "playback/ports/IRecordingBackend.h"
#include "playback/ports/PacketCodec.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace playback::ports {

struct NativeSnapshotRequest {
    bool                                        finishNow{false};
    bool                                        pendingDimensionSnapshot{false};
    int32_t                                     dimensionId{0};
    RecordingSessionIdentity                    session{};
    LocalPlayerRemapSpec                        remapSpec{};
    std::vector<core::format::SerializedPacket> configurationPackets;
};

class INativeWorldSnapshotSource {
public:
    virtual ~INativeWorldSnapshotSource()                                                                    = default;
    [[nodiscard]] virtual std::string currentWorldName() const                                               = 0;
    [[nodiscard]] virtual bool        isInWorldForThumbnail() const noexcept                                 = 0;
    [[nodiscard]] virtual bool        supportsPersistentCrossVersion() const noexcept                        = 0;
    [[nodiscard]] virtual bool        supportsAsyncExport() const noexcept                                   = 0;
    [[nodiscard]] virtual std::optional<core::format::SerializedPacket> synthesizeItemRegistryPacket() const = 0;
    virtual void onRecordingStarted(RecordingSessionIdentity const& session)                                 = 0;
    virtual void onRecordingStopped()                                                                        = 0;
    virtual void onRecordingAborted()                                                                        = 0;
    [[nodiscard]] virtual RecordingSnapshotStatus
    stepInitialSnapshot(NativeSnapshotRequest const& request, RecordingSnapshotBundle& out, std::string* error) = 0;
    [[nodiscard]] virtual bool beginRotationSnapshot(NativeSnapshotRequest const& request, std::string* error)  = 0;
    [[nodiscard]] virtual RecordingSnapshotStatus stepRotationSnapshot(
        NativeSnapshotRequest const& request,
        RecordingSnapshotBundle&     out,
        bool                         finalPass,
        std::string*                 error
    )                                      = 0;
    virtual void discardRotationSnapshot() = 0;
    virtual void releaseWorkerPool()       = 0;
};

class INativeSnapshotState {
public:
    virtual ~INativeSnapshotState()                                                      = default;
    virtual void markColumnsDirtyFromPacket(uint16_t packetId, std::string_view payload) = 0;
    virtual void invalidateSnapshotCache()                                               = 0;
    virtual void onDimensionChanged(int32_t oldDimensionId, int32_t newDimensionId)      = 0;
    virtual void onWorldSessionChanged(uint64_t worldSessionId)                          = 0;
};

class INativeEntitySampler {
public:
    virtual ~INativeEntitySampler()                                              = default;
    virtual void onRecordingStarted(RecordingSessionIdentity const& session)     = 0;
    virtual void onRecordingStopped()                                            = 0;
    virtual void clearTickStateCaches()                                          = 0;
    virtual void onChunkSnapshotCommitted(RecordingSnapshotBundle const& bundle) = 0;
    virtual void observePacketForPersistentUpdates(
        uint16_t                    packetId,
        std::string_view            payload,
        int32_t                     dimensionId,
        LocalPlayerRemapSpec const& remapSpec,
        std::optional<int32_t>      stagedDimensionId
    )                                                                                   = 0;
    virtual void promoteStagedPersistentUpdates(int32_t confirmedDimensionId)           = 0;
    virtual void discardStagedPersistentUpdates(std::optional<int32_t> onlyDimensionId) = 0;
    virtual void drainPersistentUpdates(RecordingTickDelta& out)                        = 0;
    virtual void collectLiveEntityDelta(
        RecordingTickDelta&         out,
        LivePose const*             pinnedPose,
        LocalPlayerRemapSpec const& remapSpec
    ) = 0;
};

class INativeViewSampler {
public:
    virtual ~INativeViewSampler()                                                    = default;
    [[nodiscard]] virtual RecordingViewRotation readLocalViewRotation() const        = 0;
    [[nodiscard]] virtual int                   localViewSampleRate() const noexcept = 0;
    [[nodiscard]] virtual std::optional<RecordingCameraSample>
                 captureCameraSample(LivePose const* pinnedPose) const = 0;
    virtual void resetCameraSampleCache()                              = 0;
};

class INativeCaptureEvents {
public:
    using LocalViewFrameSink = std::function<void(float alpha)>;
    using SynthesizedPacketSink =
        std::function<void(uint16_t packetId, std::string payload, std::optional<uint32_t> serializationMode)>;
    using DimensionTransitionSink = std::function<void(int32_t targetDimensionId)>;
    using MemorySoundSink         = std::function<void(
        std::string_view soundName,
        char const*      data,
        std::size_t      dataSize,
        bool             is3D,
        float            minDistance,
        float            maxDistance,
        float            volume,
        float            pitch,
        bool             useLegacyMaxDistance,
        bool             isTTS
    )>;

    virtual ~INativeCaptureEvents()                                       = default;
    virtual void setLocalViewFrameSink(LocalViewFrameSink sink)           = 0;
    virtual void setSynthesizedPacketSink(SynthesizedPacketSink sink)     = 0;
    virtual void setDimensionTransitionSink(DimensionTransitionSink sink) = 0;
    virtual void setMemorySoundSink(MemorySoundSink sink)                 = 0;
    virtual void setCaptureActive(bool active, bool paused)               = 0;
};

enum class TerrainCaptureDisposition : uint8_t {
    NotHandled,
    DeferredForReconstruction,
    ReconstructedImmediate,
    Failed,
};

struct TerrainCaptureResult {
    TerrainCaptureDisposition                   disposition{TerrainCaptureDisposition::NotHandled};
    std::vector<core::format::SerializedPacket> packets;
    std::vector<std::string>                    persistentChunks;
};

class INativeTerrainCapture {
public:
    virtual ~INativeTerrainCapture() = default;
    [[nodiscard]] virtual TerrainCaptureResult handleBlobDependentTerrainPacket(
        uint16_t               packetId,
        std::string_view       payload,
        std::optional<int32_t> stagedDimensionId
    ) = 0;
    virtual void drainReconstructedTerrain(
        std::vector<core::format::SerializedPacket>& packets,
        std::vector<std::string>&                    persistentChunks
    )                                                                       = 0;
    virtual void beginDimensionTransitionStaging(int32_t targetDimensionId) = 0;
    virtual void abortDimensionTransitionStaging()                          = 0;
    virtual void commitDimensionTransition(int32_t confirmedDimensionId)    = 0;
    virtual void clear()                                                    = 0;
};

class IResourcePackSource {
public:
    virtual ~IResourcePackSource()                                                                          = default;
    virtual void onRecordingStarted(std::filesystem::path const& stagingDir)                                = 0;
    virtual void onSnapshotConfigurationPackets(std::vector<core::format::SerializedPacket> const& packets) = 0;
    virtual void onRecordingAborted()                                                                       = 0;
    virtual void onPendingRecordingDiscarded()                                                              = 0;
    [[nodiscard]] virtual RecordingPackExportJob takePackExportJob()                                        = 0;
};

struct NativeRecordingPorts {
    INativeWorldSnapshotSource* worldSnapshot{nullptr};
    INativeSnapshotState*       snapshotState{nullptr};
    INativeEntitySampler*       entitySampler{nullptr};
    INativeViewSampler*         viewSampler{nullptr};
    INativeCaptureEvents*       captureEvents{nullptr};
    INativeTerrainCapture*      terrainCapture{nullptr};
    IResourcePackSource*        resourcePackSource{nullptr};
};

} // namespace playback::ports
