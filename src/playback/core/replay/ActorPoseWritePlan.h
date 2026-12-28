#pragma once

#include "playback/core/replay/EntityPoseInterpolation.h"

#include <cstdint>
#include <optional>

namespace playback::core::replay {

struct ActorRot {
    float pitch{};
    float yaw{};
};

enum class RotationPrevPolicy : std::uint8_t { SnapToCurrent, KeepPrevious };

struct ActorPoseSnapshot {
    EntityRenderPosition pos{}, posDelta{};
    ActorRot             rot{};
    float                headYaw{}, bodyYaw{};
};

struct ReplayCaptureInterp {
    bool position{}, rotation{}, headYaw{};
};

[[nodiscard]] constexpr ReplayCaptureInterp planReplayCaptureInterp(
    bool hasInterpolator,
    bool hasPassenger,
    int  posSteps,
    int  rotSteps,
    int  headSteps
) noexcept {
    bool const enabled = hasInterpolator && !hasPassenger;
    return {enabled && posSteps > 0, enabled && rotSteps > 0, enabled && headSteps > 0};
}

struct InterpWrite {
    bool                 writePos{};
    bool                 clearPosSteps{};
    EntityRenderPosition pos{};
    ActorRot             rot{};
    float                headYaw{};
    bool                 clearRotAndHeadSteps{};
    bool                 clearActive{};
};

struct ActorPoseWrite {
    bool                 writePos{};
    EntityRenderPosition pos{}, posPrev{}, posDelta{};
    ActorRot             rot{}, rotPrev{};
    float                head{}, headO{}, body{}, bodyO{};
};

struct RenderPoseWritePlan : ActorPoseWrite {
    InterpWrite interp{};
    bool        syncAabb{};
};

[[nodiscard]] constexpr RenderPoseWritePlan
makeRenderPosePlan(bool writePos, EntityRenderPose const& pose, EntityRenderPosition posDelta) noexcept {
    auto const pos = pose.position;
    ActorRot const rot{pose.pitch, pose.yaw};
    return {
        {writePos, pos, pos, posDelta, rot, rot, pose.headYaw, pose.headYaw, pose.bodyYaw, pose.bodyYaw},
        {writePos, writePos, pos, rot, pose.headYaw, true, true},
        writePos,
    };
}

struct RenderFreezeWritePlan : ActorPoseWrite {
    bool clearInterpStepsOnly{};
};

[[nodiscard]] constexpr RenderFreezeWritePlan makeRenderFreezePlan(ActorPoseSnapshot const& snap) noexcept {
    return {
        {true, snap.pos, snap.pos, snap.posDelta, snap.rot, snap.rot, snap.headYaw, snap.headYaw, snap.bodyYaw, snap.bodyYaw},
        true,
    };
}

struct TickMoveWritePlan : ActorPoseWrite {
    InterpWrite interp{};
    bool        syncAabb{};
};

[[nodiscard]] constexpr TickMoveWritePlan makeTickMovePlan(
    bool                     writePos,
    EntityRenderPosition     pos,
    EntityRenderPosition     prevPos,
    ActorRot                 rot,
    float                    headYaw,
    float                    bodyYaw,
    ActorPoseSnapshot const& prevSnap,
    RotationPrevPolicy       prevPolicy
) noexcept {
    bool const keep = prevPolicy == RotationPrevPolicy::KeepPrevious;
    auto const delta = writePos ? EntityRenderPosition{pos.x - prevPos.x, pos.y - prevPos.y, pos.z - prevPos.z}
                                : prevSnap.posDelta;
    return {
        {writePos, pos, prevPos, delta, rot, keep ? prevSnap.rot : rot,
         headYaw, keep ? prevSnap.headYaw : headYaw, bodyYaw, keep ? prevSnap.bodyYaw : bodyYaw},
        {writePos, writePos, pos, rot, headYaw, true, writePos},
        writePos,
    };
}

struct ResetWritePlan {
    RenderFreezeWritePlan render{};
    bool                  zeroPosDelta{};
    EntityRenderPosition  interpPos{};
    ActorRot              interpRot{};
    float                 interpHeadYaw{};
};

[[nodiscard]] constexpr ResetWritePlan makeResetPlan(ActorPoseSnapshot const& snap, float savedInterpHeadYaw) noexcept {
    return {makeRenderFreezePlan(snap), true, snap.pos, snap.rot, savedInterpHeadYaw};
}

struct ResetClearWritePlan {
    bool zeroWalkAnim{};
    bool zeroMovementThisTick{};
    bool syncPosPrev{};
    bool syncRotPrev{};
    bool syncInterpTarget{};
    bool clearInterpSteps{};
    bool clearCorrectedFlag{};
};

[[nodiscard]] constexpr ResetClearWritePlan makeResetClearPlan() noexcept {
    return {true, true, true, true, true, true, true};
}

struct WalkAnimWritePlan {
    float speedO{};
    float speed{};
    bool  writePos{};
    float pos{};
};

[[nodiscard]] constexpr std::optional<WalkAnimWritePlan> makeWalkAnimPlan(
    bool                                            hasValidPose,
    std::optional<EntityWalkAnimationSample> const& walk,
    float                                           savedSpeed,
    bool                                            paused
) noexcept {
    if (hasValidPose && walk) return WalkAnimWritePlan{walk->speed, walk->speed, true, walk->pos};
    if (paused) return WalkAnimWritePlan{savedSpeed, savedSpeed, false, 0.0f};
    return std::nullopt;
}

template <class PreviousSpeed, class Speed, class Position>
constexpr void applyWalkAnimPlan(PreviousSpeed& speedO, Speed& speed, Position& pos, WalkAnimWritePlan const& plan) {
    speedO = plan.speedO;
    if (plan.writePos) {
        speed = plan.speed;
        pos   = plan.pos;
    }
}

} // namespace playback::core::replay
