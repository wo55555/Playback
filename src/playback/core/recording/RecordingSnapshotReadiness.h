#pragma once

#include "playback/ports/IRecordingBackend.h"

#include <cstdint>
#include <string>

namespace playback::core::recording {

struct SnapshotReadinessResult {
    ports::RecordingSnapshotStatus status{ports::RecordingSnapshotStatus::Ready};
    std::string                    reason;
};

[[nodiscard]] inline ports::RecordingDimensionInfo
resolveRecordingDimensionInfo(int32_t dimensionId, ports::DimensionTransitionSnapshot const* runtimeDim = nullptr) {
    if (dimensionId < 0) return {dimensionId, -64, 320, {}, false, true};

    bool const hasRange = runtimeDim && runtimeDim->dimensionMinHeight && runtimeDim->dimensionMaxHeight
                       && *runtimeDim->dimensionMinHeight < *runtimeDim->dimensionMaxHeight;
    ports::RecordingDimensionInfo info;
    switch (dimensionId) {
    case 0:
        info = {0, -64, 320, "Overworld", true};
        break;
    case 1:
        info = {1, 0, 128, "Nether", true};
        break;
    case 2:
        info = {2, 0, 256, "TheEnd", true};
        break;
    default:
        if (!hasRange) return {dimensionId, -64, 320, "unknown:" + std::to_string(dimensionId), true, true};
        info = {dimensionId, 0, 0, "dimension:" + std::to_string(dimensionId), true};
        break;
    }
    if (hasRange) {
        info.minHeight = *runtimeDim->dimensionMinHeight;
        info.maxHeight = *runtimeDim->dimensionMaxHeight;
    }
    if (runtimeDim && !runtimeDim->dimensionName.empty()) info.name = runtimeDim->dimensionName;
    return info;
}

[[nodiscard]] inline SnapshotReadinessResult evaluateSnapshotReadiness(
    bool                                      inWorld,
    ports::DimensionTransitionSnapshot const& dimSnap,
    bool                                      pendingDimensionSnapshot
) {
    using Status = ports::RecordingSnapshotStatus;
    if (!inWorld) return {Status::NotReady, "World is not ready for replay snapshot"};
    if (dimSnap.loadingScreenVisible || dimSnap.waitingForAck) {
        return {Status::Pending, "Waiting for dimension transition to complete"};
    }
    auto const waiting = pendingDimensionSnapshot ? Status::Pending : Status::NotReady;
    if (!dimSnap.playerAvailable || !dimSnap.clientAvailable || !dimSnap.readyToRender) {
        return {waiting, "Waiting for local player and renderer readiness"};
    }
    if (dimSnap.localDimensionId < 0) return {waiting, "Waiting for valid local dimension"};
    return {};
}

} // namespace playback::core::recording
