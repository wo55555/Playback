#include "playback/core/replay/ReplayEntityQueries.h"

#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/replay/ReplayTypes.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <iterator>
#include <system_error>
#include <unordered_set>

namespace playback::core::replay {
namespace {
[[nodiscard]] float computeDistance(float ax, float ay, float az, float bx, float by, float bz) noexcept {
    if (!std::isfinite(bx) || !std::isfinite(by) || !std::isfinite(bz)) {
        return 0.0f;
    }
    float const dx   = ax - bx;
    float const dy   = ay - by;
    float const dz   = az - bz;
    float const dist = std::sqrt(dx * dx + dy * dy + dz * dz);
    return std::isfinite(dist) ? dist : 0.0f;
}

} // namespace

std::optional<int64_t> resolveSubjectRawId(std::string_view choice, PlayerUuidChoices const& choices) {
    if (choice.empty()) return protocol::kRecordedPlayerUniqueId;
    if (auto const parsed = parseEntityChoice(choice)) {
        return *parsed;
    }
    if (auto const it = choices.find(std::string(choice)); it != choices.end()) {
        return it->second;
    }
    int64_t actorId      = 0;
    auto const [ptr, ec] = std::from_chars(choice.data(), choice.data() + choice.size(), actorId);
    if (ec == std::errc{} && ptr == choice.data() + choice.size()) {
        return actorId;
    }
    return std::nullopt;
}

std::optional<keyframe::CameraRenderState> trackedEntityAnchor(
    int64_t                            rawId,
    bool                               implicitRecorder,
    TrackedEntityPoses const&          poses,
    keyframe::CameraRenderState const* latest
) {
    if (implicitRecorder && latest) {
        return *latest;
    }
    if (auto const it = poses.find(rawId); it != poses.end()) {
        return it->second.anchorPose;
    }
    if (rawId == protocol::kRecordedPlayerUniqueId && latest) {
        return *latest;
    }
    return std::nullopt;
}

std::optional<keyframe::CameraRenderState> snapshotEntityAnchor(
    std::string_view                            choice,
    std::span<ports::WorldEntitySnapshot const> snapshots,
    bool (*plausible)(float, float, float)
) {
    for (auto const& snap : snapshots) {
        if (choice.empty() ? !snap.recorder : snap.choice != choice) {
            continue;
        }
        float const eyeY = snap.y + (snap.player ? core::camera::kPlayerEyeHeight : core::camera::kDefaultMobEyeHeight);
        if (plausible && !plausible(snap.x, eyeY, snap.z)) {
            continue;
        }
        return keyframe::CameraRenderState{snap.x, eyeY, snap.z, 0.0f, 0.0f, 0.0f, 70.0f};
    }
    return std::nullopt;
}

std::vector<ports::ReplayPlayerInfo> buildReplayPlayers(
    std::span<ports::WorldEntitySnapshot const> snapshots,
    PlayerUuidChoices const&                    choices,
    TrackedEntityPoses const&                   poses,
    bool                                        hasLatestPose
) {
    std::vector<ports::ReplayPlayerInfo> out;
    std::unordered_set<int64_t>          seenIds;
    bool                                 hasRecorder = false;
    std::vector<ports::ReplayPlayerInfo> others;

    for (auto const& snap : snapshots) {
        if (!snap.player) {
            continue;
        }
        if (snap.recorder) {
            hasRecorder = true;
            seenIds.insert(protocol::kRecordedPlayerUniqueId);
            out.push_back(
                ports::ReplayPlayerInfo{
                    .uuid     = {},
                    .name     = snap.label.empty() ? std::string("Recorder") : snap.label,
                    .recorder = true,
                    .present  = true,
                }
            );
            continue;
        }
        if (auto const rawId = resolveSubjectRawId(snap.choice, choices)) {
            seenIds.insert(*rawId);
        }
        others.push_back(
            ports::ReplayPlayerInfo{
                .uuid     = snap.choice,
                .name     = snap.label,
                .recorder = false,
                .present  = true,
            }
        );
    }

    if (!hasRecorder && hasLatestPose) {
        out.insert(
            out.begin(),
            ports::ReplayPlayerInfo{
                .uuid     = {},
                .name     = "Recorder",
                .recorder = true,
                .present  = true,
            }
        );
    }

    for (auto const& [actorId, tracked] : poses) {
        if (!tracked.isPlayer || actorId == protocol::kRecordedPlayerUniqueId || seenIds.contains(actorId)) {
            continue;
        }
        others.push_back(
            ports::ReplayPlayerInfo{
                .uuid     = makeEntityChoice(actorId),
                .name     = "Player #" + std::to_string(actorId),
                .recorder = false,
                .present  = true,
            }
        );
    }
    std::sort(others.begin(), others.end(), [](ports::ReplayPlayerInfo const& a, ports::ReplayPlayerInfo const& b) {
        return a.name < b.name;
    });
    out.insert(out.end(), std::make_move_iterator(others.begin()), std::make_move_iterator(others.end()));
    return out;
}

std::vector<ports::ReplayEntityInfo> buildReplayEntities(
    std::span<ports::WorldEntitySnapshot const> snapshots,
    PlayerUuidChoices const&                    choices,
    TrackedEntityPoses const&                   poses,
    keyframe::CameraRenderState const*          latest,
    std::optional<ReplayCameraPosition>         camera
) {
    auto const distanceToCamera = [&camera](float x, float y, float z) {
        return camera ? computeDistance(x, y, z, camera->x, camera->y, camera->z) : 0.0f;
    };
    std::vector<ports::ReplayEntityInfo> out;
    std::unordered_set<int64_t>          seenIds;
    bool                                 hasRecorder = false;

    out.reserve(snapshots.size() + poses.size() + 1);
    for (auto const& snap : snapshots) {
        if (snap.recorder) {
            hasRecorder = true;
            seenIds.insert(protocol::kRecordedPlayerUniqueId);
        } else if (auto const rawId = resolveSubjectRawId(snap.choice, choices)) {
            seenIds.insert(*rawId);
        }
        float const dist = distanceToCamera(snap.x, snap.y, snap.z);
        out.push_back(
            ports::ReplayEntityInfo{
                .choice   = snap.choice,
                .label    = snap.label,
                .filter   = snap.filter,
                .x        = snap.x,
                .y        = snap.y,
                .z        = snap.z,
                .height   = snap.height,
                .distance = dist,
                .recorder = snap.recorder,
                .player   = snap.player,
                .mob      = snap.mob,
            }
        );
    }

    if (!hasRecorder && latest) {
        float const recY = latest->y - core::camera::kPlayerEyeHeight;
        out.push_back(
            ports::ReplayEntityInfo{
                .choice   = {},
                .label    = "Recorder",
                .filter   = 0,
                .x        = latest->x,
                .y        = recY,
                .z        = latest->z,
                .height   = 1.8f,
                .distance = distanceToCamera(latest->x, recY, latest->z),
                .recorder = true,
                .player   = true,
                .mob      = false,
            }
        );
    }

    for (auto const& [actorId, tracked] : poses) {
        if (actorId == protocol::kRecordedPlayerUniqueId || seenIds.contains(actorId)) {
            continue;
        }
        float const y    = tracked.isPlayer ? (tracked.y - core::camera::kPlayerEyeHeight) : tracked.y;
        float const dist = distanceToCamera(tracked.x, y, tracked.z);
        out.push_back(
            ports::ReplayEntityInfo{
                .choice   = makeEntityChoice(actorId),
                .label    = (tracked.isPlayer ? "Player #" : "Entity #") + std::to_string(actorId),
                .filter   = 0,
                .x        = tracked.x,
                .y        = y,
                .z        = tracked.z,
                .height   = tracked.isPlayer ? 1.8f : 1.5f,
                .distance = dist,
                .recorder = false,
                .player   = tracked.isPlayer,
                .mob      = !tracked.isPlayer,
            }
        );
    }

    std::sort(out.begin(), out.end(), [](ports::ReplayEntityInfo const& a, ports::ReplayEntityInfo const& b) {
        return a.distance < b.distance;
    });
    return out;
}

} // namespace playback::core::replay
