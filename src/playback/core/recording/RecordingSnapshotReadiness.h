#pragma once

#include "playback/core/recording/RecordingTypes.h"
#include "playback/game/caps/SessionCap.h"
#include "playback/game/caps/WorldTypes.h"

#include <cstdint>
#include <string>

namespace playback::core::recording {

struct SessionReadinessResult {
    RecordingSnapshotStatus status{RecordingSnapshotStatus::Ready};
    std::string             reason;
};

[[nodiscard]] inline RecordingDimensionInfo
resolveRecordingDimensionInfo(int32_t dimensionId, game::DimensionProfile const* runtimeDim = nullptr) {
    if (dimensionId < 0) return {dimensionId, -64, 320, {}, false, true};
    if (runtimeDim && runtimeDim->dimensionId != dimensionId) runtimeDim = nullptr;

    bool const hasRange = runtimeDim
                       && protocol::DimensionHeightBounds::validRange(runtimeDim->bounds.minY, runtimeDim->bounds.maxY);
    RecordingDimensionInfo info;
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
        info.minHeight = runtimeDim->bounds.minY;
        info.maxHeight = runtimeDim->bounds.maxY;
    }
    if (runtimeDim && !runtimeDim->name.empty()) info.name = runtimeDim->name;
    if (runtimeDim) info.degradedDimensionRange = runtimeDim->bounds.degraded;
    return info;
}

[[nodiscard]] inline SessionReadinessResult
evaluateSnapshotReadiness(game::SessionState const& session, bool pendingDimensionSnapshot) {
    using Status = RecordingSnapshotStatus;
    if (!session.inWorld) return {Status::NotReady, "World is not ready for replay snapshot"};
    if (session.loadingScreenVisible || session.waitingForDimensionAck) {
        return {Status::Pending, "Waiting for dimension transition to complete"};
    }
    auto const waiting = pendingDimensionSnapshot ? Status::Pending : Status::NotReady;
    if (!session.playerAvailable || !session.clientAvailable || !session.readyToRender) {
        return {waiting, "Waiting for local player and renderer readiness"};
    }
    if (session.guard.dimensionId < 0) return {waiting, "Waiting for valid local dimension"};
    return {};
}

} // namespace playback::core::recording
