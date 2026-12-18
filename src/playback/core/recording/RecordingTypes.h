#pragma once

#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/recording/ReplayArchiveExporter.h"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace playback::core::recording {

struct LivePoseSample {
    float x{0.0f};
    float y{70.0f};
    float z{0.0f};
    float yaw{0.0f};
    float pitch{0.0f};
    float fov{70.0f};
    bool  valid{false};
    bool  hasPosition{false};
    bool  hasRotation{false};
    bool  hasFov{false};
    bool  hasGrounded{false};
    bool  onGround{true};

    [[nodiscard]] bool hasExplicitComponentFlags() const noexcept {
        return hasPosition || hasRotation || hasFov || hasGrounded;
    }
    [[nodiscard]] bool positionValid() const noexcept {
        return (hasExplicitComponentFlags() ? hasPosition : valid) && std::isfinite(x) && std::isfinite(y)
            && std::isfinite(z);
    }
    [[nodiscard]] bool rotationValid() const noexcept {
        return (hasExplicitComponentFlags() ? hasRotation : valid) && std::isfinite(yaw) && std::isfinite(pitch);
    }
    [[nodiscard]] bool fovValid() const noexcept {
        return (hasExplicitComponentFlags() ? hasFov : valid) && std::isfinite(fov) && fov > 1.0f && fov < 179.0f;
    }
    [[nodiscard]] bool groundedValid() const noexcept { return hasGrounded; }
    [[nodiscard]] bool isComplete() const noexcept { return positionValid() && rotationValid(); }
};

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

} // namespace playback::core::recording
