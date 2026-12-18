#pragma once

#include "playback/core/recording/RecordingTypes.h"
#include "playback/game/Client.h"
#include "playback/ports/IRecordingBackend.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>

namespace playback::core::recording {

struct SessionReadinessResult {
    RecordingSnapshotStatus status{RecordingSnapshotStatus::Ready};
    std::string             reason;
};

[[nodiscard]] inline RecordingDimensionInfo
resolveRecordingDimensionInfo(int32_t dimensionId, game::SessionState const* runtimeDim) {
    if (dimensionId < 0) return {dimensionId, -64, 320, {}, false, true};

    bool const hasRange = runtimeDim && runtimeDim->hasDimensionHeightRange
                       && runtimeDim->dimensionMinHeight < runtimeDim->dimensionMaxHeight;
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
        info.minHeight = runtimeDim->dimensionMinHeight;
        info.maxHeight = runtimeDim->dimensionMaxHeight;
    }
    if (runtimeDim && !runtimeDim->dimensionName.empty()) info.name = runtimeDim->dimensionName;
    if (runtimeDim) info.degradedDimensionRange = runtimeDim->degradedDimensionRange;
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
    if (session.dimensionId < 0) return {waiting, "Waiting for valid local dimension"};
    return {};
}

// Compatibility for callers still publishing dimension transition snapshots.
struct SnapshotReadinessResult {
    ports::RecordingSnapshotStatus status{ports::RecordingSnapshotStatus::Ready};
    std::string                    reason;
};

[[nodiscard]] inline ports::RecordingDimensionInfo
resolveRecordingDimensionInfo(int32_t dimensionId, ports::DimensionTransitionSnapshot const* runtimeDim = nullptr) {
    game::SessionState session;
    if (runtimeDim) {
        session.hasDimensionHeightRange = runtimeDim->dimensionMinHeight && runtimeDim->dimensionMaxHeight;
        session.dimensionMinHeight      = runtimeDim->dimensionMinHeight.value_or(0);
        session.dimensionMaxHeight      = runtimeDim->dimensionMaxHeight.value_or(0);
        session.dimensionName           = runtimeDim->dimensionName;
    }
    auto info = resolveRecordingDimensionInfo(dimensionId, runtimeDim ? &session : nullptr);
    return {
        info.dimensionId,
        info.minHeight,
        info.maxHeight,
        std::move(info.name),
        info.valid,
        info.degradedDimensionRange
    };
}

[[nodiscard]] inline ports::RecordingDimensionInfo resolveRecordingDimensionInfo(int32_t dimensionId, std::nullptr_t) {
    return resolveRecordingDimensionInfo(dimensionId);
}

[[nodiscard]] inline SnapshotReadinessResult evaluateSnapshotReadiness(
    bool                                      inWorld,
    ports::DimensionTransitionSnapshot const& dimSnap,
    bool                                      pendingDimensionSnapshot
) {
    game::SessionState session;
    session.inWorld                = inWorld;
    session.loadingScreenVisible   = dimSnap.loadingScreenVisible;
    session.waitingForDimensionAck = dimSnap.waitingForAck;
    session.playerAvailable        = dimSnap.playerAvailable;
    session.clientAvailable        = dimSnap.clientAvailable;
    session.readyToRender          = dimSnap.readyToRender;
    session.dimensionId            = dimSnap.localDimensionId;
    auto result                    = evaluateSnapshotReadiness(session, pendingDimensionSnapshot);
    using Status                   = ports::RecordingSnapshotStatus;
    switch (result.status) {
    case RecordingSnapshotStatus::Ready:
        return {};
    case RecordingSnapshotStatus::Pending:
        return {Status::Pending, std::move(result.reason)};
    case RecordingSnapshotStatus::NotReady:
        return {Status::NotReady, std::move(result.reason)};
    case RecordingSnapshotStatus::Failed:
        return {Status::Failed, std::move(result.reason)};
    }
    return {Status::Failed, "Unknown snapshot status"};
}

} // namespace playback::core::recording
