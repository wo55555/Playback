#pragma once

#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/recording/ReplayArchiveExporter.h"

#include "playback/core/recording/CaptureValues.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace playback::core::recording {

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

struct RecordingCapabilities {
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
    std::optional<LivePoseSample>               sampledPose;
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

[[nodiscard]] inline bool needsLocalMainHand(std::optional<int> previousLocalSlot, int slot) noexcept {
    return previousLocalSlot && slot >= 0 && slot < 9 && slot != *previousLocalSlot;
}

} // namespace playback::core::recording
