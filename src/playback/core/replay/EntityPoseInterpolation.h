#pragma once

#include "playback/core/replay/ReplaySampleTime.h"
#include "playback/keyframe/CameraRenderState.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace playback::core::replay {

struct EntityRenderKey {
    uint32_t registryId{};
    uint32_t entityId{};

    bool operator==(EntityRenderKey const&) const = default;
};

struct EntityRenderPosition {
    float x{};
    float y{};
    float z{};
};

struct EntityRenderPose {
    EntityRenderPosition position;
    float                pitch{};
    float                yaw{};
    float                headYaw{};
    float                bodyYaw{};
};

struct PlayerPosture {
    bool sneaking{};
    bool swimming{};
    bool crawling{};
    bool gliding{};
};

// Offset from standing eye level for a remote player, sampled between two posture observations.
[[nodiscard]] float interpolatePostureOffsetY(PlayerPosture previous, PlayerPosture current, float amount) noexcept;

// One per follow target. Clear on target changes or when leaving follow mode.
class FollowHeldPose {
public:
    [[nodiscard]] std::optional<keyframe::CameraRenderState>
    update(int64_t tick, std::optional<keyframe::CameraRenderState> pose, bool seeking = false) noexcept;
    void clear() noexcept { *this = {}; }

private:
    std::optional<keyframe::CameraRenderState> mPose;
    int64_t                                    mLastTick{-1};
    int                                        mMissingTicks{};
};

// Vehicle seat so a passenger stays locked to the interpolated vehicle position and yaw.
struct ReplayRidingAttachment {
    EntityRenderKey      vehicleKey{};
    EntityRenderPosition seatOffset{}; // passenger tick pos minus vehicle tick pos at vehicleTickYaw
    float                vehicleTickYaw{0.0f};
};

// Recorded local-player view between two ticks; fraction is the partial tick.
struct LocalViewSample {
    float fraction{};
    float pitch{};
    float yaw{};
};

struct EntityWalkAnimationSample {
    float speed{};
    float pos{};
};

// Camera position minus entity position. A view replaces the pose when the offset cannot express it.
struct CameraOffsetSample {
    EntityRenderPosition            offset{};
    float                           fov{}; // degrees, 0 when the renderer had produced none yet
    std::optional<EntityRenderPose> view{};
    float                           viewWeight{}; // 0 = entity pose + offset, 1 = view
    float                           sleepTicks{}; // consecutive ticks spent in the view, 0 outside it
};

// Platform supplies the vehicle attachment. Empty means not riding a known vehicle.
using RidingAttachmentLookup = std::function<std::optional<ReplayRidingAttachment>(EntityRenderKey passenger)>;

// Caller-owned pose, walk, local-view and camera-offset history. Pending writes take a mutex;
// commits publish immutable shared snapshots.
class EntityPoseHistory {
public:
    EntityPoseHistory();
    ~EntityPoseHistory();

    EntityPoseHistory(EntityPoseHistory const&)            = delete;
    EntityPoseHistory& operator=(EntityPoseHistory const&) = delete;
    EntityPoseHistory(EntityPoseHistory&&) noexcept;
    EntityPoseHistory& operator=(EntityPoseHistory&&) noexcept;

    void queuePose(EntityRenderKey key, EntityRenderPose previous, EntityRenderPose current);
    void queueWalkAnimation(
        EntityRenderKey key,
        float           previousSpeed,
        float           currentSpeed,
        float           previousPos,
        float           currentPos
    );
    void removeWalkAnimation(EntityRenderKey key);
    void noteRidingAttachment(EntityRenderKey passengerKey, std::optional<ReplayRidingAttachment> attachment);
    void publishRidingAttachments(
        std::vector<std::pair<EntityRenderKey, std::optional<ReplayRidingAttachment>>> const& updates
    );
    void refreshRidingAttachments(std::vector<EntityRenderKey> const& passengers, RidingAttachmentLookup const& lookup);
    void queueCameraOffset(EntityRenderPosition offset, float fov, std::optional<EntityRenderPose> view = std::nullopt);
    void queueLocalViewSamples(EntityRenderKey key, std::vector<LocalViewSample> samples);
    void commit(int64_t tick);
    void remove(EntityRenderKey key);
    void clear();

    [[nodiscard]] bool hasCommittedPoses() const noexcept;
    [[nodiscard]] std::optional<EntityRenderPose>
    sampleCommittedPose(EntityRenderKey key, ReplaySampleTime const& time) const;
    // eyeHeight lifts non-players from their feet; postureOffsetY adjusts remote players only.
    [[nodiscard]] std::optional<EntityRenderPose> sample(
        EntityRenderKey         key,
        ReplaySampleTime const& time,
        bool                    isRecorder,
        bool                    isPlayer,
        float                   eyeHeight,
        float                   postureOffsetY
    ) const;
    [[nodiscard]] std::optional<EntityWalkAnimationSample>
    sampleWalkAnimation(EntityRenderKey key, ReplaySampleTime const& time) const;
    [[nodiscard]] std::optional<CameraOffsetSample> sampleCameraOffset(ReplaySampleTime const& time) const;
    [[nodiscard]] std::optional<keyframe::CameraRenderState>
    sampleCamera(EntityRenderKey key, ReplaySampleTime const& time) const;

private:
    struct State;
    std::unique_ptr<State> mState;
};

[[nodiscard]] float interpolateAngle(float previous, float current, float amount) noexcept;
[[nodiscard]] EntityRenderPosition
rotateHorizontalOffset(EntityRenderPosition const& offset, float deltaYawDegrees) noexcept;

} // namespace playback::core::replay
