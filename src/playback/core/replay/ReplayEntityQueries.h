#pragma once

#include "playback/core/replay/ReplayTypes.h"
#include "playback/keyframe/CameraRenderState.h"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace playback::core::replay {

struct TrackedEntityPose {
    keyframe::CameraRenderState anchorPose{};
    float                       x{0.0f};
    float                       y{0.0f};
    float                       z{0.0f};
    bool                        isPlayer{false};
};

using TrackedEntityPoses = std::unordered_map<int64_t, TrackedEntityPose>;
using PlayerUuidChoices  = std::unordered_map<std::string, int64_t>;

struct ReplayCameraPosition {
    float x, y, z;
};

// The caller owns synchronization for the entire query, including UUID resolution.
[[nodiscard]] std::optional<int64_t> resolveSubjectRawId(std::string_view choice, PlayerUuidChoices const& choices);

[[nodiscard]] std::optional<keyframe::CameraRenderState> trackedEntityAnchor(
    int64_t                            rawId,
    bool                               implicitRecorder,
    TrackedEntityPoses const&          poses,
    keyframe::CameraRenderState const* latest
);

[[nodiscard]] std::optional<keyframe::CameraRenderState> snapshotEntityAnchor(
    std::string_view                            choice,
    std::span<WorldEntitySnapshot const> snapshots,
    bool (*plausible)(float, float, float)
);

[[nodiscard]] std::vector<ReplayPlayerInfo> buildReplayPlayers(
    std::span<WorldEntitySnapshot const> snapshots,
    PlayerUuidChoices const&                    choices,
    TrackedEntityPoses const&                   poses,
    bool                                        hasLatestPose
);

[[nodiscard]] std::vector<ReplayEntityInfo> buildReplayEntities(
    std::span<WorldEntitySnapshot const> snapshots,
    PlayerUuidChoices const&                    choices,
    TrackedEntityPoses const&                   poses,
    keyframe::CameraRenderState const*          latest,
    std::optional<ReplayCameraPosition>         camera
);

} // namespace playback::core::replay
